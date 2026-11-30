/* SPDX-License-Identifier: MIT
 *
 * The graphics devices (gfx_boot, hooks.h): /dev/fb0 (fbdev.c),
 * /dev/input/event0-2 (evdev.c), /dev/tty0 and tty1-7 (vtdev.c), the /sys
 * and /proc files X looks at, the pseudo-terminals X's terminal emulators
 * need (pty.c, started from here), and what they share:
 *
 *   - the active virtual terminal: the display's (display.h), or the
 *     loader's own record when no display module switches VTs (the PC);
 *   - the ticker, a service thread started by the first open of a device:
 *     it sends the input packets that stayed quiet, wakes the pollers the
 *     display's thread could not (it never waits for k_lock), and marks
 *     the framebuffer's surface dirty once a frame (fbdev_tick);
 *   - the framebuffer's part of /sys (with the symbolic links X's fbdev
 *     support reads), a small file system mounted on synth.c's directories.
 */
#include "gfx.h"
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef AO_HOST
#include <pthread.h>
#include <time.h>
#else
#include <switch.h>
#endif

/* ---- the active VT ------------------------------------------------------------ */

static int g_own_vt = 1;
static int g_display_follows = 1;   /* display_active() can be trusted */
static int g_vt7_attached;

int gfx_vt_active(void)
{
    if (!g_display_follows && display_active() == g_own_vt)
        g_display_follows = 1;      /* the display caught up */
    return g_display_follows ? display_active() : g_own_vt;
}

void gfx_vt7_attach(void)
{
    if (g_vt7_attached)
        return;
    display_surface *s = fbdev_surface();
    if (!s) {
        /* VT 7 before /dev/fb0 (X activates its VT first): the buffer now. */
        if (fbdev_alloc())
            return;
        s = fbdev_surface();
    }
    display_register(GFX_VT, s);
    g_vt7_attached = 1;
}

int gfx_vt_switch(int vt)
{
    if (vt != 1 && vt != GFX_VT)
        return -LX_ENXIO;
    if (vt == GFX_VT)
        gfx_vt7_attach();
    display_switch(vt);
    g_own_vt = vt;
    g_display_follows = display_active() == vt;
    display_surface *s = fbdev_surface();
    if (vt == GFX_VT && s)
        s->dirty = 1;
    k_poll_wake();
    return 0;
}

/* ---- waiting and waking ---------------------------------------------------------- */

int gfx_must_stop(void)
{
    task *t = k_task();
    return t && (t->state != TASK_RUNNING || (t->sigpending & (1ULL << (LX_SIGKILL - 1))));
}

static volatile int g_need_wake;

static int k_trylock(void)
{
#ifdef AO_HOST
    return pthread_mutex_trylock(&k_lock) == 0;
#else
    return mutexTryLock(&k_lock);
#endif
}

void gfx_wake(int from_any)
{
    if (!from_any) {
        k_poll_wake();
        return;
    }
    /* A waiter checks under k_lock and sleeps releasing it: a wake-up
     * without k_lock could fall between the two and be lost. */
    if (k_trylock()) {
        k_poll_wake();
        ao_unlock(&k_lock);
    } else {
        g_need_wake = 1;   /* the ticker does it */
    }
}

void gfx_sleep_ns(int64_t ns)
{
    if (ns <= 0)
        return;
#ifdef AO_HOST
    struct timespec ts = {(time_t)(ns / 1000000000LL), (long)(ns % 1000000000LL)};
    nanosleep(&ts, NULL);
#else
    svcSleepThread(ns);
#endif
}

/* ---- the ticker ------------------------------------------------------------------- */

static void ticker(void *arg)
{
    (void)arg;
    while (!k_stopping) {
        int busy = fbdev_in_use() || evdev_in_use() || g_need_wake;
        gfx_sleep_ns(busy ? GFX_TICK_NS : 100000000);
        uint64_t now = k_now_ns();
        int sent = evdev_tick(now);
        if (sent || g_need_wake) {
            g_need_wake = 0;
            ao_lock(&k_lock);
            k_poll_wake();
            ao_unlock(&k_lock);
        }
        fbdev_tick(now);
    }
}

void gfx_start_ticker(void)
{
    static int started;
    if (started)
        return;
    started = 1;
    kplat_service_thread(ticker, NULL);
}

/* ---- the framebuffer's /sys entries ------------------------------------------------ *
 * X's fbdev support reads /sys/class/graphics/fb0/device/subsystem (a
 * symbolic link) to tell a platform framebuffer from a PCI one, and refuses
 * the device without it. synth.c makes files and directories only, so the
 * framebuffer's part of /sys is a small file system of its own (links,
 * directories, and files made when they are opened), mounted on synth.c's
 * directories, as Linux lays it out:
 *
 *   /sys/class/graphics/fb0 -> ../../devices/platform/ounce-fb/graphics/fb0
 *   /sys/devices/platform/ounce-fb/subsystem -> ../../../bus/platform
 *   /sys/devices/platform/ounce-fb/graphics/fb0/{dev,name,modes,...}
 *   /sys/devices/platform/ounce-fb/graphics/fb0/device -> ../../../ounce-fb */

