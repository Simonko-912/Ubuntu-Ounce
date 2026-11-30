/* SPDX-License-Identifier: MIT
 *
 * /mnt/sd: a host directory as a Linux file system (k_hostfs_dir; on the
 * console the SD card, "sdmc:/", through newlib; on the PC -d DIR).
 *
 * FAT32 and exFAT have no owners, modes or links, so every file shows as
 * root's with mode 0777, as a vfat mount with umask=000 (programs and
 * scripts run, and every user may write: the card is the console owner's),
 * chmod, chown and utimes succeed and change nothing, symlink and link fail
 * with EPERM and readlink with EINVAL. Inode numbers come from the path.
 *
 * A node is a name under its directory's node (which it holds); nodes in
 * use are kept, so that the same path is the same vnode and getcwd and
 * /proc/self/fd find their way up (parent, name).
 *
 * The open files of a node share one host file (the console's file system
 * lets a file be open for writing only once): opened for reading, or for
 * both once something writes. Every access seeks first, under the node's
 * lock; reads and writes of open files run without k_lock, since the SD
 * card takes milliseconds.
 *
 * A file mapped MAP_SHARED gets a page cache (shm.h): the pages its
 * mappings show, read from the card when a mapping needs them (hc_load),
 * not the whole file. The card keeps every other page: reads and writes go
 * to the card as before, then a read gets the cached pages over what the
 * card gave, and a write's bytes go into the cached pages too. Stores made
 * through mappings reach the card by write-back: at msync, fsync, when the
 * last mapping that may write goes or the last file is closed, every 30 s
 * while a mapping may write, at sync() and at the quit. Each write-back
 * looks at the cached pages writable mappings showed and those a write()
 * marked, copies the ones whose hash differs from the card's (under
 * k_lock), and writes the copy without it, the node's lock taken first, so
 * that a write() that changes the cache after the copy also reaches the
 * card after it; a write() marks its pages to be written back from the
 * cache, in case a write-back put older copies on the card after it. A
 * write-back stops part-way as a read or write does (wb_stops), the rest
 * left for later. A file removed or renamed over is never opened by its
 * path again: its stores, like an unlinked file's on Linux, go nowhere
 * unless the file is still open for writing. The cache goes once nothing
 * maps the file and no file is open. Changes made to the card from outside
 * meanwhile are not seen (the PC refuses to write back into another file
 * at the path).
 *
 * The host's errno numbers are newlib's on the console (those above 34 are
 * not Linux's): lx_err maps them by name.
 */
#include "kernel.h"
#include "hooks.h"
#include "shm.h"
#include "backend.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define HOSTFS_DEV 0xb301   /* 179:1, as mmcblk0p1 */

typedef struct hnode hnode;

typedef struct {
    char *name;
    uint8_t type;   /* LX_DT_* */
} hent;

struct hnode {
    vnode vn;
    hnode *parent;          /* a reference; NULL for the root */
    char *name;             /* NULL for the root */
    hnode *child, *sibling; /* nodes in use below this one */
    int detached;           /* removed or replaced: not its parent's child any more */
    char *unlink_path;      /* removed while open, where the host would not: deleted at the last close */
    hent *ents;             /* readdir's copy of the listing */
    size_t nents;
    /* The host file the node's open files share. */
    ao_lock_t lock;        /* held while it is used (its position is shared) */
    int fd;                 /* -1: none */
    int fd_rw;              /* open for writing too */
    int nopen;              /* open files using it */
    hnode *onext, *oprev;   /* nodes with a host file open */
    /* The page cache (shared mappings): it holds a reference to the node.
     * pg_hash: each cached page's hash as the card has it (~h: to be
     * written); the look span: pages to look at besides those writable
     * mappings showed; pc_dev, pc_ino: the host file it was made of (0: not
     * known). */
    shmobj *pc;
    uint64_t *pg_hash;
    size_t pg_n;
    uint64_t look_lo, look_hi;
    uint64_t pc_dev, pc_ino;
    uint32_t wgen;          /* write()s and truncations so far (hc_load) */
    int loading;            /* hc_load under way: the cache stays */
    int wb_busy;            /* a write-back under way (one at a time): the cache stays */
    int wb_yield;           /* ...which is to stop at its next batch: the final save does the rest */
};

static const vops hostfs_vops;
static const fops hostfs_fops;
static hnode *g_root;
static char g_base[512];    /* k_hostfs_dir without its trailing slash */
static hnode *g_open;

#define H(v) ((hnode *)(v)->priv)

int hostfs_is(vnode *v) { return v && v->ops == &hostfs_vops; }

/* ---- errors ------------------------------------------------------------------ */

static int lx_err(int e)
{
    static const struct {
        int host, lx;
    } map[] = {
        {EPERM, LX_EPERM},       {ENOENT, LX_ENOENT},   {EINTR, LX_EINTR},   {EIO, LX_EIO},
        {ENXIO, LX_ENXIO},       {EBADF, LX_EBADF},     {EAGAIN, LX_EAGAIN}, {ENOMEM, LX_ENOMEM},
        {EACCES, LX_EACCES},     {EFAULT, LX_EFAULT},   {EBUSY, LX_EBUSY},   {EEXIST, LX_EEXIST},
        {EXDEV, LX_EXDEV},       {ENODEV, LX_ENODEV},   {ENOTDIR, LX_ENOTDIR}, {EISDIR, LX_EISDIR},
        {EINVAL, LX_EINVAL},     {ENFILE, LX_ENFILE},   {EMFILE, LX_EMFILE}, {ENOTTY, LX_ENOTTY},
        {ETXTBSY, LX_EBUSY},     {EFBIG, LX_EFBIG},     {ENOSPC, LX_ENOSPC}, {ESPIPE, LX_ESPIPE},
        {EROFS, LX_EROFS},       {EMLINK, LX_EMLINK},   {EPIPE, LX_EPIPE},   {ERANGE, LX_ERANGE},
        {ENAMETOOLONG, LX_ENAMETOOLONG}, {ENOSYS, LX_ENOSYS}, {ENOTEMPTY, LX_ENOTEMPTY},
        {ELOOP, LX_ELOOP},       {EOPNOTSUPP, LX_EOPNOTSUPP}, {ENOTSUP, LX_EOPNOTSUPP},
        {EOVERFLOW, LX_EOVERFLOW}, {EILSEQ, LX_EINVAL}, {EDQUOT, LX_ENOSPC}, {ENODATA, LX_ENODATA},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (map[i].host == e)
            return -map[i].lx;
    return -LX_EIO;
}

/* ---- paths and nodes ------------------------------------------------------------- */

/* n's path below the base ("" for the root), plus "/name" when name. */
static int rel_path(hnode *n, const char *name, char *buf, size_t len)
{
    size_t pos = len - 1;
    buf[pos] = 0;
    if (name) {
        size_t l = strlen(name);
        if (l + 1 > pos)
            return -LX_ENAMETOOLONG;
        pos -= l;
        memcpy(buf + pos, name, l);
        buf[--pos] = '/';
    }
    for (int guard = 0; n && n->parent; n = n->parent, guard++) {
        size_t l = strlen(n->name);
        if (l + 1 > pos || guard > 1024)
            return -LX_ENAMETOOLONG;
        pos -= l;
        memcpy(buf + pos, n->name, l);
        buf[--pos] = '/';
    }
    if (buf[pos] == '/')
        pos++;
    memmove(buf, buf + pos, len - pos);
    return 0;
}

/* The host's path of n (and name below it). */
static int hpath(hnode *n, const char *name, char *buf, size_t len)
{
    char rel[K_PATH_MAX];
    int rc = rel_path(n, name, rel, sizeof(rel));
    if (rc)
        return rc;
    int l = snprintf(buf, len, "%s/%s", g_base, rel);
    return l < 0 || (size_t)l >= len ? -LX_ENAMETOOLONG : 0;
}

static uint64_t ino_of(hnode *dir, const char *name)
{
    char rel[K_PATH_MAX];
    if (rel_path(dir, name, rel, sizeof(rel)))
        rel[0] = 0;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const char *s = rel; *s; s++)
        h = (h ^ (uint8_t)*s) * 0x100000001b3ULL;
    return (h >> 3) | (1ULL << 60);
}

