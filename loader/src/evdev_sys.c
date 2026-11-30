/* SPDX-License-Identifier: MIT
 *
 * The input devices as Linux's input core describes them (evdev.c's,
 * through evdev_describe): what udev's input_id, libinput, evtest and the
 * /proc readers look at.
 *
 *   /sys/class/input/{inputN,eventN,jsK}          links to the devices
 *   /sys/devices/virtual/input/inputN/            name, phys, uniq,
 *       properties, modalias, uevent, id/{bustype,vendor,product,version},
 *       capabilities/{ev,key,rel,abs,msc,led,snd,ff,sw}, subsystem,
 *       eventN/{dev,uevent,device,subsystem}, jsK/ (a gamepad's)
 *   /sys/dev/char/13:M                            links to eventN and jsK
 *   /proc/bus/input/{devices,handlers}
 *
 * The texts are the kernel's (drivers/input/input.c): bitmaps as long
 * words from the highest one that is not zero, modaliases with the keys
 * from KEY_MIN_INTERESTING. A gamepad slot without a controller is not
 * there at all: its entries come and go as controllers do (hot-plug).
 *
 * synth.c makes files and directories with fixed contents only, so these
 * are small file systems of their own, mounted on synth.c's directories as
 * gfx.c mounts the framebuffer's: nodes made at boot, never freed (vfs.c
 * may hand their parents and names out without references), each file's
 * text made when it is opened.
 */
#include "gfx.h"
#include "hooks.h"
#include "input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEXT_MAX (16u << 10)
#define KEY_MIN_INTERESTING 113   /* KEY_MUTE: modaliases leave the keys below it out */

enum { A_NONE, A_NAME, A_PHYS, A_UNIQ, A_PROP, A_MODALIAS, A_UEVENT, A_BUSTYPE, A_VENDOR, A_PRODUCT, A_VERSION,
       A_EV, A_KEY, A_REL, A_ABS, A_MSC, A_LED, A_SND, A_FF, A_SW, A_EVDEV_DEV, A_EVDEV_UEVENT, A_JS_DEV, A_JS_UEVENT,
       A_PROC_DEVICES, A_PROC_HANDLERS };

typedef struct xnode xnode;
struct xnode {
    vnode vn;
    char name[48];
    xnode *parent;              /* NULL: a mounted root */
    xnode *child, *sibling;
    char target[96];            /* a link's */
    int attr;                   /* a file's: what it says (A_*) */
    int dev;                    /* the input device it is part of; -1: none */
    int js;                     /* part of the device's js node (only gamepads have one) */
};

#define X(v) ((xnode *)(v)->priv)

static uint64_t g_ino = (1ULL << 40) + (4ULL << 32);
static const vops xsys_vops;

/* Is n there now: its device is (a controller in the slot), with a js node
 * if n is part of one. */
static int there(const xnode *n)
{
    if (n->dev < 0)
        return 1;
    evdev_info d;
    if (!evdev_describe(n->dev, &d))
        return 0;
    return !n->js || d.js >= 0;
}

static int x_lookup(vnode *dir, const char *name, vnode **out)
{
    for (xnode *c = X(dir)->child; c; c = c->sibling)
        if (!strcmp(c->name, name) && there(c)) {
            *out = vn_get(&c->vn);
            return 0;
        }
    return -LX_ENOENT;
}

static int x_readdir(vnode *dir, uint64_t *cookie, kdirent *out)
{
    uint64_t i = 0;
    for (xnode *c = X(dir)->child; c; c = c->sibling, i++) {
        if (i < *cookie || !there(c))
            continue;
        snprintf(out->name, sizeof(out->name), "%s", c->name);
        out->ino = c->vn.ino;
        out->type = LX_S_ISLNK(c->vn.mode) ? LX_DT_LNK : LX_S_ISDIR(c->vn.mode) ? LX_DT_DIR : LX_DT_REG;
        *cookie = i + 1;
        return 0;
    }
    return 1;
}

static int x_readlink(vnode *n, char *buf, size_t len)
{
    if (!LX_S_ISLNK(n->mode))
        return -LX_EINVAL;
    size_t l = strlen(X(n)->target);
    if (l > len)
        l = len;
    memcpy(buf, X(n)->target, l);
    return (int)l;
}

