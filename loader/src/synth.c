/* SPDX-License-Identifier: MIT
 *
 * The synthetic file systems: /dev, /proc and /sys. Files here are made
 * when they are opened (their contents are generated then), directories
 * may list their entries from the kernel's state (/proc/<pid>), and devices
 * set the file's operations themselves.
 */
#include "kernel.h"
#include "hooks.h"
#include "backend.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct snode snode;
typedef int (*gen_fn)(task *t, void *arg, char **out, size_t *len);   /* file contents */
typedef int (*link_fn)(task *t, void *arg, char *buf, size_t len);   /* symlink target */
typedef int (*dir_fn)(task *t, snode *dir, uint64_t *cookie, kdirent *out, const char *find, vnode **found);

struct snode {
    vnode vn;
    char name[64];
    snode *parent;
    snode *child, *sibling;  /* static children */
    gen_fn gen;
    link_fn link;
    dir_fn dyn;              /* dynamic entries, after the static ones */
    int (*dev_open)(kfile *f);
    void *arg;               /* gen/link/dyn argument (a pid for /proc/<pid>) */
    int temp;                /* freed when the last reference goes */
};

static const vops synth_vops;
static uint64_t g_ino = 1ULL << 40;

static snode *sn_new(snode *parent, const char *name, uint32_t mode)
{
    snode *n = calloc(1, sizeof(*n));
    n->vn.refs = 1;
    n->vn.mode = mode;
    n->vn.ino = g_ino++;
    n->vn.dev = 0x5;
    n->vn.ops = &synth_vops;
    n->vn.priv = n;
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->parent = parent ? parent : n;
    if (parent && !parent->temp) {
        n->sibling = parent->child;
        parent->child = n;
    }
    return n;
}

static snode *sn_temp(snode *parent, const char *name, uint32_t mode)
{
    snode *n = calloc(1, sizeof(*n));
    n->vn.refs = 1;
    n->vn.mode = mode;
    n->vn.ino = g_ino++;
    n->vn.dev = 0x5;
    n->vn.ops = &synth_vops;
    n->vn.priv = n;
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->parent = parent;
    vn_get(&parent->vn);
    n->temp = 1;
    return n;
}

#define S(v) ((snode *)(v)->priv)

static int dtype(uint32_t mode)
{
    switch (mode & LX_S_IFMT) {
    case LX_S_IFDIR: return LX_DT_DIR;
    case LX_S_IFLNK: return LX_DT_LNK;
    case LX_S_IFCHR: return LX_DT_CHR;
    default: return LX_DT_REG;
    }
}

static int s_lookup(vnode *dir, const char *name, vnode **out)
{
    snode *d = S(dir);
    for (snode *c = d->child; c; c = c->sibling)
        if (!strcmp(c->name, name)) {
            *out = vn_get(&c->vn);
            return 0;
        }
    if (d->dyn) {
        uint64_t cookie = 0;
        kdirent e;
        if (d->dyn(k_task(), d, &cookie, &e, name, out) == 0)
            return 0;
    }
    return -LX_ENOENT;
}

static int s_readdir(vnode *dir, uint64_t *cookie, kdirent *out)
{
    snode *d = S(dir);
    uint64_t i = 0;
    for (snode *c = d->child; c; c = c->sibling, i++) {
        if (i < *cookie)
            continue;
        snprintf(out->name, sizeof(out->name), "%s", c->name);
        out->ino = c->vn.ino;
        out->type = dtype(c->vn.mode);
        *cookie = i + 1;
        return 0;
    }
    if (!d->dyn)
        return 1;
    uint64_t sub = *cookie - i;
    int r = d->dyn(k_task(), d, &sub, out, NULL, NULL);
    if (r == 0)
        *cookie = i + sub;
    return r;
}

static int s_readlink(vnode *v, char *buf, size_t len)
{
    snode *n = S(v);
    if (!n->link)
        return -LX_EINVAL;
    return n->link(k_task(), n->arg, buf, len);
}

static void s_getattr(vnode *v, lx_stat *st)
{
    st->st_dev = v->dev;
    st->st_ino = v->ino;
    st->st_mode = v->mode;
    st->st_nlink = LX_S_ISDIR(v->mode) ? 2 : 1;
    st->st_blksize = 4096;
    uint64_t now = k_realtime_ns();
    st->st_atime_ = st->st_mtime_ = st->st_ctime_ = (int64_t)(now / 1000000000ULL);
    if ((v->mode & LX_S_IFMT) == LX_S_IFCHR)
        st->st_rdev = (uint64_t)(uintptr_t)S(v)->arg;
}

/* Generated files: the contents are made at open and kept in the file. */
typedef struct {
    char *buf;
    size_t len;
} genbuf;

static long gen_pread(kfile *f, void *buf, size_t len, uint64_t off)
{
    genbuf *g = f->priv;
    if (off >= g->len)
        return 0;
    if (len > g->len - off)
        len = g->len - off;
    memcpy(buf, g->buf + off, len);
    return (long)len;
}

static long gen_read(kfile *f, void *buf, size_t len)
{
    long r = gen_pread(f, buf, len, f->pos);
    if (r > 0)
        f->pos += r;
    return r;
}

static void gen_close(kfile *f)
{
    genbuf *g = f->priv;
    free(g->buf);
    free(g);
}

static int gen_poll(kfile *f) { (void)f; return LX_POLLIN | LX_POLLOUT; }

static const fops gen_fops = {
    .read = gen_read,
    .pread = gen_pread,
    .poll = gen_poll,
    .close = gen_close,
};

static int s_open(vnode *v, kfile *f)
{
    snode *n = S(v);
    if (n->dev_open)
        return n->dev_open(f);
    if (n->gen) {
        genbuf *g = calloc(1, sizeof(*g));
        int rc = n->gen(k_task(), n->arg, &g->buf, &g->len);
        if (rc) {
            free(g);
            return rc;
        }
        f->ops = &gen_fops;
        f->priv = g;
        return 0;
    }
    return LX_S_ISDIR(v->mode) ? 0 : -LX_ENXIO;
}