static uint32_t mode_of(const struct stat *st)
{
    return S_ISDIR(st->st_mode) ? LX_S_IFDIR | 0777 : LX_S_IFREG | 0777;
}

static hnode *node_alloc(uint32_t mode)
{
    hnode *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    n->vn.mode = mode;
    n->vn.dev = HOSTFS_DEV;
    n->vn.ops = &hostfs_vops;
    n->vn.priv = n;
    n->fd = -1;
    ao_lock_init(&n->lock);
    return n;
}

static hnode *child_named(hnode *dir, const char *name)
{
    for (hnode *c = dir->child; c; c = c->sibling)
        if (!strcmp(c->name, name))
            return c;
    return NULL;
}

/* A node for name in dir, with no reference yet (the caller takes one). */
static hnode *node_get(hnode *dir, const char *name, uint32_t mode)
{
    hnode *c = child_named(dir, name);
    if (c) {
        if (c->fd < 0)
            c->vn.mode = mode;
        return c;
    }
    c = node_alloc(mode);
    if (!c || !(c->name = strdup(name))) {
        free(c);
        return NULL;
    }
    c->vn.ino = ino_of(dir, name);
    c->parent = H(vn_get(&dir->vn));
    c->sibling = dir->child;
    dir->child = c;
    return c;
}

/* n is no longer its parent's child (removed, or another took its name). */
static void detach(hnode *n)
{
    if (n->detached || !n->parent)
        return;
    for (hnode **p = &n->parent->child; *p; p = &(*p)->sibling)
        if (*p == n) {
            *p = n->sibling;
            break;
        }
    n->detached = 1;
}

static void forget_listing(hnode *d)
{
    for (size_t i = 0; i < d->nents; i++)
        free(d->ents[i].name);
    free(d->ents);
    d->ents = NULL;
    d->nents = 0;
}

static void h_release(vnode *v)
{
    hnode *n = H(v);
    if (n == g_root)
        return;
    detach(n);
    forget_listing(n);
    free(n->unlink_path);
    free(n->name);
    hnode *p = n->parent;
    free(n);
    vn_put(&p->vn);
}

/* ---- the host file -------------------------------------------------------------- */

/* A program's reads and writes (hf_io, without k_lock) go in pieces of this
 * much, so that the quit can end them between two (io_stops): the card
 * takes seconds for a big one. */
#define IO_CHUNK (1u << 20)

/* Tests on the PC (AO_HOSTFS_TEST_DELAY=ms): moving data takes ms per MiB,
 * as on a slow card. */
#ifdef AO_HOST
static unsigned g_test_delay_ms;

static void test_pause(size_t bytes)
{
    if (g_test_delay_ms && bytes)
        usleep((useconds_t)(((uint64_t)bytes * g_test_delay_ms * 1000u) >> 20));
}
#else
static void test_pause(size_t bytes) { (void)bytes; }
#endif

/* I/O for program t (NULL: none, or k_lock is held) stops part-way when t
 * is killed or the quit gave up on the programs: its thread is to end, and
 * it holds the node's lock meanwhile. */
static int io_stops(const task *t) { return t && (k_frozen || k_should_die(t)); }

/* Positioned I/O as lseek plus read/write (newlib has no pread), with the
 * node's lock held; for program t (io_stops). A value, or -LX_errno. */
static long io_pread(int fd, void *buf, size_t len, uint64_t off, const task *t)
{
    if (lseek(fd, (off_t)off, SEEK_SET) < 0)
        return lx_err(errno);
    size_t done = 0;
    while (done < len) {
        if (io_stops(t))
            return done ? (long)done : -LX_EINTR;
        size_t c = len - done;
        if (t && c > IO_CHUNK)
            c = IO_CHUNK;
        ssize_t r = read(fd, (uint8_t *)buf + done, c);
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0)
            return done ? (long)done : lx_err(errno);
        if (!r)
            break;
        done += (size_t)r;
        test_pause((size_t)r);
    }
    return (long)done;
}

static long io_pwrite(int fd, const void *buf, size_t len, uint64_t off, const task *t)
{
    if (lseek(fd, (off_t)off, SEEK_SET) < 0)
        return lx_err(errno);
    size_t done = 0;
    while (done < len) {
        if (io_stops(t))
            return done ? (long)done : -LX_EINTR;
        size_t c = len - done;
        if (t && c > IO_CHUNK)
            c = IO_CHUNK;
        ssize_t r = write(fd, (const uint8_t *)buf + done, c);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return done ? (long)done : r ? lx_err(errno) : -LX_ENOSPC;
        done += (size_t)r;
        test_pause((size_t)r);
    }
    return (long)done;
}