typedef struct gnode gnode;
struct gnode {
    vnode vn;
    char name[64];
    gnode *parent;              /* NULL: a mounted root */
    gnode *child, *sibling;
    const char *target;         /* a link */
    void (*gen)(char *buf, size_t len);   /* a file: its contents now */
};

#define G(v) ((gnode *)(v)->priv)

static uint64_t g_gino = (1ULL << 40) + (1ULL << 32);
static const vops gsys_vops;

static int g_lookup(vnode *dir, const char *name, vnode **out)
{
    for (gnode *c = G(dir)->child; c; c = c->sibling)
        if (!strcmp(c->name, name)) {
            *out = vn_get(&c->vn);
            return 0;
        }
    return -LX_ENOENT;
}

static int g_readdir(vnode *dir, uint64_t *cookie, kdirent *out)
{
    uint64_t i = 0;
    for (gnode *c = G(dir)->child; c; c = c->sibling, i++) {
        if (i < *cookie)
            continue;
        snprintf(out->name, sizeof(out->name), "%s", c->name);
        out->ino = c->vn.ino;
        out->type = LX_S_ISLNK(c->vn.mode) ? LX_DT_LNK : LX_S_ISDIR(c->vn.mode) ? LX_DT_DIR : LX_DT_REG;
        *cookie = i + 1;
        return 0;
    }
    return 1;
}

static int g_readlink(vnode *n, char *buf, size_t len)
{
    if (!G(n)->target)
        return -LX_EINVAL;
    size_t l = strlen(G(n)->target);
    if (l > len)
        l = len;
    memcpy(buf, G(n)->target, l);
    return (int)l;
}

static void g_getattr(vnode *n, lx_stat *st)
{
    st->st_dev = n->dev;
    st->st_ino = n->ino;
    st->st_mode = n->mode;
    st->st_nlink = LX_S_ISDIR(n->mode) ? 2 : 1;
    st->st_size = G(n)->target ? (int64_t)strlen(G(n)->target) : LX_S_ISREG(n->mode) ? 4096 : 0;
    st->st_blksize = 4096;
    st->st_atime_ = st->st_mtime_ = st->st_ctime_ = (int64_t)(k_realtime_ns() / 1000000000ULL);
}

typedef struct {
    size_t len;
    char buf[256];
} gtext;

static long gt_pread(kfile *f, void *buf, size_t len, uint64_t off)
{
    gtext *t = f->priv;
    if (off >= t->len)
        return 0;
    if (len > t->len - off)
        len = t->len - off;
    memcpy(buf, t->buf + off, len);
    return (long)len;
}

static long gt_read(kfile *f, void *buf, size_t len)
{
    long r = gt_pread(f, buf, len, f->pos);
    if (r > 0)
        f->pos += (uint64_t)r;
    return r;
}

static void gt_close(kfile *f) { free(f->priv); }
static int gt_poll(kfile *f) { (void)f; return LX_POLLIN | LX_POLLRDNORM; }

static const fops gtext_fops = {.read = gt_read, .pread = gt_pread, .poll = gt_poll, .close = gt_close};

static int g_open(vnode *n, kfile *f)
{
    gnode *g = G(n);
    if (LX_S_ISDIR(n->mode))
        return 0;
    if (!g->gen)
        return -LX_ENXIO;
    if ((f->flags & LX_O_ACCMODE) != LX_O_RDONLY)
        return -LX_EACCES;
    gtext *t = calloc(1, sizeof(*t));
    if (!t)
        return -LX_ENOMEM;
    g->gen(t->buf, sizeof(t->buf));
    t->len = strlen(t->buf);
    f->ops = &gtext_fops;
    f->priv = t;
    return 0;
}

static vnode *g_parent(vnode *n) { return G(n)->parent ? &G(n)->parent->vn : n; }
static const char *g_name(vnode *n) { return G(n)->name; }

static const vops gsys_vops = {
    .lookup = g_lookup,
    .readdir = g_readdir,
    .readlink = g_readlink,
    .getattr = g_getattr,
    .open = g_open,
    .parent = g_parent,
    .name = g_name,
};

static gnode *g_new(gnode *dir, const char *name, uint32_t mode)
{
    gnode *n = calloc(1, sizeof(*n));
    n->vn.refs = 1;
    n->vn.mode = mode;
    n->vn.ino = g_gino++;
    n->vn.dev = 0x5;
    n->vn.ops = &gsys_vops;
    n->vn.priv = n;
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->parent = dir;
    if (dir) {
        n->sibling = dir->child;
        dir->child = n;
    }
    return n;
}

/* A root mounted on path, a directory of synth.c's (made with a file the
 * mount then hides). */