static void s_release(vnode *v)
{
    snode *n = S(v);
    if (n->temp) {
        vn_put(&n->parent->vn);
        free(n);
    }
}

static int s_follow(vnode *v, vnode **out);

static const vops synth_vops = {
    .lookup = s_lookup,
    .readdir = s_readdir,
    .readlink = s_readlink,
    .getattr = s_getattr,
    .open = s_open,
    .release = s_release,
    .follow = s_follow,
};

vnode *synth_parent(vnode *v) { return v->ops == &synth_vops ? &S(v)->parent->vn : NULL; }
const char *synth_name(vnode *v) { return v->ops == &synth_vops ? S(v)->name : NULL; }

/* ---- a growing text buffer -------------------------------------------- */

typedef struct {
    char *p;
    size_t len, cap;
} sbuf;

static void sb_printf(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;
        if (b->p && b->len + n < b->cap) {
            b->len += n;
            return;
        }
        size_t cap = (b->cap + n + 1) * 2;
        char *p = realloc(b->p, cap);
        if (!p)
            return;
        b->p = p;
        b->cap = cap;
    }
}

static int sb_done(sbuf *b, char **out, size_t *len)
{
    if (!b->p)
        b->p = calloc(1, 1);
    *out = b->p;
    *len = b->len;
    return 0;
}

/* ---- /dev --------------------------------------------------------------- */

static long null_read(kfile *f, void *b, size_t l) { (void)f; (void)b; (void)l; return 0; }
static long null_write(kfile *f, const void *b, size_t l) { (void)f; (void)b; return (long)l; }
static long null_pread(kfile *f, void *b, size_t l, uint64_t o) { (void)o; return null_read(f, b, l); }
static long null_pwrite(kfile *f, const void *b, size_t l, uint64_t o) { (void)o; return null_write(f, b, l); }
static long zero_read(kfile *f, void *b, size_t l) { (void)f; memset(b, 0, l); return (long)l; }
static long zero_pread(kfile *f, void *b, size_t l, uint64_t o) { (void)o; return zero_read(f, b, l); }
static long full_write(kfile *f, const void *b, size_t l) { (void)f; (void)b; (void)l; return -LX_ENOSPC; }
static long rand_read(kfile *f, void *b, size_t l) { (void)f; be_random(b, l); return (long)l; }
static long rand_pread(kfile *f, void *b, size_t l, uint64_t o) { (void)o; return rand_read(f, b, l); }
static int always_ready(kfile *f) { (void)f; return LX_POLLIN | LX_POLLOUT; }

static const fops null_fops = {.read = null_read, .write = null_write, .pread = null_pread,
                               .pwrite = null_pwrite, .poll = always_ready};
static const fops zero_fops = {.read = zero_read, .write = null_write, .pread = zero_pread,
                               .pwrite = null_pwrite, .poll = always_ready};
static const fops full_fops = {.read = zero_read, .write = full_write, .pread = zero_pread, .poll = always_ready};
static const fops rand_fops = {.read = rand_read, .write = null_write, .pread = rand_pread,
                               .pwrite = null_pwrite, .poll = always_ready};

static int open_null(kfile *f) { f->ops = &null_fops; return 0; }
static int open_zero(kfile *f) { f->ops = &zero_fops; return 0; }
static int open_full(kfile *f) { f->ops = &full_fops; return 0; }
static int open_rand(kfile *f) { f->ops = &rand_fops; return 0; }

/* /dev/console: the console, whoever opens it. */
static int open_console(kfile *f)
{
    kfile *c = tty_open_console();
    if (!c)
        return -LX_ENXIO;
    f->ops = c->ops;
    f->priv = c->priv;
    c->priv = NULL;
    c->ops = NULL;
    kfile_put(c);
    return 0;
}

/* ---- the controlling terminal ---------------------------------------------
 * Linux keeps one per session, set when the session's leader opens a
 * terminal or uses TIOCSCTTY. Here a pty records the session it belongs to
 * (pty.c); the console belongs to pid 1's session, the shell the loader
 * started and everything it runs, unless a session leader took it with
 * TIOCSCTTY (login's shell). The console's files are named /dev/console
 * (ttyname), so that what reopens its terminal by name after setsid gets
 * the console, not /dev/tty. /dev/tty opens the caller's, and a
 * process with none (a new session: setsid, daemons; or one that gave it
 * up with TIOCNOTTY) gets ENXIO, as on Linux. That matters: less, sudo and
 * ssh read their prompts from /dev/tty, so inside a terminal emulator it
 * must be that emulator's pty, not the console; and Kate and KWrite detach
 * (daemon()) whenever /dev/tty opens. */
static int g_console_sid;   /* TIOCSCTTY on the console took it for this session (0: none) */

int k_console_sid(void)
{
    if (g_console_sid) {
        /* Until its leader is gone: then it is pid 1's again (Linux would
         * leave it to nobody; the shell that ran login wants it back). */
        task *l = task_by_pid(g_console_sid);
        if (l && l->state == TASK_RUNNING && l->sid == g_console_sid)
            return g_console_sid;
        g_console_sid = 0;
    }
    return k_init_task ? k_init_task->sid : 1;
}

long k_console_sctty(void)
{
    task *t = k_task();
    if (!t || t->sid == k_console_sid())
        return 0;
    if (t->sid != t->pid || pty_of_session(t->sid))
        return -LX_EPERM;   /* only a session leader without a terminal, as on Linux */
    g_console_sid = t->sid;
    t->no_ctty = 0;
    return 0;
}

void k_tty_give_up(task *t, int fg)
{
    if (t->sid != t->pid) {
        t->no_ctty = 1;
        return;
    }
    for (task *o = k_tasks; o; o = o->next)
        if (o->sid == t->sid)
            o->no_ctty = 1;
    if (fg > 0) {
        k_signal_pgrp(fg, LX_SIGHUP);
        k_signal_pgrp(fg, LX_SIGCONT);
    }
}

long k_console_notty(int fg)
{
    task *t = k_task();
    if (!t || t->no_ctty || t->sid != k_console_sid() || pty_of_session(t->sid))
        return -LX_ENOTTY;
    k_tty_give_up(t, fg);
    return 0;
}