/* Makes n's host file fit for writing too, when write; its lock held. */
static int host_open(hnode *n, int write)
{
    if (n->fd >= 0 && (n->fd_rw || !write))
        return 0;
    char p[K_PATH_MAX];
    int rc = hpath(n, NULL, p, sizeof(p));
    if (rc)
        return rc;
    /* The one for reading goes first: the card may not let a file be open
     * for writing while it is open at all. */
    if (n->fd >= 0)
        close(n->fd);
    n->fd = open(p, write ? O_RDWR : O_RDONLY);
    if (n->fd < 0) {
        rc = lx_err(errno);
        if (n->nopen)
            n->fd = open(p, O_RDONLY);   /* the readers keep theirs */
        n->fd_rw = 0;
        return rc;
    }
    n->fd_rw = write;
    return 0;
}

/* I/O on n's host file when it has one, else on a file opened for it. */
static long node_io(hnode *n, void *buf, size_t len, uint64_t off, int write)
{
    ao_lock(&n->lock);
    long r;
    if (n->fd >= 0 && !(r = host_open(n, write)))
        r = write ? io_pwrite(n->fd, buf, len, off, NULL) : io_pread(n->fd, buf, len, off, NULL);
    else if (n->fd >= 0)
        ;   /* (r: why it could not be opened for writing) */
    else {
        char p[K_PATH_MAX];
        int fd = (r = hpath(n, NULL, p, sizeof(p))) ? -1 : open(p, write ? O_WRONLY : O_RDONLY);
        if (fd < 0 && !r)
            r = lx_err(errno);
        if (fd >= 0) {
            r = write ? io_pwrite(fd, buf, len, off, NULL) : io_pread(fd, buf, len, off, NULL);
            if (close(fd) && r >= 0 && write)
                r = lx_err(errno);
        }
    }
    ao_unlock(&n->lock);
    return r;
}

/* ---- the file system ------------------------------------------------------------- */

static int h_lookup(vnode *dir, const char *name, vnode **out)
{
    hnode *d = H(dir);
    char p[K_PATH_MAX];
    int rc = hpath(d, name, p, sizeof(p));
    if (rc)
        return rc;
    struct stat st;
    if (stat(p, &st)) {
        rc = lx_err(errno);
        hnode *gone = child_named(d, name);
        if (gone && rc == -LX_ENOENT)
            detach(gone);   /* deleted behind our back */
        return rc;
    }
    hnode *c = node_get(d, name, mode_of(&st));
    if (!c)
        return -LX_ENOMEM;
    *out = vn_get(&c->vn);
    return 0;
}

static int load_listing(hnode *d)
{
    char p[K_PATH_MAX];
    int rc = hpath(d, NULL, p, sizeof(p));
    if (rc)
        return rc;
    DIR *dp = opendir(p);
    if (!dp)
        return lx_err(errno);
    forget_listing(d);
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(dp))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        if (d->nents == cap) {
            size_t c = cap ? cap * 2 : 32;
            hent *v = realloc(d->ents, c * sizeof(*v));
            if (!v)
                break;
            d->ents = v;
            cap = c;
        }
        hent *x = &d->ents[d->nents];
        if (!(x->name = strdup(e->d_name)))
            break;
        x->type = e->d_type == DT_DIR ? LX_DT_DIR : e->d_type == DT_REG ? LX_DT_REG : LX_DT_UNKNOWN;
        d->nents++;
    }
    closedir(dp);
    return 0;
}

static int h_readdir(vnode *dir, uint64_t *cookie, kdirent *out)
{
    hnode *d = H(dir);
    if (!*cookie || !d->ents) {
        int rc = load_listing(d);
        if (rc)
            return rc;
    }
    if (*cookie >= d->nents)
        return 1;
    hent *e = &d->ents[*cookie];
    snprintf(out->name, sizeof(out->name), "%s", e->name);
    out->type = e->type;
    out->ino = ino_of(d, e->name);
    (*cookie)++;
    return 0;
}

static int h_readlink(vnode *n, char *buf, size_t len)
{
    (void)n;
    (void)buf;
    (void)len;
    return -LX_EINVAL;
}

/* ---- the page cache (see the top) ------------------------------------------------ */

#define PG AO_PAGE
#define PGUP(x) (((uint64_t)(x) + PG - 1) & ~(uint64_t)(PG - 1))
#define PGDOWN(x) ((uint64_t)(x) & ~(uint64_t)(PG - 1))
#define WB_BATCH 256   /* pages copied, then written, at a time */

static int lock_by(ao_lock_t *l, uint64_t end);

static uint64_t zero_page_hash(void)
{
    static uint64_t h;
    static int have;
    if (!have) {
        void *z = calloc(1, PG);
        h = z ? shm_hash_bytes(z, PG) : 0;
        have = z != NULL;
        free(z);
    }
    return h;
}

/* The page hashes cover pages [0, np) at least: 0, or -1 when memory is
 * short (a page without one is written back whenever it is looked at).
 * New pages are zero on the card (the file grew), until a load says. */
static int hc_room(hnode *n, size_t np)
{
    if (np <= n->pg_n)
        return 0;
    uint64_t *v = realloc(n->pg_hash, np * sizeof(*v));
    if (!v)
        return -1;
    for (size_t i = n->pg_n; i < np; i++)
        v[i] = zero_page_hash();
    n->pg_hash = v;
    n->pg_n = np;
    return 0;
}

/* Pages [a, b) to look at at the next write-back (the look span). */
static void hc_look(hnode *n, uint64_t a, uint64_t b)
{
    a = PGDOWN(a);
    b = PGUP(b);
    if (a >= b)
        return;
    if (n->look_lo >= n->look_hi || a < n->look_lo)
        n->look_lo = a;
    if (b > n->look_hi)
        n->look_hi = b;
}

/* The card may not hold what the cache holds in [a, b) (a write() or a
 * truncation reached the card while a write-back may have been on its way
 * with older contents, or a write-back failed): the cached pages there are
 * written back from the cache next time, whatever their hash says. */
static void hc_mark(hnode *n, uint64_t a, uint64_t b)
{
    for (uint64_t p = PGDOWN(a); p < b; p += PG)
        if (shm_page_addr(n->pc, p) && !hc_room(n, (size_t)(p / PG) + 1))
            n->pg_hash[p / PG] = ~shm_page_hash(n->pc, p);
    hc_look(n, a, b);
}

/* The file is len bytes now (it was old): the page hashes follow. Pages
 * that grow it are zero in the cache and on the card; the page where
 * either end lies may differ between the two (it is written back). */