static void x_getattr(vnode *n, lx_stat *st)
{
    st->st_dev = n->dev;
    st->st_ino = n->ino;
    st->st_mode = n->mode;
    st->st_nlink = LX_S_ISDIR(n->mode) ? 2 : 1;
    st->st_size = LX_S_ISLNK(n->mode) ? (int64_t)strlen(X(n)->target) : LX_S_ISREG(n->mode) ? 4096 : 0;
    st->st_blksize = 4096;
    st->st_atime_ = st->st_mtime_ = st->st_ctime_ = (int64_t)(k_realtime_ns() / 1000000000ULL);
}

/* ---- the texts --------------------------------------------------------------------- */

typedef struct {
    char *buf;
    size_t len, cap;
} xtext;

static void put(xtext *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(xtext *t, const char *fmt, ...)
{
    if (t->len + 1 >= t->cap)
        return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(t->buf + t->len, t->cap - t->len, fmt, ap);
    va_end(ap);
    if (n > 0)
        t->len = t->len + (size_t)n < t->cap ? t->len + (size_t)n : t->cap - 1;
}

/* input_print_bitmap: the words of a max-bit bitmap, the highest first,
 * from the first that is not zero; "0" for none. */
static void put_bits(xtext *t, const uint64_t *bits, unsigned max)
{
    int words = (int)((max + 64) / 64);
    int started = 0;
    for (int i = words - 1; i >= 0; i--) {
        if (!started && !bits[i] && i)
            continue;
        put(t, started ? " %llx" : "%llx", (unsigned long long)bits[i]);
        started = 1;
    }
}

/* input_print_modalias_bits: a letter, then each bit set as "%X,". */
static void put_alias(xtext *t, char c, const uint64_t *bits, unsigned min, unsigned max)
{
    put(t, "%c", c);
    for (unsigned i = min; i < max; i++)
        if (bits[i / 64] >> (i % 64) & 1)
            put(t, "%X,", i);
}

static void put_modalias(xtext *t, const evdev_info *d)
{
    put(t, "input:b%04Xv%04Xp%04Xe%04X-", d->bustype, d->vendor, d->product, d->version);
    put_alias(t, 'e', &d->ev, 0, LX_EV_MAX);
    put_alias(t, 'k', d->key, KEY_MIN_INTERESTING, LX_KEY_MAX);
    put_alias(t, 'r', &d->rel, 0, LX_REL_MAX);
    put_alias(t, 'a', &d->abs, 0, LX_ABS_MAX);
    put_alias(t, 'm', &d->msc, 0, LX_MSC_MAX);
    put_alias(t, 'l', &d->led, 0, LX_LED_MAX);
    put_alias(t, 's', &d->snd, 0, LX_SND_MAX);
    put_alias(t, 'f', d->ff, 0, LX_FF_MAX);
    put_alias(t, 'w', &d->sw, 0, LX_SW_MAX);
}

/* The bitmaps a device has, as /proc and uevent list them: PROP and EV
 * always, the others for the event types it has. */
static void put_caps(xtext *t, const evdev_info *d, const char *prefix, const char *sep)
{
    struct {
        const char *name;
        int type;
        const uint64_t *bits;
        unsigned max;
    } caps[] = {
        {"PROP", -1, &d->prop, LX_INPUT_PROP_MAX}, {"EV", -1, &d->ev, LX_EV_MAX},
        {"KEY", LX_EV_KEY, d->key, LX_KEY_MAX},     {"REL", LX_EV_REL, &d->rel, LX_REL_MAX},
        {"ABS", LX_EV_ABS, &d->abs, LX_ABS_MAX},     {"MSC", LX_EV_MSC, &d->msc, LX_MSC_MAX},
        {"LED", LX_EV_LED, &d->led, LX_LED_MAX},     {"SND", LX_EV_SND, &d->snd, LX_SND_MAX},
        {"FF", LX_EV_FF, d->ff, LX_FF_MAX},          {"SW", LX_EV_SW, &d->sw, LX_SW_MAX},
    };
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        if (caps[i].type >= 0 && !(d->ev >> caps[i].type & 1))
            continue;
        put(t, "%s%s=", prefix, caps[i].name);
        put_bits(t, caps[i].bits, caps[i].max);
        put(t, "%s", sep);
    }
}