static gnode *g_mount(const char *path)
{
    char placeholder[128];
    snprintf(placeholder, sizeof(placeholder), "%s/.ao-gfx", path);
    synth_register_text(placeholder, "");
    vnode *mp = NULL;
    if (vfs_lookup(NULL, LX_AT_FDCWD, path, 1, &mp) || !LX_S_ISDIR(mp->mode) || mp->mounted) {
        klog("gfx: cannot mount on %s", path);
        if (mp)
            vn_put(mp);
        return NULL;
    }
    const char *base = strrchr(path, '/');
    gnode *root = g_new(NULL, base ? base + 1 : path, LX_S_IFDIR | 0755);
    vfs_mount(mp, &root->vn);   /* keeps mp's reference */
    return root;
}

static gnode *g_dir(gnode *dir, const char *name) { return g_new(dir, name, LX_S_IFDIR | 0755); }

static void g_link(gnode *dir, const char *name, const char *target)
{
    g_new(dir, name, LX_S_IFLNK | 0777)->target = target;
}

static void g_file(gnode *dir, const char *name, void (*gen)(char *, size_t))
{
    g_new(dir, name, LX_S_IFREG | 0444)->gen = gen;
}

static void gen_dev(char *b, size_t l) { snprintf(b, l, "29:0\n"); }
static void gen_name(char *b, size_t l) { snprintf(b, l, "ounce-fb\n"); }
static void gen_bpp(char *b, size_t l) { snprintf(b, l, "32\n"); }
static void gen_uevent(char *b, size_t l) { snprintf(b, l, "MAJOR=29\nMINOR=0\nDEVNAME=fb0\n"); }
static void gen_size(char *b, size_t l)
{
    int w, h;
    fbdev_mode(&w, &h);
    snprintf(b, l, "%d,%d\n", w, h);
}
static void gen_stride(char *b, size_t l)
{
    int w, h;
    fbdev_mode(&w, &h);
    snprintf(b, l, "%d\n", w * 4);
}
static void gen_modes(char *b, size_t l)
{
    int w, h;
    fbdev_mode(&w, &h);
    snprintf(b, l, "U:%dx%dp-60\n", w, h);
}
static void gen_blank(char *b, size_t l) { snprintf(b, l, "0\n"); }
static void gen_plat(char *b, size_t l) { snprintf(b, l, "DRIVER=ounce-fb\nMODALIAS=platform:ounce-fb\n"); }

static void sysfs_boot(void)
{
    synth_register_text("/sys/bus/platform/drivers_autoprobe", "1\n");
    gnode *plat = g_mount("/sys/devices/platform/ounce-fb");
    gnode *cls = g_mount("/sys/class/graphics");
    if (!plat || !cls)
        return;
    g_link(plat, "subsystem", "../../../bus/platform");
    g_file(plat, "uevent", gen_plat);
    gnode *fb = g_dir(g_dir(plat, "graphics"), "fb0");
    g_link(fb, "device", "../../../ounce-fb");
    g_link(fb, "subsystem", "../../../../../class/graphics");
    g_file(fb, "dev", gen_dev);
    g_file(fb, "name", gen_name);
    g_file(fb, "bits_per_pixel", gen_bpp);
    g_file(fb, "uevent", gen_uevent);
    g_file(fb, "virtual_size", gen_size);
    g_file(fb, "stride", gen_stride);
    g_file(fb, "modes", gen_modes);
    g_file(fb, "mode", gen_modes);
    g_file(fb, "blank", gen_blank);
    g_link(cls, "fb0", "../../devices/platform/ounce-fb/graphics/fb0");
}

/* ---- set up ----------------------------------------------------------------------- */

__attribute__((weak)) void gfx_host_boot(void) {}
/* Pseudo-terminals (pty.c), for terminal emulators in X: started here, the
 * graphics devices' boot being the loader's hook for devices. */
__attribute__((weak)) void pty_boot(void) {}

static void shutdown_gfx(void *arg)
{
    (void)arg;
    /* The display must stop reading the framebuffer before the memory
     * goes back (be_shutdown). */
    if (g_vt7_attached) {
        if (display_active() == GFX_VT)
            display_switch(1);
        display_unregister(GFX_VT);
        g_vt7_attached = 0;
    }
}

void gfx_boot(void)
{
    /* First, so that it runs last (after the display's own shutdown, which
     * may still show VT 7: the PC's final screenshot). */
    k_on_shutdown(shutdown_gfx, NULL);
    fbdev_boot();
    if (synth_register_dev("fb0", 0666, fbdev_open, 29, 0))
        klog("gfx: /dev/fb0 exists already");
    evdev_boot();
    vtdev_boot();
    pty_boot();

    /* What X, fbset and friends read. */
    int w, h;
    fbdev_mode(&w, &h);
    sysfs_boot();
    synth_register_text("/proc/fb", "0 ounce-fb\n");

    gfx_host_boot();
    klog("gfx: /dev/fb0 (%dx%d, VT %d), /dev/input/event0-2, /dev/tty0-7, /dev/ptmx", w, h, GFX_VT);
}