static void hc_resize(hnode *n, uint64_t len, uint64_t old)
{
    size_t np = (size_t)(PGUP(len) / PG);
    if (np < n->pg_n)
        n->pg_n = np;
    uint64_t edge = PGDOWN(len < old ? len : old);
    if (edge < PGUP(len))
        hc_mark(n, edge, edge + PG);
}

/* The cached pages are the file's contents (stores made through mappings
 * reach the card only at write-back): over len bytes read from the card at
 * off, at buf. */
static void hc_overlay(shmobj *o, uint8_t *buf, size_t len, uint64_t off)
{
    for (size_t done = 0; done < len;) {
        uint64_t p = PGDOWN(off + done);
        size_t in = (size_t)(off + done - p), k = PG - in < len - done ? PG - in : len - done;
        uint8_t *h = shm_page_addr(o, p);
        if (h)
            memcpy(buf + done, h + in, k);
        done += k;
    }
}

/* Is n, or a directory above it, no longer where its path says (removed,
 * or another file took its name)? Its path then names another file, or
 * none: it is never opened by path again. */
static int node_gone(hnode *n)
{
    for (int guard = 0; n && guard < 4096; n = n->parent, guard++)
        if (n->detached)
            return 1;
    return 0;
}

/* Who a write-back is for says when it stops part-way, leaving the rest
 * for the next one (as persist.c's saves): a program's msync, fsync or
 * sync() (t) when it is killed or the quit gave up on the programs (its
 * thread is to end); the flusher's when the loader is leaving or gave up
 * (the final save writes the rest); the final save's never. */
static int wb_stops(const task *t, int final)
{
    if (t)
        return k_frozen || k_should_die(t);
    return !final && (k_stopping || k_frozen);
}

/* The node's lock for a write-back: the final save waits a few seconds for
 * it at most, as hostfs_shutdown does (a program stuck in the card may hold
 * it for ever). */
static int wb_lock(hnode *n, int final)
{
    if (!final) {
        ao_lock(&n->lock);
        return 1;
    }
    if (lock_by(&n->lock, k_now_ns() + 3000000000ULL))
        return 1;
    klog("hostfs: a mapped file's stores are not written back at the quit: a program that did not end holds it");
    return 0;
}

/* The host file to write n's pages to, with n's lock held: its own one when
 * open for writing, else one opened by its path. -LX_ENOENT when n is no
 * longer there (its stores have nowhere to go, as an unlinked file's on
 * Linux once its last mapping goes), when the path names no file, and (on
 * the PC) when it names another file than the one the cache was made of.
 * *own: opened here. */
static long wb_open(hnode *n, int *fd, int *own)
{
    *own = 0;
    *fd = -1;
    if (n->fd >= 0 && n->fd_rw) {
        *fd = n->fd;
    } else if (node_gone(n)) {
        return -LX_ENOENT;
    } else if (n->fd >= 0) {
        long err = host_open(n, 1);
        if (err)
            return err;
        *fd = n->fd;
    } else {
        char p[K_PATH_MAX];
        long err = hpath(n, NULL, p, sizeof(p));
        if (err)
            return err;
        if ((*fd = open(p, O_WRONLY)) < 0)
            return lx_err(errno);
        *own = 1;
    }
    struct stat hs;
    if (n->pc_ino && !fstat(*fd, &hs) && ((uint64_t)hs.st_ino != n->pc_ino || (uint64_t)hs.st_dev != n->pc_dev)) {
        if (*own)
            close(*fd);
        *own = 0;
        *fd = -1;
        return -LX_ENOENT;
    }
    return 0;
}

static kcond_t *wb_cv(void)
{
    static kcond_t cv;
    static int ready;
    if (!ready) {
        kcond_init(&cv);
        ready = 1;
    }
    return &cv;
}

/* The pages of the cache that changed since the card got them go to it, a
 * batch at a time: looked for (by their hashes) and copied with k_lock
 * held, written without it, with the node's lock taken first (a write()
 * that changed the cache after the copy reaches the card after it). Only
 * the pages the cache holds, where writable mappings were or marks are
 * (the look span), are looked at. A failed write leaves its pages to be
 * written next time; so does a write-back that stops (wb_stops). One
 * write-back of a node runs at a time: another one waits for it, then
 * looks again, so that msync and fsync (SHM_FLUSH_SYNC) and sync() and the
 * final save (SHM_FLUSH_QUIT) return only once every page is written (the
 * final save waits a few seconds at most). 1 when nothing is left to
 * write. */