static int open_tty(kfile *f)
{
    task *t = k_task();
    if (!t)
        return open_console(f);
    if (t->no_ctty)
        return -LX_ENXIO;
    int r = pty_open_ctty(f, t->sid);
    if (r)
        return r < 0 ? r : 0;
    return t->sid == k_console_sid() ? open_console(f) : -LX_ENXIO;
}

static int fixed_link(task *t, void *arg, char *buf, size_t len)
{
    (void)t;
    size_t l = strlen(arg);
    if (l > len)
        l = len;
    memcpy(buf, arg, l);
    return (int)l;
}

static snode *mkdev(snode *dir, const char *name, int (*open)(kfile *), unsigned major, unsigned minor)
{
    snode *n = sn_new(dir, name, LX_S_IFCHR | 0666);
    n->dev_open = open;
    n->arg = (void *)(uintptr_t)((major << 8) | minor);
    return n;
}

static snode *mklink(snode *dir, const char *name, const char *target)
{
    snode *n = sn_new(dir, name, LX_S_IFLNK | 0777);
    n->link = fixed_link;
    n->arg = (void *)target;
    return n;
}

static snode *mkfile(snode *dir, const char *name, gen_fn gen, void *arg)
{
    snode *n = sn_new(dir, name, LX_S_IFREG | 0444);
    n->gen = gen;
    n->arg = arg;
    return n;
}

static int gen_text(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    *out = strdup(arg);
    *len = strlen(arg);
    return 0;
}

/* /proc/sys/kernel/random/uuid (a new version-4 UUID at each open) and
 * boot_id (one for the loader's run; arg non-NULL). systemd's prompt
 * script reads both around every command. */