static void put_handlers(xtext *t, const evdev_info *d)
{
    if (d->kbd)
        put(t, "sysrq kbd leds ");
    put(t, "event%d ", d->event);
    if (d->js >= 0)
        put(t, "js%d ", d->js);
}

static void gen(const xnode *n, xtext *t)
{
    evdev_info d;
    if (n->attr == A_PROC_DEVICES) {
        for (int i = 0; i < EVDEV_NDEV; i++) {
            if (!evdev_describe(i, &d))
                continue;
            put(t, "I: Bus=%04x Vendor=%04x Product=%04x Version=%04x\n", d.bustype, d.vendor, d.product, d.version);
            put(t, "N: Name=\"%s\"\nP: Phys=%s\nS: Sysfs=/devices/virtual/input/input%d\nU: Uniq=\nH: Handlers=", d.name,
                d.phys ? d.phys : "", i);
            put_handlers(t, &d);
            put(t, "\n");
            put_caps(t, &d, "B: ", "\n");
            put(t, "\n");
        }
        return;
    }
    if (n->attr == A_PROC_HANDLERS) {
        put(t, "N: Number=0 Name=kbd\nN: Number=1 Name=sysrq (filter)\nN: Number=2 Name=leds\n"
               "N: Number=3 Name=evdev Minor=64\nN: Number=4 Name=joydev Minor=0\n");
        return;
    }
    if (!evdev_describe(n->dev, &d))
        return;
    switch (n->attr) {
    case A_NAME: put(t, "%s\n", d.name); break;
    case A_PHYS: put(t, "%s\n", d.phys ? d.phys : ""); break;
    case A_UNIQ: put(t, "\n"); break;
    case A_PROP: put_bits(t, &d.prop, LX_INPUT_PROP_MAX); put(t, "\n"); break;
    case A_MODALIAS: put_modalias(t, &d); put(t, "\n"); break;
    case A_UEVENT:
        put(t, "PRODUCT=%x/%x/%x/%x\nNAME=\"%s\"\nPHYS=\"%s\"\n", d.bustype, d.vendor, d.product, d.version, d.name,
            d.phys ? d.phys : "");
        put_caps(t, &d, "", "\n");
        put(t, "MODALIAS=");
        put_modalias(t, &d);
        put(t, "\n");
        break;
    case A_BUSTYPE: put(t, "%04x\n", d.bustype); break;
    case A_VENDOR: put(t, "%04x\n", d.vendor); break;
    case A_PRODUCT: put(t, "%04x\n", d.product); break;
    case A_VERSION: put(t, "%04x\n", d.version); break;
    case A_EV: put_bits(t, &d.ev, LX_EV_MAX); put(t, "\n"); break;
    case A_KEY: put_bits(t, d.key, LX_KEY_MAX); put(t, "\n"); break;
    case A_REL: put_bits(t, &d.rel, LX_REL_MAX); put(t, "\n"); break;
    case A_ABS: put_bits(t, &d.abs, LX_ABS_MAX); put(t, "\n"); break;
    case A_MSC: put_bits(t, &d.msc, LX_MSC_MAX); put(t, "\n"); break;
    case A_LED: put_bits(t, &d.led, LX_LED_MAX); put(t, "\n"); break;
    case A_SND: put_bits(t, &d.snd, LX_SND_MAX); put(t, "\n"); break;
    case A_FF: put_bits(t, d.ff, LX_FF_MAX); put(t, "\n"); break;
    case A_SW: put_bits(t, &d.sw, LX_SW_MAX); put(t, "\n"); break;
    case A_EVDEV_DEV: put(t, "13:%d\n", 64 + d.event); break;
    case A_EVDEV_UEVENT: put(t, "MAJOR=13\nMINOR=%d\nDEVNAME=input/event%d\n", 64 + d.event, d.event); break;
    case A_JS_DEV: put(t, "13:%d\n", d.js); break;
    case A_JS_UEVENT: put(t, "MAJOR=13\nMINOR=%d\nDEVNAME=input/js%d\n", d.js, d.js); break;
    }
}