static int hc_writeback(hnode *n, int why)
{
    shmobj *o = n->pc;
    if (!o)
        return 1;
    task *t = k_task();
    int final = !t && why == SHM_FLUSH_QUIT;
    if (n->wb_busy) {
        /* (The final save has the one under way, the flusher's, stop at its
         * next batch, and writes the rest itself.) */
        shm_get(o);
        uint64_t give_up = k_now_ns() + 3000000000ULL;
        if (final)
            n->wb_yield = 1;
        while (n->wb_busy && n->pc == o && !wb_stops(t, final) && (!final || k_now_ns() < give_up))
            kcond_wait(wb_cv(), 50000000);
        if (final)
            n->wb_yield = 0;
        int gone = n->pc != o, busy = n->wb_busy;
        shm_put(o);
        if (gone)
            return 1;   /* (the one before let the cache go: nothing was left) */
        if (busy)
            return 0;
    }
    n->wb_busy = 1;
    uint64_t lo, hi;
    shm_take_wspan(o, &lo, &hi);
    hc_look(n, lo, hi);
    uint64_t a = n->look_lo, b = n->look_hi, c = a;
    n->look_lo = n->look_hi = 0;   /* (marks made meanwhile start a new span) */
    shm_get(o);
    uint8_t *stage = a < b ? malloc((size_t)WB_BATCH * PG) : NULL;
    int failed = a < b && !stage;
    static int told_gone, told_fail;
    while (c < b && !failed && n->pc == o && !wb_stops(t, final) && !n->wb_yield) {
        /* The batch: copies of its pages, and their hashes as the card is
         * to have them. */
        uint64_t size = shm_size(o), start = c;
        if (b > PGUP(size))
            b = PGUP(size);
        size_t k = 0, idx[WB_BATCH];
        uint64_t len[WB_BATCH];
        for (; c < b && k < WB_BATCH; c += PG) {
            size_t i = (size_t)(c / PG);
            uint8_t *h = shm_page_addr(o, c);
            if (!h || (i < n->pg_n && n->pg_hash[i] == shm_page_hash(o, c)))
                continue;
            len[k] = size - c < PG ? size - c : PG;
            memcpy(stage + k * PG, h, (size_t)len[k]);
            if (len[k] < PG)
                memset(stage + k * PG + len[k], 0, PG - len[k]);
            if (!hc_room(n, i + 1))
                n->pg_hash[i] = shm_hash_bytes(stage + k * PG, PG);
            idx[k++] = i;
        }
        if (!k)
            continue;
        if (!wb_lock(n, final)) {
            for (size_t i = 0; i < k; i++)
                if (idx[i] < n->pg_n)
                    n->pg_hash[idx[i]] = ~n->pg_hash[idx[i]];   /* (not written: next time) */
            failed = 1;
            c = start;
            break;
        }
        int fd, own;
        long err = wb_open(n, &fd, &own);
        if (err == -LX_ENOENT) {
            /* (The pages count as written: there is nowhere for them.) */
            ao_unlock(&n->lock);
            if (!told_gone++)
                klog("hostfs: a mapped file was removed or replaced: stores through its mappings are not written "
                     "to the file that has its name now");
            continue;
        }
        ao_unlock(&k_lock);
        for (size_t i = 0; i < k && !err;) {
            /* Pages next to each other in one write. */
            size_t j = i + 1;
            while (j < k && idx[j] == idx[j - 1] + 1 && len[j - 1] == PG)
                j++;
            uint64_t bytes = (uint64_t)(j - i - 1) * PG + len[j - 1];
            long r = io_pwrite(fd, stage + i * PG, (size_t)bytes, (uint64_t)idx[i] * PG, t);
            if (r != (long)bytes)
                err = r < 0 ? r : -LX_EIO;
            i = j;
        }
        if (own && close(fd) && !err)
            err = lx_err(errno);
        ao_unlock(&n->lock);
        ao_lock(&k_lock);
        if (err) {
            if (err != -LX_EINTR && !told_fail++)
                klog("hostfs: writing a mapped file back failed (%ld): its pages are written again next time", err);
            if (n->pc == o)
                for (size_t i = 0; i < k; i++)
                    if (idx[i] < n->pg_n)
                        n->pg_hash[idx[i]] = ~n->pg_hash[idx[i]];
            failed = 1;
            c = start;
        }
    }
    if (n->pc == o && c < b)
        hc_look(n, c, b);   /* the rest, next time */
    n->wb_busy = 0;
    kcond_broadcast(wb_cv());
    free(stage);
    shm_put(o);
    return c >= b;
}

/* The cache goes (nothing maps the file, nothing has it open). */
static void hc_detach(hnode *n)
{
    shmobj *o = n->pc;
    n->pc = NULL;
    free(n->pg_hash);
    n->pg_hash = NULL;
    n->pg_n = 0;
    n->look_lo = n->look_hi = 0;
    shm_set_owner(o, NULL, NULL);
    shm_put(o);
    vn_put(&n->vn);   /* the cache's reference: the node may go now */
}

static void hc_flush(void *owner, shmobj *o, int why)
{
    hnode *n = owner;
    vn_get(&n->vn);   /* (k_lock goes while the card works: another flush may detach meanwhile) */
    /* (A write-back that stopped keeps the cache: the final save writes the
     * rest.) */
    if (hc_writeback(n, why) && n->pc == o && !shm_nmaps(o) && !n->nopen && !n->loading && !n->wb_busy)
        hc_detach(n);
    vn_put(&n->vn);
}

/* No mapping is left: with no file open either, the flusher writes it back
 * and lets the cache go. */
static void hc_unmapped(void *owner, shmobj *o)
{
    hnode *n = owner;
    if (!n->nopen)
        shm_flush_later(o);
}

static int hc_path(void *owner, char *buf, size_t len) { return vfs_path_of(&((hnode *)owner)->vn, buf, len); }

#define LOAD_PIECE (1u << 20)   /* a mapping's pages are read in this much at a time */

/* len bytes of n's host file at off into buf, without k_lock (n's lock
 * held), for program t (io_stops): from its host file, or from one opened
 * by its path. */
static long load_read(hnode *n, void *buf, size_t len, uint64_t off, const task *t)
{
    if (n->fd >= 0)
        return io_pread(n->fd, buf, len, off, t);
    char p[K_PATH_MAX];
    long r = hpath(n, NULL, p, sizeof(p));
    int fd = r ? -1 : open(p, O_RDONLY);
    if (fd < 0)
        return r ? r : lx_err(errno);
    r = io_pread(fd, buf, len, off, t);
    close(fd);
    return r;
}

/* A mapping's pages: those of [off, off + len) inside the file that the
 * cache does not hold yet are read from the card a piece at a time, into a
 * buffer of the load's own and without k_lock, as a read() is (the others
 * go on meanwhile, and the load stops when its program is to end); with
 * k_lock again they become the cache's, unless a write() or a truncation
 * came meanwhile (wgen): the piece is read again, the last time with
 * k_lock held. Past the end there is nothing to read (the mapping's own
 * zero pages). The cache stays meanwhile (loading: hc_flush leaves it). */