static int gen_uuid(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    static uint8_t boot[16];
    static int have_boot;
    uint8_t b[16];
    if (arg && have_boot) {
        memcpy(b, boot, sizeof(b));
    } else {
        be_random(b, sizeof(b));
        b[6] = (uint8_t)((b[6] & 0x0f) | 0x40);
        b[8] = (uint8_t)((b[8] & 0x3f) | 0x80);
        if (arg) {
            memcpy(boot, b, sizeof(b));
            have_boot = 1;
        }
    }
    char *s = malloc(38);
    if (!s)
        return -LX_ENOMEM;
    snprintf(s, 38, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", b[0], b[1], b[2], b[3], b[4],
             b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    *out = s;
    *len = 37;
    return 0;
}

/* /proc/mounts: what vfs_init mounts (df, findmnt and file managers read
 * it). The SD card shows as a vfat mount with umask=000, which is how
 * hostfs.c presents it. */
static int gen_mounts(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    char buf[512];
    int n = snprintf(buf, sizeof(buf),
                     "rootfs / rootfs rw 0 0\nproc /proc proc rw,nosuid,nodev,noexec 0 0\n"
                     "sysfs /sys sysfs rw,nosuid,nodev,noexec 0 0\ndevtmpfs /dev devtmpfs rw,nosuid 0 0\n"
                     "devpts /dev/pts devpts rw,nosuid,noexec,gid=5,mode=620 0 0\n%s",
                     k_hostfs_dir ? "sdcard /mnt/sd vfat rw,relatime,fmask=0000,dmask=0000 0 0\n" : "");
    *out = strdup(buf);
    *len = n > 0 ? (size_t)n : 0;
    return *out ? 0 : -LX_ENOMEM;
}

/* /proc/self/mountinfo: the mounts of /proc/mounts, with the ids statx
 * reports (fs.c's fs_where). */
static int gen_mountinfo(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    char buf[1024];
    int n = snprintf(buf, sizeof(buf),
                     "%d 1 0:21 / / rw,relatime shared:1 - rootfs rootfs rw\n"
                     "%d %d 0:22 / /proc rw,nosuid,nodev,noexec,relatime shared:2 - proc proc rw\n"
                     "%d %d 0:23 / /sys rw,nosuid,nodev,noexec,relatime shared:3 - sysfs sysfs rw\n"
                     "%d %d 0:24 / /dev rw,nosuid,relatime shared:4 - devtmpfs devtmpfs rw,mode=755\n"
                     "%d %d 0:25 / /dev/pts rw,nosuid,noexec,relatime shared:5 - devpts devpts rw,gid=5,mode=620\n",
                     K_MNT_ROOT, K_MNT_PROC, K_MNT_ROOT, K_MNT_SYS, K_MNT_ROOT, K_MNT_DEV, K_MNT_ROOT, K_MNT_DEVPTS,
                     K_MNT_DEV);
    if (k_hostfs_dir && n > 0 && (size_t)n < sizeof(buf))
        n += snprintf(buf + n, sizeof(buf) - (size_t)n,
                      "%d %d 0:26 / /mnt/sd rw,relatime shared:6 - vfat sdcard rw,fmask=0000,dmask=0000\n", K_MNT_SD,
                      K_MNT_ROOT);
    *out = strdup(buf);
    *len = n > 0 ? (size_t)n : 0;
    return *out ? 0 : -LX_ENOMEM;
}

/* ---- /proc ------------------------------------------------------------ */

#define PID(arg) ((int)(intptr_t)(arg))

static task *proc_task(void *arg, task *self)
{
    int pid = PID(arg);
    return pid ? task_by_pid(pid) : self;
}

static int link_self(task *t, void *arg, char *buf, size_t len)
{
    (void)arg;
    char s[16];
    int n = snprintf(s, sizeof(s), "%d", t ? t->pid : 1);
    if ((size_t)n > len)
        n = (int)len;
    memcpy(buf, s, n);
    return n;
}

static int link_exe(task *self, void *arg, char *buf, size_t len)
{
    task *t = proc_task(arg, self);
    if (!t)
        return -LX_ENOENT;
    size_t l = strlen(t->exe);
    if (l > len)
        l = len;
    memcpy(buf, t->exe, l);
    return (int)l;
}

static int link_cwd(task *self, void *arg, char *buf, size_t len)
{
    task *t = proc_task(arg, self);
    if (!t || !t->cwd)
        return -LX_ENOENT;
    char p[K_PATH_MAX];
    int r = vfs_path_of(t->cwd, p, sizeof(p));
    if (r < 0)
        return r;
    size_t l = strlen(p);
    if (l > len)
        l = len;
    memcpy(buf, p, l);
    return (int)l;
}

static int gen_cmdline(task *self, void *arg, char **out, size_t *len)
{
    task *t = proc_task(arg, self);
    if (!t)
        return -LX_ENOENT;
    *out = malloc(t->cmdline_len + 1);
    memcpy(*out, t->cmdline ? t->cmdline : "", t->cmdline_len);
    *len = t->cmdline_len;
    return 0;
}

/* /proc/<pid>/auxv: the auxv exec.c built for the program (rustix reads it
 * when PR_GET_AUXV is too old; the pairs of words follow the ELF ABI's
 * layout, NUL-padded to 512 bytes as Linux does). */
static int gen_auxv(task *self, void *arg, char **out, size_t *len)
{
    task *t = proc_task(arg, self);
    if (!t || !t->auxv)
        return -LX_ENOENT;
    size_t n = t->auxv_len;
    char *b = malloc(n);
    if (!b)
        return -LX_ENOMEM;
    memcpy(b, t->auxv, n);
    *out = b;
    *len = n;
    return 0;
}

/* ---- thread names: /proc/<pid>/comm and /proc/<pid>/task/<tid>/comm --------
 * The name of the process's main thread (the process's name), or of one of
 * its threads: proc.c's k_thread_name. Writing one renames that thread, for
 * its own process only (EINVAL otherwise, as on Linux): glibc's
 * pthread_setname_np names a thread other than the caller this way. Its
 * argument: TASK_ARG(pid, tid), with tid 0 for the main thread. */
#define TASK_ARG(pid, tid) ((void *)(uintptr_t)(((uint64_t)(uint32_t)(pid) << 32) | (uint32_t)(tid)))
#define ARG_PID(arg) ((int)((uintptr_t)(arg) >> 32))
#define ARG_TID(arg) ((int)((uintptr_t)(arg) & 0xffffffffu))

/* t's live thread tid, or NULL. */
static ao_thread *thread_of(task *t, int tid)
{
    for (ao_thread *th = k_live; th; th = th->live_next)
        if (th->task == t && th->tid == tid)
            return th;
    return NULL;
}

/* The name of thread tid of t (0 or t->pid: the main thread), or NULL. */
static const char *name_of(task *t, int tid)
{
    if (!tid || tid == t->pid)
        return t->comm;
    ao_thread *th = thread_of(t, tid);
    return th ? k_thread_name(th) : NULL;
}

typedef struct {
    char text[24];      /* the name and a newline, as read */
    size_t len;
    int pid, tid;
} commfile;

static long comm_pread(kfile *f, void *buf, size_t len, uint64_t off)
{
    commfile *c = f->priv;
    if (off >= c->len)
        return 0;
    if (len > c->len - off)
        len = c->len - off;
    memcpy(buf, c->text + off, len);
    return (long)len;
}

static long comm_read(kfile *f, void *buf, size_t len)
{
    long r = comm_pread(f, buf, len, f->pos);
    if (r > 0)
        f->pos += (uint64_t)r;
    return r;
}

static long comm_write(kfile *f, const void *buf, size_t len)
{
    commfile *c = f->priv;
    task *t = task_by_pid(c->pid);
    if (!t)
        return -LX_ESRCH;
    if (t != k_task())
        return -LX_EINVAL;
    size_t n = len > 15 ? 15 : len;
    if (!c->tid || c->tid == t->pid) {
        memcpy(t->comm, buf, n);
        t->comm[n] = 0;
        return (long)len;
    }
    ao_thread *th = thread_of(t, c->tid);
    if (!th)
        return -LX_ESRCH;
    k_set_thread_name(th, buf, n);
    return (long)len;
}

static void comm_close(kfile *f) { free(f->priv); }

static const fops comm_fops = {
    .read = comm_read,
    .pread = comm_pread,
    .write = comm_write,
    .poll = gen_poll,
    .close = comm_close,
};

static int open_comm(kfile *f)
{
    void *arg = S(f->vn)->arg;
    task *t = task_by_pid(ARG_PID(arg));
    const char *name = t ? name_of(t, ARG_TID(arg)) : NULL;
    if (!name)
        return -LX_ENOENT;
    commfile *c = calloc(1, sizeof(*c));
    if (!c)
        return -LX_ENOMEM;
    c->len = (size_t)snprintf(c->text, sizeof(c->text), "%s\n", name);
    c->pid = t->pid;
    c->tid = ARG_TID(arg);
    f->ops = &comm_fops;
    f->priv = c;
    return 0;
}

static int gen_maps(task *self, void *arg, char **out, size_t *len)
{
    task *t = proc_task(arg, self);
    if (!t || !t->mm)
        return -LX_ENOENT;
    size_t cap = 64 * 1024;
    char *p = malloc(cap);
    mm_describe(t->mm, p, cap);
    *out = p;
    *len = strlen(p);
    return 0;
}

/* stat and status, of the process (its main thread: id = pid) or of one of
 * its threads (/proc/<pid>/task/<tid>): its id and name. */
static int stat_text(task *t, int id, const char *name, char **out, size_t *len)
{
    sbuf b = {0};
    uint64_t ut, cut;
    k_task_times(t, &ut, &cut);   /* its CPU time and its reaped children's, all of it user time (ksignal.c) */
    sb_printf(&b, "%d (%s) %c %d %d %d 0 -1 4194560 0 0 0 0 %llu 0 %llu 0 20 0 %d 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
              id, name, t->state == TASK_ZOMBIE ? 'Z' : t->jc_stopped ? 'T' : 'R', t->ppid, t->pgid, t->sid,
              (unsigned long long)ut, (unsigned long long)cut, t->nthreads ? t->nthreads : 1);
    return sb_done(&b, out, len);
}

static int gen_stat(task *self, void *arg, char **out, size_t *len)
{
    task *t = proc_task(arg, self);
    if (!t)
        return -LX_ENOENT;
    return stat_text(t, t->pid, t->comm, out, len);
}

static int status_text(task *t, int id, const char *name, char **out, size_t *len)
{
    sbuf b = {0};
    const kcred *c = &t->cred;
    sb_printf(&b, "Name:\t%s\nUmask:\t%04o\nState:\t%s\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\n"
                  "Uid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nGroups:\t",
              name, t->umask, t->state == TASK_ZOMBIE ? "Z (zombie)" : t->jc_stopped ? "T (stopped)" : "R (running)",
              t->pid, id, t->ppid,
              c->uid, c->euid, c->suid, c->fsuid, c->gid, c->egid, c->sgid, c->fsgid);
    for (uint32_t i = 0; i < c->ngroups; i++)
        sb_printf(&b, "%u ", c->groups[i]);
    /* The capabilities follow the effective uid (cred.c): all 41 for root. */
    const char *caps = c->euid == 0 ? "000001ffffffffff" : "0000000000000000";
    /* Signals (ksignal.c): queued, pending for the thread (id) and for the
     * process, blocked by the thread, ignored, caught. */
    uint64_t pnd = 0, blk = 0, ign = 0, cgt = 0;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && o->tid == id) {
            pnd = o->sig_pending;
            blk = o->sigmask;
            break;
        }
    for (int i = 1; i <= LX_NSIG; i++) {
        if (t->sigact[i].handler == LX_SIG_IGN)
            ign |= 1ULL << (i - 1);
        else if (t->sigact[i].handler != LX_SIG_DFL)
            cgt |= 1ULL << (i - 1);
    }
    sb_printf(&b, "\nSigQ:\t%d/4096\nSigPnd:\t%016llx\nShdPnd:\t%016llx\nSigBlk:\t%016llx\nSigIgn:\t%016llx"
                  "\nSigCgt:\t%016llx",
              t->nqueued, (unsigned long long)pnd, (unsigned long long)t->sigpending, (unsigned long long)blk,
              (unsigned long long)ign, (unsigned long long)cgt);
    sb_printf(&b, "\nThreads:\t%d\nVmRSS:\t0 kB\nCapInh:\t0000000000000000\nCapPrm:\t%s\nCapEff:\t%s\n"
                  "CapBnd:\t000001ffffffffff\nCapAmb:\t0000000000000000\nNoNewPrivs:\t0\n",
              t->nthreads ? t->nthreads : 1, caps, caps);
    return sb_done(&b, out, len);
}