/* ---- the files -------------------------------------------------------------------------- */

static long xt_pread(kfile *f, void *buf, size_t len, uint64_t off)
{
    xtext *t = f->priv;
    if (off >= t->len)
        return 0;
    if (len > t->len - off)
        len = t->len - off;
    memcpy(buf, t->buf + off, len);
    return (long)len;
}

static long xt_read(kfile *f, void *buf, size_t len)
{
    long r = xt_pread(f, buf, len, f->pos);
    if (r > 0)
        f->pos += (uint64_t)r;
    return r;
}

static void xt_close(kfile *f)
{
    xtext *t = f->priv;
    free(t->buf);
    free(t);
}

static int xt_poll(kfile *f)
{
    (void)f;
    return LX_POLLIN | LX_POLLRDNORM;
}

static const fops xtext_fops = {.read = xt_read, .pread = xt_pread, .poll = xt_poll, .close = xt_close};

static int x_open(vnode *n, kfile *f)
{
    xnode *x = X(n);
    if (LX_S_ISDIR(n->mode))
        return 0;
    if (!x->attr)
        return -LX_ENXIO;
    if ((f->flags & LX_O_ACCMODE) != LX_O_RDONLY)
        return -LX_EACCES;
    if (!there(x))
        return -LX_ENODEV;
    xtext *t = calloc(1, sizeof(*t));
    if (t)
        t->buf = malloc(TEXT_MAX);
    if (!t || !t->buf) {
        free(t);
        return -LX_ENOMEM;
    }
    t->cap = TEXT_MAX;
    t->buf[0] = 0;
    gen(x, t);
    f->ops = &xtext_fops;
    f->priv = t;
    return 0;
}

static vnode *x_parent(vnode *n) { return X(n)->parent ? &X(n)->parent->vn : n; }
static const char *x_name(vnode *n) { return X(n)->name; }

static const vops xsys_vops = {
    .lookup = x_lookup,
    .readdir = x_readdir,
    .readlink = x_readlink,
    .getattr = x_getattr,
    .open = x_open,
    .parent = x_parent,
    .name = x_name,
};

/* ---- the tree -------------------------------------------------------------------------- */

static xnode *x_new(xnode *dir, const char *name, uint32_t mode, int dev)
{
    xnode *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->vn.refs = 1;
    n->vn.mode = mode;
    n->vn.ino = g_ino++;
    n->vn.dev = 0x5;
    n->vn.ops = &xsys_vops;
    n->vn.priv = n;
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->parent = dir;
    n->dev = dev;
    if (dir) {
        /* In order: ls shows input0 before input1. */
        xnode **p = &dir->child;
        while (*p)
            p = &(*p)->sibling;
        *p = n;
    }
    return n;
}

static xnode *x_mount(const char *path)
{
    char placeholder[128];
    snprintf(placeholder, sizeof(placeholder), "%s/.ao-input", path);
    synth_register_text(placeholder, "");
    vnode *mp = NULL;
    if (vfs_lookup(NULL, LX_AT_FDCWD, path, 1, &mp) || !LX_S_ISDIR(mp->mode) || mp->mounted) {
        klog("input: cannot mount on %s", path);
        if (mp)
            vn_put(mp);
        return NULL;
    }
    const char *base = strrchr(path, '/');
    xnode *root = x_new(NULL, base ? base + 1 : path, LX_S_IFDIR | 0755, -1);
    if (!root) {
        vn_put(mp);
        return NULL;
    }
    vfs_mount(mp, &root->vn);   /* keeps mp's reference */
    return root;
}

static xnode *x_dir(xnode *dir, const char *name, int dev)
{
    return dir ? x_new(dir, name, LX_S_IFDIR | 0755, dev) : NULL;
}

static xnode *x_link(xnode *dir, const char *name, int dev, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static xnode *x_link(xnode *dir, const char *name, int dev, const char *fmt, ...)
{
    xnode *n = dir ? x_new(dir, name, LX_S_IFLNK | 0777, dev) : NULL;
    if (n) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(n->target, sizeof(n->target), fmt, ap);
        va_end(ap);
    }
    return n;
}