static int hc_load(void *owner, shmobj *o, uint64_t off, size_t len, int maywrite)
{
    hnode *n = owner;
    (void)maywrite;
    task *t = k_task();
    uint8_t *buf = NULL;
    int rc = 0, tries = 0;
    uint64_t p = PGDOWN(off), stop = off + len;
    n->loading++;
    while (!rc) {
        uint64_t size = shm_size(o), end = stop < PGUP(size) ? stop : PGUP(size);
        while (p < end && shm_page_addr(o, p))
            p += PG;
        if (p >= end)
            break;
        uint64_t q = p + PG;
        while (q < end && q - p < LOAD_PIECE && !shm_page_addr(o, q))
            q += PG;
        if (n->fd < 0 && node_gone(n)) {
            rc = -LX_ENOMEM;   /* (removed and closed: its path names another file now) */
            break;
        }
        if (!buf && !(buf = malloc(LOAD_PIECE))) {
            rc = -LX_ENOMEM;
            break;
        }
        uint64_t want = (q < size ? q : size) - p;
        uint32_t gen = n->wgen;
        long r;
        if (tries < 4) {
            ao_unlock(&k_lock);
            ao_lock(&n->lock);
            r = load_read(n, buf, (size_t)want, p, t);
            ao_unlock(&n->lock);
            ao_lock(&k_lock);
            if (r >= 0 && n->wgen != gen) {
                tries++;
                continue;   /* a write() or a truncation came meanwhile: the piece again */
            }
        } else {
            r = node_io(n, buf, (size_t)want, p, 0);   /* (no write can come between) */
        }
        tries = 0;
        if (r < 0) {
            rc = (int)r;
            break;
        }
        /* The pages of [p, q) that are holes still, inside the file: the
         * piece's bytes (zeros past what the card had). */
        size = shm_size(o);
        uint64_t qe = q < PGUP(size) ? q : PGUP(size);
        for (uint64_t x = p; x < qe && !rc;) {
            if (shm_page_addr(o, x)) {
                x += PG;
                continue;
            }
            uint64_t y = x + PG;
            while (y < qe && !shm_page_addr(o, y))
                y += PG;
            if (shm_fill(o, x, y - x)) {
                rc = -LX_ENOMEM;
                break;
            }
            uint64_t have = (uint64_t)r > x - p ? (uint64_t)r - (x - p) : 0;
            memcpy(shm_page_addr(o, x), buf + (x - p), (size_t)(y - x < have ? y - x : have));
            hc_room(n, (size_t)(y / PG));
            for (uint64_t z = x; z < y && z / PG < n->pg_n; z += PG)
                n->pg_hash[z / PG] = shm_page_hash(o, z);
            x = y;
        }
        p = q;
        if (!rc && t && (k_frozen || k_should_die(t)))
            rc = -LX_EINTR;   /* (its program is to end: the mmap with it) */
    }
    n->loading--;
    free(buf);
    /* (A mapping that does not come after all leaves the cache unused: the
     * flusher lets it go.) */
    if (!n->loading && !shm_nmaps(o) && !n->nopen)
        shm_flush_later(o);
    return rc;
}

static const shm_owner_ops hc_ops = {.flush = hc_flush, .unmapped = hc_unmapped, .path = hc_path, .load = hc_load};

static void h_getattr(vnode *v, lx_stat *st);

shmobj *hostfs_pagecache(vnode *v, int make)
{
    if (!hostfs_is(v) || !LX_S_ISREG(v->mode))
        return NULL;
    hnode *n = H(v);
    if (n->pc || !make)
        return n->pc;
    /* Empty: a mapping's load reads its pages in (hc_load). */
    lx_stat st;
    memset(&st, 0, sizeof(st));
    h_getattr(v, &st);
    shmobj *o = shm_new(SHM_FILE, "");
    if (!o || shm_truncate(o, (uint64_t)st.st_size)) {
        if (o)
            shm_put(o);
        return NULL;
    }
    /* The host file it is: on the PC, write-back refuses any other file at
     * the path (the console's FAT has no inode numbers to tell). */
    n->pc_ino = n->pc_dev = 0;
#ifdef AO_HOST
    struct stat hs;
    char p[K_PATH_MAX];
    ao_lock(&n->lock);
    int ok = n->fd >= 0 ? !fstat(n->fd, &hs) : !hpath(n, NULL, p, sizeof(p)) && !stat(p, &hs);
    ao_unlock(&n->lock);
    if (ok && hs.st_ino) {
        n->pc_ino = (uint64_t)hs.st_ino;
        n->pc_dev = (uint64_t)hs.st_dev;
    }
#endif
    shm_set_ident(o, v->dev, v->ino);
    n->pc = o;
    n->pg_hash = NULL;
    n->pg_n = 0;
    n->look_lo = n->look_hi = 0;
    vn_get(&n->vn);   /* the cache's: the node stays while it does */
    shm_set_owner(o, &hc_ops, n);
    return o;
}

/* Whole-vnode I/O (exec, mmap of a file); k_lock held. */
static long h_pread(vnode *v, void *buf, size_t len, uint64_t off)
{
    if (LX_S_ISDIR(v->mode))
        return -LX_EISDIR;
    long r = node_io(H(v), buf, len, off, 0);
    if (r > 0 && H(v)->pc)
        hc_overlay(H(v)->pc, buf, (size_t)r, off);
    return r;
}

static long h_pwrite(vnode *v, const void *buf, size_t len, uint64_t off)
{
    if (LX_S_ISDIR(v->mode))
        return -LX_EISDIR;
    hnode *n = H(v);
    long r = node_io(n, (void *)buf, len, off, 1);
    n->wgen++;
    if (r > 0 && n->pc) {
        shm_update(n->pc, buf, (size_t)r, off);
        hc_mark(n, off, off + (uint64_t)r);
    }
    return r;
}

static int h_truncate(vnode *v, uint64_t len)
{
    hnode *n = H(v);
    if (LX_S_ISDIR(v->mode))
        return -LX_EISDIR;
    int rc = 0;
    if (n->pc) {
        uint64_t old = shm_size(n->pc);
        if ((rc = shm_truncate(n->pc, len)))
            return rc;
        hc_resize(n, len, old);
    }
    ao_lock(&n->lock);
    if (n->fd >= 0) {
        if (!(rc = host_open(n, 1)) && ftruncate(n->fd, (off_t)len))
            rc = lx_err(errno);
    } else {
        char p[K_PATH_MAX];
        int fd = (rc = hpath(n, NULL, p, sizeof(p))) ? -1 : open(p, O_WRONLY);
        if (fd < 0 && !rc)
            rc = lx_err(errno);
        if (fd >= 0) {
            if (ftruncate(fd, (off_t)len))
                rc = lx_err(errno);
            if (close(fd) && !rc)
                rc = lx_err(errno);
        }
    }
    ao_unlock(&n->lock);
    n->wgen++;   /* (a load reading the card meanwhile reads again) */
    return rc;
}

static int h_create(vnode *dir, const char *name, uint32_t mode, const char *symlink, vnode **out)
{
    hnode *d = H(dir);
    if (symlink)
        return -LX_EPERM;   /* FAT has none */
    uint32_t type = mode & LX_S_IFMT;
    if (type != LX_S_IFDIR && type != LX_S_IFREG)
        return -LX_EPERM;   /* fifos, sockets, devices */
    char p[K_PATH_MAX];
    int rc = hpath(d, name, p, sizeof(p));
    if (rc)
        return rc;
    if (type == LX_S_IFDIR) {
        if (mkdir(p, 0777))
            return lx_err(errno);
    } else {
        int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (fd < 0)
            return lx_err(errno);
        close(fd);
    }
    forget_listing(d);
    if (out) {
        hnode *c = node_get(d, name, type | 0777);
        if (!c)
            return -LX_ENOMEM;
        *out = vn_get(&c->vn);
    }
    return 0;
}