static int gen_status(task *self, void *arg, char **out, size_t *len)
{
    task *t = proc_task(arg, self);
    if (!t)
        return -LX_ENOENT;
    return status_text(t, t->pid, t->comm, out, len);
}

/* ---- /proc/<pid>/task: one directory per live thread (ps -L, top -H, and
 * pthread_setname_np's comm), named by its id, as on Linux. ----------------- */

static int gen_tstat(task *self, void *arg, char **out, size_t *len)
{
    (void)self;
    task *t = task_by_pid(ARG_PID(arg));
    const char *name = t ? name_of(t, ARG_TID(arg)) : NULL;
    return name ? stat_text(t, ARG_TID(arg), name, out, len) : -LX_ENOENT;
}

static int gen_tstatus(task *self, void *arg, char **out, size_t *len)
{
    (void)self;
    task *t = task_by_pid(ARG_PID(arg));
    const char *name = t ? name_of(t, ARG_TID(arg)) : NULL;
    return name ? status_text(t, ARG_TID(arg), name, out, len) : -LX_ENOENT;
}

static int dyn_tiddir(task *self, snode *dir, uint64_t *cookie, kdirent *out, const char *find, vnode **found)
{
    static const struct {
        const char *name;
        uint32_t mode;
    } ents[] = {{"comm", LX_S_IFREG | 0644}, {"stat", LX_S_IFREG | 0444}, {"status", LX_S_IFREG | 0444}};
    (void)self;
    const int n = sizeof(ents) / sizeof(ents[0]);
    if (find) {
        for (int i = 0; i < n; i++) {
            if (strcmp(find, ents[i].name))
                continue;
            snode *c = sn_temp(dir, find, ents[i].mode);
            c->arg = dir->arg;
            if (i == 0)
                c->dev_open = open_comm;
            else
                c->gen = i == 1 ? gen_tstat : gen_tstatus;
            *found = &c->vn;
            return 0;
        }
        return -LX_ENOENT;
    }
    if (*cookie >= (uint64_t)n)
        return 1;
    snprintf(out->name, sizeof(out->name), "%s", ents[*cookie].name);
    out->ino = 0x50000 + *cookie;
    out->type = dtype(ents[*cookie].mode);
    (*cookie)++;
    return 0;
}

static int dyn_taskdir(task *self, snode *dir, uint64_t *cookie, kdirent *out, const char *find, vnode **found)
{
    task *t = proc_task(dir->arg, self);
    if (!t)
        return find ? -LX_ENOENT : 1;
    if (find) {
        char *end;
        long tid = strtol(find, &end, 10);
        if (*end || tid <= 0 || !thread_of(t, (int)tid))
            return -LX_ENOENT;
        snode *d = sn_temp(dir, find, LX_S_IFDIR | 0555);
        d->arg = TASK_ARG(t->pid, tid);
        d->dyn = dyn_tiddir;
        *found = &d->vn;
        return 0;
    }
    uint64_t i = 0;
    for (ao_thread *th = k_live; th; th = th->live_next) {
        if (th->task != t || i++ < *cookie)
            continue;
        snprintf(out->name, sizeof(out->name), "%d", th->tid);
        out->ino = 0x60000 + (uint64_t)th->tid;
        out->type = LX_DT_DIR;
        *cookie = i;
        return 0;
    }
    return 1;
}

/* /proc/<pid>/fd: one symlink per descriptor. */
static int link_fd(task *self, void *arg, char *buf, size_t len)
{
    uintptr_t a = (uintptr_t)arg;
    task *t = proc_task((void *)(a >> 16), self);
    int fd = (int)(a & 0xffff);
    if (!t || !t->fdt || fd >= K_MAX_FDS || !t->fdt->fd[fd])
        return -LX_ENOENT;
    kfile *f = t->fdt->fd[fd];
    char p[K_PATH_MAX];
    if (f->vn) {
        int r = vfs_path_of(f->vn, p, sizeof(p));
        if (r < 0)
            snprintf(p, sizeof(p), "%s", f->path);
    } else {
        snprintf(p, sizeof(p), "%s", f->path[0] ? f->path : "anon_inode:[unknown]");
    }
    size_t l = strlen(p);
    if (l > len)
        l = len;
    memcpy(buf, p, l);
    return (int)l;
}