static xnode *x_file(xnode *dir, const char *name, int dev, int attr)
{
    xnode *n = dir ? x_new(dir, name, LX_S_IFREG | 0444, dev) : NULL;
    if (n)
        n->attr = attr;
    return n;
}

/* A part of the device's js node: there only while it has one. */
static xnode *js_part(xnode *n)
{
    if (n)
        n->js = 1;
    return n;
}

void evdev_sys_boot(void)
{
    xnode *cls = x_mount("/sys/class/input");
    xnode *virt = x_mount("/sys/devices/virtual/input");
    xnode *chr = x_mount("/sys/dev/char");
    xnode *proc = x_mount("/proc/bus/input");
    if (!cls || !virt || !chr || !proc)
        return;
    static const struct {
        const char *name;
        int attr;
    } top[] = {{"name", A_NAME}, {"phys", A_PHYS}, {"uniq", A_UNIQ}, {"properties", A_PROP},
               {"modalias", A_MODALIAS}, {"uevent", A_UEVENT}},
      ids[] = {{"bustype", A_BUSTYPE}, {"vendor", A_VENDOR}, {"product", A_PRODUCT}, {"version", A_VERSION}},
      caps[] = {{"ev", A_EV},   {"key", A_KEY}, {"rel", A_REL}, {"abs", A_ABS}, {"msc", A_MSC},
                {"led", A_LED}, {"snd", A_SND}, {"ff", A_FF},   {"sw", A_SW}};
    for (int i = 0; i < EVDEV_NDEV; i++) {
        char in[16], ev[16];
        snprintf(in, sizeof(in), "input%d", i);
        snprintf(ev, sizeof(ev), "event%d", i);
        x_link(cls, in, i, "../../devices/virtual/input/%s", in);
        x_link(cls, ev, i, "../../devices/virtual/input/%s/%s", in, ev);
        xnode *d = x_dir(virt, in, i);
        for (size_t k = 0; k < sizeof(top) / sizeof(top[0]); k++)
            x_file(d, top[k].name, i, top[k].attr);
        xnode *id = x_dir(d, "id", i);
        for (size_t k = 0; k < sizeof(ids) / sizeof(ids[0]); k++)
            x_file(id, ids[k].name, i, ids[k].attr);
        xnode *cap = x_dir(d, "capabilities", i);
        for (size_t k = 0; k < sizeof(caps) / sizeof(caps[0]); k++)
            x_file(cap, caps[k].name, i, caps[k].attr);
        x_link(d, "subsystem", i, "../../../../class/input");
        xnode *e = x_dir(d, ev, i);
        x_file(e, "dev", i, A_EVDEV_DEV);
        x_file(e, "uevent", i, A_EVDEV_UEVENT);
        x_link(e, "device", i, "../../%s", in);
        x_link(e, "subsystem", i, "../../../../../class/input");
        char rdev[16];
        snprintf(rdev, sizeof(rdev), "13:%d", 64 + i);
        x_link(chr, rdev, i, "../../devices/virtual/input/%s/%s", in, ev);
        if (i >= IN_FIRST_PAD_EVENT) {
            int k = i - IN_FIRST_PAD_EVENT;
            char js[16];
            snprintf(js, sizeof(js), "js%d", k);
            js_part(x_link(cls, js, i, "../../devices/virtual/input/%s/%s", in, js));
            xnode *j = js_part(x_dir(d, js, i));
            js_part(x_file(j, "dev", i, A_JS_DEV));
            js_part(x_file(j, "uevent", i, A_JS_UEVENT));
            js_part(x_link(j, "device", i, "../../%s", in));
            js_part(x_link(j, "subsystem", i, "../../../../../class/input"));
            snprintf(rdev, sizeof(rdev), "13:%d", k);
            js_part(x_link(chr, rdev, i, "../../devices/virtual/input/%s/%s", in, js));
        }
    }
    x_file(proc, "devices", -1, A_PROC_DEVICES);
    x_file(proc, "handlers", -1, A_PROC_HANDLERS);
}