static int h_unlink(vnode *dir, const char *name, int dir_wanted)
{
    hnode *d = H(dir);
    char p[K_PATH_MAX];
    int rc = hpath(d, name, p, sizeof(p));
    if (rc)
        return rc;
    struct stat st;
    if (stat(p, &st))
        return lx_err(errno);
    int is_dir = S_ISDIR(st.st_mode);
    if (dir_wanted && !is_dir)
        return -LX_ENOTDIR;
    if (!dir_wanted && is_dir)
        return -LX_EISDIR;
    hnode *c = child_named(d, name);
    if (is_dir ? rmdir(p) : unlink(p)) {
        rc = lx_err(errno);
        /* The console will not delete an open file; Linux would: it goes
         * at the last close. */
        if (is_dir || !c || !c->nopen || c->unlink_path || !(c->unlink_path = strdup(p)))
            return rc;
    }
    if (c)
        detach(c);
    forget_listing(d);
    return 0;
}

static int h_rename(vnode *odir, const char *oname, vnode *ndir, const char *nname)
{
    hnode *od = H(odir), *nd = H(ndir);
    char a[K_PATH_MAX], b[K_PATH_MAX];
    int rc = hpath(od, oname, a, sizeof(a));
    if (!rc)
        rc = hpath(nd, nname, b, sizeof(b));
    if (rc)
        return rc;
    if (!strcmp(a, b))
        return 0;
    struct stat sa, sb;
    if (stat(a, &sa))
        return lx_err(errno);
    int has_b = !stat(b, &sb);
    if (has_b && S_ISDIR(sa.st_mode) != S_ISDIR(sb.st_mode))
        return S_ISDIR(sb.st_mode) ? -LX_EISDIR : -LX_ENOTDIR;
    hnode *moved = child_named(od, oname), *victim = child_named(nd, nname);
    /* An open file's host file stays open across the rename (the PC); the
     * console's file system may refuse to move it, as it says. */
    if (rename(a, b)) {
        int e = errno;
        if (!has_b)
            return lx_err(e);
        if (od == nd && !strcasecmp(oname, nname)) {
            /* Only the case changes, on a card that ignores case: by way of
             * another name. */
            char t[K_PATH_MAX];
            if (hpath(nd, ".ao-rename", t, sizeof(t)) || rename(a, t))
                return lx_err(e);
            if (rename(t, b)) {
                e = errno;
                rename(t, a);
                return lx_err(e);
            }
        } else {
            /* The console's file system does not rename over a file. */
            if (S_ISDIR(sb.st_mode) ? rmdir(b) : unlink(b))
                return lx_err(errno);
            if (rename(a, b))
                return lx_err(errno);
        }
    }
    if (victim && victim != moved)
        detach(victim);
    if (moved) {
        char *nm = strdup(nname);
        detach(moved);
        if (nm) {
            free(moved->name);
            moved->name = nm;
            moved->detached = 0;
            moved->sibling = nd->child;
            nd->child = moved;
            if (od != nd) {
                moved->parent = H(vn_get(&nd->vn));
                vn_put(&od->vn);   /* (the caller holds od too) */
            }
        }   /* (else its path is stale: a lookup makes a new node) */
    }
    forget_listing(od);
    forget_listing(nd);
    return 0;
}

static int h_link(vnode *dir, const char *name, vnode *target)
{
    (void)dir;
    (void)name;
    (void)target;
    return -LX_EPERM;
}

static void h_getattr(vnode *v, lx_stat *st)
{
    hnode *n = H(v);
    struct stat hs;
    int ok = 0, open = 0;
    ao_lock(&n->lock);
    if (n->fd >= 0) {
        /* The open file knows its size best (the card's directory entry
         * may lag behind it). */
        ok = !fstat(n->fd, &hs);
        open = 1;
    }
    ao_unlock(&n->lock);
    if (!open) {
        char p[K_PATH_MAX];
        ok = !hpath(n, NULL, p, sizeof(p)) && !stat(p, &hs);
        if (ok)
            v->mode = mode_of(&hs);
    }
    int dir = LX_S_ISDIR(v->mode);
    st->st_dev = HOSTFS_DEV;
    st->st_ino = v->ino;
    st->st_mode = v->mode;
    st->st_nlink = dir ? 2 : 1;
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_size = dir ? 4096 : ok ? (int64_t)hs.st_size : 0;
    if (n->pc)
        st->st_size = (int64_t)shm_size(n->pc);   /* (the cache is the file) */
    st->st_blksize = 32768;
    st->st_blocks = (st->st_size + 511) / 512;
    int64_t t = ok ? (int64_t)hs.st_mtime : 0;
    st->st_atime_ = st->st_mtime_ = st->st_ctime_ = t;
}

static int h_setattr(vnode *v, int what, uint32_t mode, uint32_t uid, uint32_t gid, const lx_timespec *t)
{
    (void)v;
    (void)what;
    (void)mode;
    (void)uid;
    (void)gid;
    (void)t;
    return 0;   /* FAT keeps none of it */
}

static int h_open(vnode *v, kfile *f)
{
    hnode *n = H(v);
    if (LX_S_ISDIR(v->mode))
        return 0;   /* directories read through readdir */
    ao_lock(&n->lock);
    int rc = host_open(n, (f->flags & LX_O_ACCMODE) != LX_O_RDONLY);
    if (!rc && n->nopen++ == 0) {
        n->oprev = NULL;
        n->onext = g_open;
        if (g_open)
            g_open->oprev = n;
        g_open = n;
    }
    ao_unlock(&n->lock);
    if (rc)
        return rc;
    f->ops = &hostfs_fops;
    f->priv = n;
    return 0;
}

static vnode *h_parent(vnode *v)
{
    hnode *n = H(v);
    return n->parent ? &n->parent->vn : v;
}

static const char *h_name(vnode *v) { return H(v)->name; }

static const vops hostfs_vops = {
    .lookup = h_lookup,
    .readdir = h_readdir,
    .readlink = h_readlink,
    .pread = h_pread,
    .pwrite = h_pwrite,
    .truncate = h_truncate,
    .create = h_create,
    .unlink = h_unlink,
    .rename = h_rename,
    .link = h_link,
    .getattr = h_getattr,
    .setattr = h_setattr,
    .open = h_open,
    .release = h_release,
    .parent = h_parent,
    .name = h_name,
};

/* ---- open files: without k_lock while the card works ------------------------------ */