/* /proc/<pid>/fd/N of a socket is a magic link, as on Linux: stat follows
 * it to the socket itself (S_IFSOCK, the inode its name and /proc/net
 * show), which is how lsof finds what a process's sockets are; opening it
 * gives ENXIO (s_open). Other files follow their path. */
static int s_follow(vnode *v, vnode **out)
{
    snode *n = S(v);
    if (n->link != link_fd)
        return -LX_ENOENT;
    uintptr_t a = (uintptr_t)n->arg;
    task *t = proc_task((void *)(a >> 16), k_task());
    int fd = (int)(a & 0xffff);
    if (!t || !t->fdt || fd >= K_MAX_FDS || !t->fdt->fd[fd])
        return -LX_ENOENT;
    kfile *f = t->fdt->fd[fd];
    if (f->vn || !(f->flags & K_O_SOCKET) || strncmp(f->path, "socket:[", 8))
        return -LX_ENOENT;
    snode *s = sn_temp(n->parent, n->name, LX_S_IFSOCK | 0777);
    s->vn.ino = strtoull(f->path + 8, NULL, 10);
    s->vn.dev = 0xc;   /* fs.c's fstat of a socket says the same */
    *out = &s->vn;
    return 0;
}

static int dyn_fd(task *self, snode *dir, uint64_t *cookie, kdirent *out, const char *find, vnode **found)
{
    task *t = proc_task(dir->arg, self);
    if (!t || !t->fdt)
        return find ? -LX_ENOENT : 1;
    if (find) {
        char *end;
        long fd = strtol(find, &end, 10);
        if (*end || fd < 0 || fd >= K_MAX_FDS || !t->fdt->fd[fd])
            return -LX_ENOENT;
        snode *n = sn_temp(dir, find, LX_S_IFLNK | 0700);
        n->link = link_fd;
        n->arg = (void *)(((uintptr_t)t->pid << 16) | (uintptr_t)fd);
        *found = &n->vn;
        return 0;
    }
    for (int fd = (int)*cookie; fd < K_MAX_FDS; fd++) {
        if (!t->fdt->fd[fd])
            continue;
        snprintf(out->name, sizeof(out->name), "%d", fd);
        out->ino = 0x10000 + fd;
        out->type = LX_DT_LNK;
        *cookie = fd + 1;
        return 0;
    }
    return 1;
}

/* /proc/<pid> itself */
static snode *g_pid_template;

static snode *make_piddir(snode *proc, const char *name, int pid)
{
    snode *d = sn_temp(proc, name, LX_S_IFDIR | 0555);
    d->arg = (void *)(intptr_t)pid;
    return d;
}

static int dyn_piddir(task *self, snode *dir, uint64_t *cookie, kdirent *out, const char *find, vnode **found)
{
    static const struct {
        const char *name;
        uint32_t mode;
    } ents[] = {{"exe", LX_S_IFLNK | 0777}, {"cwd", LX_S_IFLNK | 0777}, {"fd", LX_S_IFDIR | 0500},
                {"cmdline", LX_S_IFREG | 0444}, {"comm", LX_S_IFREG | 0644}, {"maps", LX_S_IFREG | 0444},
                {"stat", LX_S_IFREG | 0444}, {"status", LX_S_IFREG | 0444}, {"mounts", LX_S_IFREG | 0444},
                {"mountinfo", LX_S_IFREG | 0444}, {"task", LX_S_IFDIR | 0555}, {"net", LX_S_IFLNK | 0777},
                {"auxv", LX_S_IFREG | 0444}};
    (void)self;
    (void)g_pid_template;
    const int n = sizeof(ents) / sizeof(ents[0]);
    if (find) {
        for (int i = 0; i < n; i++) {
            if (strcmp(find, ents[i].name))
                continue;
            snode *c = sn_temp(dir, find, ents[i].mode);
            c->arg = dir->arg;
            switch (i) {
            case 0: c->link = link_exe; break;
            case 1: c->link = link_cwd; break;
            case 2: c->dyn = dyn_fd; break;
            case 3: c->gen = gen_cmdline; break;
            case 4:
                c->dev_open = open_comm;
                c->arg = TASK_ARG(PID(dir->arg), 0);
                break;
            case 5: c->gen = gen_maps; break;
            case 6: c->gen = gen_stat; break;
            case 7: c->gen = gen_status; break;
            case 8: c->gen = gen_mounts; break;
            case 9: c->gen = gen_mountinfo; break;
            case 10: c->dyn = dyn_taskdir; break;
            case 11:   /* every process sees the one network (netif.c's /proc/net) */
                c->link = fixed_link;
                c->arg = "/proc/net";
                break;
            case 12: c->gen = gen_auxv; break;
            }
            *found = &c->vn;
            return 0;
        }
        return -LX_ENOENT;
    }
    if (*cookie >= (uint64_t)n)
        return 1;
    snprintf(out->name, sizeof(out->name), "%s", ents[*cookie].name);
    out->ino = 0x20000 + *cookie;
    out->type = dtype(ents[*cookie].mode);
    (*cookie)++;
    return 0;
}

static int dyn_proc(task *self, snode *dir, uint64_t *cookie, kdirent *out, const char *find, vnode **found)
{
    (void)self;
    if (find) {
        char *end;
        long pid = strtol(find, &end, 10);
        task *t = (*end || pid <= 0) ? NULL : task_by_pid((int)pid);
        if (!t)
            return -LX_ENOENT;
        snode *d = make_piddir(dir, find, (int)pid);
        d->dyn = dyn_piddir;
        *found = &d->vn;
        return 0;
    }
    uint64_t i = 0;
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state == TASK_DEAD)
            continue;
        if (i++ < *cookie)
            continue;
        snprintf(out->name, sizeof(out->name), "%d", t->pid);
        out->ino = 0x30000 + t->pid;
        out->type = LX_DT_DIR;
        *cookie = i;
        return 0;
    }
    return 1;
}

/* Shared memory's pages (shm.c): Shmem (shared anonymous memory, memfds,
 * SysV segments) and, with it, Cached (files' page caches too), as Linux
 * counts tmpfs pages. Both are arena pages, in MemTotal's "used". */
size_t shm_total_bytes(void);
size_t shm_file_bytes(void);

static int gen_meminfo(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    size_t total, used;
    be_arena_stats(&total, &used);
    sbuf b = {0};
    sb_printf(&b, "MemTotal:       %zu kB\nMemFree:        %zu kB\nMemAvailable:   %zu kB\nBuffers:               0 kB\n"
                  "Cached:         %8zu kB\nSwapTotal:              0 kB\nSwapFree:               0 kB\n"
                  "Shmem:          %8zu kB\n",
              total >> 10, (total - used) >> 10, (total - used) >> 10, (shm_total_bytes() + shm_file_bytes()) >> 10,
              shm_total_bytes() >> 10);
    return sb_done(&b, out, len);
}

/* /proc/sysvipc/shm (ipc.c). */
int ipc_shm_text(char **out, size_t *len);
static int gen_sysvshm(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    return ipc_shm_text(out, len);
}

static int gen_cpuinfo(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    sbuf b = {0};
    for (int i = 0; i < 6; i++)
        sb_printf(&b, "processor\t: %d\nBogoMIPS\t: 62.50\nFeatures\t: fp asimd aes pmull sha1 sha2 crc32 atomics fphp "
                      "asimdhp asimdrdm lrcpc dcpop asimddp\nCPU implementer\t: 0x41\nCPU architecture: 8\n"
                      "CPU variant\t: 0x1\nCPU part\t: 0xd4b\nCPU revision\t: 1\n\n", i);
    return sb_done(&b, out, len);
}

static int gen_uptime(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    sbuf b = {0};
    uint64_t ns = k_now_ns();
    sb_printf(&b, "%llu.%02llu 0.00\n", (unsigned long long)(ns / 1000000000ULL),
              (unsigned long long)(ns / 10000000ULL % 100));
    return sb_done(&b, out, len);
}

static int gen_procstat(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    sbuf b = {0};
    sb_printf(&b, "cpu  0 0 0 0 0 0 0 0 0 0\n");
    for (int i = 0; i < 6; i++)
        sb_printf(&b, "cpu%d 0 0 0 0 0 0 0 0 0 0\n", i);
    sb_printf(&b, "btime %llu\nprocesses 1\nprocs_running 1\nprocs_blocked 0\n",
              (unsigned long long)((k_realtime_ns() - k_now_ns()) / 1000000000ULL));
    return sb_done(&b, out, len);
}

/* /proc/<pid>/fd/N as Linux's "magic link": the open file itself, which a
 * path lookup goes on from (vfs.c), not the path it had: a deleted file, or
 * an O_TMPFILE one, is still reached through it (GLib names its O_TMPFILE
 * files with linkat of /proc/self/fd/N; bash's /dev/stdin is one). A new
 * reference to that file's vnode, or NULL: not such a link, a file with no
 * vnode (a pipe, a socket: then the link's text is followed, as before),
 * or another user's process (unless root). */
vnode *synth_fd_vnode(vnode *v)
{
    if (v->ops != &synth_vops || S(v)->link != link_fd)
        return NULL;
    uintptr_t a = (uintptr_t)S(v)->arg;
    task *self = k_task(), *t = proc_task((void *)(a >> 16), self);
    int fd = (int)(a & 0xffff);
    if (!t || !t->fdt || fd >= K_MAX_FDS || !t->fdt->fd[fd] || !t->fdt->fd[fd]->vn)
        return NULL;
    if (self && t != self && self->cred.fsuid != 0 && self->cred.fsuid != t->cred.uid)
        return NULL;
    return vn_get(t->fdt->fd[fd]->vn);
}

/* ---- registration (graphics devices, /sys files) -------------------------- */

static snode *g_dev, *g_proc, *g_sys;

static snode *child_named(snode *d, const char *name)
{
    for (snode *c = d->child; c; c = c->sibling)
        if (!strcmp(c->name, name))
            return c;
    return NULL;
}

/* The directory for path's last component, made as needed; *last points at
 * that component inside buf. */
static snode *dir_for(snode *top, char *buf, char **last)
{
    snode *d = top;
    char *p = buf;
    for (;;) {
        while (*p == '/')
            p++;
        char *slash = strchr(p, '/');
        if (!slash) {
            *last = p;
            return *p ? d : NULL;
        }
        *slash = 0;
        snode *c = child_named(d, p);
        if (!c)
            c = sn_new(d, p, LX_S_IFDIR | 0755);
        else if (!LX_S_ISDIR(c->vn.mode))
            return NULL;
        d = c;
        p = slash + 1;
    }
}

int synth_register_dev(const char *path, uint32_t mode, int (*open)(kfile *f), unsigned major, unsigned minor)
{
    char buf[128], *last;
    snprintf(buf, sizeof(buf), "%s", path);
    snode *d = dir_for(g_dev, buf, &last);
    if (!d || child_named(d, last))
        return -1;
    mkdev(d, last, open, major, minor)->vn.mode = LX_S_IFCHR | (mode & 07777);
    return 0;
}

/* The directory under /proc, /sys or /dev for abs_path's last component,
 * made as needed; *last points at that component in buf. NULL when the
 * path is elsewhere, or names something that exists. */
static snode *reg_dir(const char *abs_path, char *buf, size_t len, char **last)
{
    snode *top = !strncmp(abs_path, "/sys/", 5) ? g_sys : !strncmp(abs_path, "/proc/", 6) ? g_proc
               : !strncmp(abs_path, "/dev/", 5) ? g_dev : NULL;
    if (!top)
        return NULL;
    snprintf(buf, len, "%s", strchr(abs_path + 1, '/') + 1);
    snode *d = dir_for(top, buf, last);
    return d && !child_named(d, *last) ? d : NULL;
}