static long hf_io(kfile *f, void *buf, size_t len, uint64_t off, int write, int append, uint64_t *end)
{
    hnode *n = f->priv;
    task *t = k_task();
    ao_unlock(&k_lock);
    ao_lock(&n->lock);
    long r = -LX_EIO;
    if (n->fd >= 0) {
        if (append) {
            struct stat st;
            if (!fstat(n->fd, &st))
                off = (uint64_t)st.st_size;
        }
        r = write ? io_pwrite(n->fd, buf, len, off, t) : io_pread(n->fd, buf, len, off, t);
    }
    ao_unlock(&n->lock);
    ao_lock(&k_lock);
    /* A page cache (the file is mapped): the pages it holds are the file's
     * contents. A read gets them over what the card gave (stores through
     * mappings reach the card at write-back); a write's bytes go into them,
     * and they are written back from the cache, since a write-back under way
     * may have put older copies on the card after this write (hc_mark). */
    if (write)
        n->wgen++;   /* (a load reading the card meanwhile reads again) */
    if (r > 0 && n->pc) {
        if (write) {
            shm_update(n->pc, buf, (size_t)r, off);
            hc_mark(n, off, off + (uint64_t)r);
        } else {
            hc_overlay(n->pc, buf, (size_t)r, off);
        }
    }
    if (r > 0 && end)
        *end = off + (uint64_t)r;
    return r;
}

static long hf_pread(kfile *f, void *buf, size_t len, uint64_t off) { return hf_io(f, buf, len, off, 0, 0, NULL); }

static long hf_read(kfile *f, void *buf, size_t len)
{
    uint64_t end = f->pos;
    long r = hf_io(f, buf, len, f->pos, 0, 0, &end);
    if (r > 0)
        f->pos = end;
    return r;
}

static long hf_pwrite(kfile *f, const void *buf, size_t len, uint64_t off)
{
    return hf_io(f, (void *)buf, len, off, 1, 0, NULL);
}

static long hf_write(kfile *f, const void *buf, size_t len)
{
    uint64_t end = f->pos;
    long r = hf_io(f, (void *)buf, len, f->pos, 1, f->flags & LX_O_APPEND, &end);
    if (r > 0)
        f->pos = end;
    return r;
}

static int hf_poll(kfile *f)
{
    (void)f;
    return LX_POLLIN | LX_POLLOUT;
}

static void hf_close(kfile *f)
{
    hnode *n = f->priv;
    if (!n)
        return;
    ao_lock(&n->lock);
    if (--n->nopen == 0) {
        if (n->fd >= 0)
            close(n->fd);
        n->fd = -1;
        n->fd_rw = 0;
        if (n->oprev)
            n->oprev->onext = n->onext;
        else
            g_open = n->onext;
        if (n->onext)
            n->onext->oprev = n->oprev;
        if (n->unlink_path) {
            unlink(n->unlink_path);
            free(n->unlink_path);
            n->unlink_path = NULL;
        }
    }
    int last = !n->nopen;
    ao_unlock(&n->lock);
    f->priv = NULL;
    /* The last close: stores made through mappings go to the card, and the
     * page cache too once nothing maps the file (the flusher; this may be
     * in the middle of an exit). */
    if (last && n->pc)
        shm_flush_later(n->pc);
}

static const fops hostfs_fops = {
    .read = hf_read,
    .write = hf_write,
    .pread = hf_pread,
    .pwrite = hf_pwrite,
    .poll = hf_poll,
    .close = hf_close,
};

/* ---- mounting ---------------------------------------------------------------------- */

/* l, if it can be had by k_now_ns() end. */
static int lock_by(ao_lock_t *l, uint64_t end)
{
    for (;;) {
#ifdef AO_HOST
        if (!pthread_mutex_trylock(l))
            return 1;
#else
        if (mutexTryLock(l))
            return 1;
#endif
        if (k_now_ns() >= end)
            return 0;
#ifdef AO_HOST
        usleep(5000);
#else
        svcSleepThread(5000000);
#endif
    }
}

/* Host files still open when the loader leaves (the console: they would
 * outlive the NRO). A program's read or write may still hold a file's lock:
 * one the quit gave up on stops at its next piece (io_stops), but one stuck
 * in the card never lets go, nor perhaps of k_lock. Each is waited for a
 * few seconds in all, and then gone on without, rather than the loader
 * never leaving (k_lock as nx/main.c's klock: only once the quit gave up
 * on the programs). */
static void hostfs_shutdown(void *arg)
{
    (void)arg;
    /* k_lock as every shutdown callback takes it (the list of open files
     * must not change under the walk); a node's lock only for a bounded
     * time, since a stuck program may hold one in the middle of its I/O. */
    uint64_t end = k_now_ns() + 3000000000ULL;
    int left = 0;
    ao_lock(&k_lock);
    for (hnode *n = g_open; n; n = n->onext) {
        if (!lock_by(&n->lock, end)) {
            left++;
            continue;
        }
        if (n->fd >= 0)
            close(n->fd);
        n->fd = -1;
        ao_unlock(&n->lock);
    }
    ao_unlock(&k_lock);
    if (left)
        klog("hostfs: %d file(s) on /mnt/sd still in use by a program that did not end: left open", left);
}

vnode *hostfs_root(void)
{
    if (!k_hostfs_dir || !k_hostfs_dir[0])
        return NULL;
    snprintf(g_base, sizeof(g_base), "%s", k_hostfs_dir);
    size_t l = strlen(g_base);
    while (l > 0 && g_base[l - 1] == '/')
        g_base[--l] = 0;   /* "sdmc:/" -> "sdmc:", "/" -> "" */
    char p[600];
    snprintf(p, sizeof(p), "%s/", g_base);
    DIR *dp = opendir(p);
    if (!dp) {
        klog("hostfs: %s is not a directory that can be read: /mnt/sd stays empty", k_hostfs_dir);
        return NULL;
    }
    closedir(dp);
    g_root = node_alloc(LX_S_IFDIR | 0777);
    if (!g_root)
        return NULL;
    g_root->vn.refs = 1;   /* the mount's, for good */
    g_root->vn.ino = ino_of(NULL, NULL);
#ifdef AO_HOST
    const char *td = getenv("AO_HOSTFS_TEST_DELAY");
    if (td)
        g_test_delay_ms = (unsigned)atoi(td);
#endif
    k_on_shutdown(hostfs_shutdown, NULL);
    klog("hostfs: %s at /mnt/sd", k_hostfs_dir);
    return &g_root->vn;
}