int synth_register_text(const char *abs_path, const char *content)
{
    char buf[256], *last;
    snode *d = reg_dir(abs_path, buf, sizeof(buf), &last);
    if (!d)
        return -1;
    mkfile(d, last, gen_text, strdup(content));
    return 0;
}

int synth_register_gen(const char *abs_path, synth_gen_fn gen, void *arg)
{
    char buf[256], *last;
    snode *d = reg_dir(abs_path, buf, sizeof(buf), &last);
    if (!d)
        return -1;
    mkfile(d, last, gen, arg);
    return 0;
}

int synth_register_link(const char *abs_path, const char *target)
{
    char buf[256], *last;
    snode *d = reg_dir(abs_path, buf, sizeof(buf), &last);
    if (!d)
        return -1;
    mklink(d, last, strdup(target));
    return 0;
}

/* ---- set up -------------------------------------------------------------- */

vnode *synth_dev(void) { return &g_dev->vn; }
vnode *synth_proc(void) { return &g_proc->vn; }
vnode *synth_sys(void) { return &g_sys->vn; }

void synth_init(vnode *root)
{
    (void)root;
    g_dev = sn_new(NULL, "dev", LX_S_IFDIR | 0755);
    mkdev(g_dev, "null", open_null, 1, 3);
    mkdev(g_dev, "zero", open_zero, 1, 5);
    mkdev(g_dev, "full", open_full, 1, 7);
    mkdev(g_dev, "random", open_rand, 1, 8);
    mkdev(g_dev, "urandom", open_rand, 1, 9);
    mkdev(g_dev, "tty", open_tty, 5, 0);
    mkdev(g_dev, "console", open_console, 5, 1);
    mklink(g_dev, "stdin", "/proc/self/fd/0");
    mklink(g_dev, "stdout", "/proc/self/fd/1");
    mklink(g_dev, "stderr", "/proc/self/fd/2");
    mklink(g_dev, "fd", "/proc/self/fd");
    /* POSIX shared memory (shm_open, sem_open): a volatile directory of its
     * own (vfs.c makes it, 01777), so that its names do not mix with /tmp's. */
    mklink(g_dev, "shm", "/run/shm");
    sn_new(g_dev, "pts", LX_S_IFDIR | 0755);

    g_proc = sn_new(NULL, "proc", LX_S_IFDIR | 0555);
    g_proc->dyn = dyn_proc;
    snode *self = sn_new(g_proc, "self", LX_S_IFLNK | 0777);
    self->link = link_self;
    snode *ts = sn_new(g_proc, "thread-self", LX_S_IFLNK | 0777);
    ts->link = link_self;
    mkfile(g_proc, "meminfo", gen_meminfo, NULL);
    mkfile(g_proc, "cpuinfo", gen_cpuinfo, NULL);
    mkfile(g_proc, "uptime", gen_uptime, NULL);
    mkfile(g_proc, "stat", gen_procstat, NULL);
    mkfile(g_proc, "version", gen_text, "Linux version 6.12.0-ubuntu-ounce (ubuntu-ounce loader under Horizon) #1 SMP\n");
    mkfile(g_proc, "filesystems", gen_text, "nodev\tproc\nnodev\tdevtmpfs\nnodev\ttmpfs\n");
    mkfile(g_proc, "mounts", gen_mounts, NULL);
    mkfile(g_proc, "loadavg", gen_text, "0.00 0.00 0.00 1/1 1\n");
    snode *ipc = sn_new(g_proc, "sysvipc", LX_S_IFDIR | 0555);
    mkfile(ipc, "shm", gen_sysvshm, NULL);
    snode *psys = sn_new(g_proc, "sys", LX_S_IFDIR | 0555);
    snode *kern = sn_new(psys, "kernel", LX_S_IFDIR | 0555);
    mkfile(kern, "osrelease", gen_text, "6.12.0-ubuntu-ounce\n");
    mkfile(kern, "hostname", gen_text, "alarm\n");
    mkfile(kern, "ngroups_max", gen_text, "65536\n");
    mkfile(kern, "pid_max", gen_text, "4194304\n");
    mkfile(kern, "ostype", gen_text, "Linux\n");
    mkfile(kern, "version", gen_text, "#1 SMP PREEMPT_DYNAMIC ubuntu-ounce\n");
    mkfile(kern, "domainname", gen_text, "(none)\n");
    snode *rnd = sn_new(kern, "random", LX_S_IFDIR | 0555);
    mkfile(rnd, "uuid", gen_uuid, NULL);
    mkfile(rnd, "boot_id", gen_uuid, (void *)1);
    mkfile(rnd, "entropy_avail", gen_text, "256\n");
    mkfile(rnd, "poolsize", gen_text, "256\n");
    /* SysV shared memory's limits (ipc.c: Linux's defaults). */
    mkfile(kern, "shmmax", gen_text, "18446744073692774399\n");
    mkfile(kern, "shmall", gen_text, "18446744073692774399\n");
    mkfile(kern, "shmmni", gen_text, "4096\n");
    /* The ids of users a user namespace does not map. bubblewrap reads them
     * first; there are no namespaces here (clone and unshare say EPERM),
     * which it then reports as glycin knows it: glycin loads images without
     * its sandbox. Without the files bwrap stops with a message glycin does
     * not know, and every image load fails. */
    mkfile(kern, "overflowuid", gen_text, "65534\n");
    mkfile(kern, "overflowgid", gen_text, "65534\n");
    snode *vm = sn_new(psys, "vm", LX_S_IFDIR | 0555);
    mkfile(vm, "overcommit_memory", gen_text, "0\n");

    g_sys = sn_new(NULL, "sys", LX_S_IFDIR | 0555);
    snode *devs = sn_new(g_sys, "devices", LX_S_IFDIR | 0555);
    snode *sy = sn_new(devs, "system", LX_S_IFDIR | 0555);
    snode *cpu = sn_new(sy, "cpu", LX_S_IFDIR | 0555);
    mkfile(cpu, "online", gen_text, "0-5\n");
    mkfile(cpu, "possible", gen_text, "0-5\n");
    mkfile(cpu, "present", gen_text, "0-5\n");
}
