/* SPDX-License-Identifier: MIT
 *
 * Path lookup over the root file system (rootfs.c) and the synthetic ones
 * mounted on /dev, /proc and /sys (synth.c), and open files on vnodes.
 */
#include "kernel.h"
#include "cred.h"
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

vnode *rootfs_init(const char *image_path, char *err, size_t errlen);
vnode *rootfs_parent(vnode *v);
const char *rootfs_name(vnode *v);
int rootfs_is(vnode *v);
vnode *rootfs_mkdir_p(const char *name, uint32_t mode);
void synth_init(vnode *root);
vnode *synth_dev(void);
vnode *synth_proc(void);
vnode *synth_sys(void);
vnode *synth_fd_vnode(vnode *v);
vnode *synth_parent(vnode *v);
const char *synth_name(vnode *v);

static vnode *g_root;

/* Mounted file systems: a root's parent is its mount point's. */
static struct mount {
    vnode *mp, *root;
} g_mounts[16];
static int g_nmounts;

void vfs_mount(vnode *mp, vnode *root)
{
    if (!mp || !root || g_nmounts == 16)
        return;
    mp->mounted = root;
    g_mounts[g_nmounts++] = (struct mount){mp, root};
}

vnode *vn_get(vnode *n)
{
    if (n)
        n->refs++;
    return n;
}

void vn_put(vnode *n)
{
    if (n && --n->refs == 0 && n->ops->release)
        n->ops->release(n);
}

void vn_stat(vnode *n, lx_stat *st)
{
    memset(st, 0, sizeof(*st));
    n->ops->getattr(n, st);
}

vnode *vfs_root(void) { return g_root; }

int vfs_init(const char *image_path)
{
    char err[256];
    g_root = rootfs_init(image_path, err, sizeof(err));
    if (!g_root) {
        klog("vfs: %s", err);
        return -1;
    }
    /* What was saved of earlier sessions goes over the image first. */
    if (persist_boot())
        klog("vfs: saved changes could not be applied; starting from the image");
    synth_init(g_root);
    vfs_mount(rootfs_mkdir_p("dev", 0755), synth_dev());
    vfs_mount(rootfs_mkdir_p("proc", 0555), synth_proc());
    vfs_mount(rootfs_mkdir_p("sys", 0555), synth_sys());
    rootfs_mkdir_p("tmp", 01777);
    vnode *run = rootfs_mkdir_p("run", 0755), *shm = NULL;
    /* /dev/shm's directory (synth.c's link), in /run: never saved. */
    if (run && run->ops->lookup(run, "shm", &shm) != 0 && run->ops->create)
        run->ops->create(run, "shm", LX_S_IFDIR | 01777, NULL, &shm);
    vn_put(shm);
    /* The SD card (or a host directory) at /mnt/sd. */
    vnode *h = hostfs_root();
    if (h) {
        vnode *mnt = rootfs_mkdir_p("mnt", 0755), *sd = NULL;
        if (mnt && mnt->ops->lookup(mnt, "sd", &sd) != 0 && mnt->ops->create)
            mnt->ops->create(mnt, "sd", LX_S_IFDIR | 0755, NULL, &sd);
        if (sd) {
            vfs_mount(sd, h);
            vn_put(sd);
        }
    }
    return 0;
}

/* The directory above n, following mount points back. */
static vnode *mount_point_of(vnode *root)
{
    for (int i = 0; i < g_nmounts; i++)
        if (g_mounts[i].root == root)
            return g_mounts[i].mp;
    return NULL;
}

static vnode *parent_of(vnode *n)
{
    if (n == g_root)
        return g_root;
    vnode *mp = mount_point_of(n);
    if (mp)
        n = mp;   /* a mounted root: its mount point's parent */
    vnode *p = n->ops->parent ? n->ops->parent(n) : rootfs_is(n) ? rootfs_parent(n) : synth_parent(n);
    if (!p || p == n)
        return g_root;
    return p;
}

static const char *name_of(vnode *n)
{
    vnode *mp = mount_point_of(n);
    if (mp)
        n = mp;
    const char *s = n->ops->name ? n->ops->name(n) : rootfs_is(n) ? rootfs_name(n) : synth_name(n);
    return s ? s : "?";
}

int vfs_path_of(vnode *n, char *buf, size_t len)
{
    char tmp[K_PATH_MAX];
    size_t pos = sizeof(tmp) - 1;
    tmp[pos] = 0;
    int guard = 0;
    while (n != g_root && guard++ < 256) {
        const char *nm = name_of(n);
        size_t l = strlen(nm);
        if (l + 1 > pos)
            return -LX_ENAMETOOLONG;
        pos -= l;
        memcpy(tmp + pos, nm, l);
        tmp[--pos] = '/';
        n = parent_of(n);
    }
    if (tmp[pos] == 0)
        tmp[--pos] = '/';
    size_t l = sizeof(tmp) - 1 - pos;
    if (l + 1 > len)
        return -LX_ERANGE;
    memcpy(buf, tmp + pos, l + 1);
    return (int)l;
}

static int start_dir(task *t, int dirfd, const char *path, vnode **out)
{
    if (path[0] == '/') {
        *out = vn_get(g_root);
        return 0;
    }
    if (dirfd == LX_AT_FDCWD) {
        *out = vn_get(t && t->cwd ? t->cwd : g_root);
        return 0;
    }
    kfile *f = fd_get(t, dirfd);
    if (!f)
        return -LX_EBADF;
    if (!f->vn || !LX_S_ISDIR(f->vn->mode)) {
        kfile_put(f);
        return -LX_ENOTDIR;
    }
    *out = vn_get(f->vn);
    kfile_put(f);
    return 0;
}

int vfs_is_synth(vnode *n) { return synth_name(n) != NULL; }

/* c: whose search permission every directory on the way needs (NULL: the
 * kernel's, no checks). */
static int walk(task *t, const kcred *c, vnode *start, const char *path, int follow, int depth, vnode **out)
{
    if (depth > 40)
        return -LX_ELOOP;
    vnode *cur = vn_get(path[0] == '/' ? g_root : start);
    const char *p = path;
    char comp[256];
    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *e = p;
        while (*e && *e != '/')
            e++;
        size_t l = (size_t)(e - p);
        if (l >= sizeof(comp)) {
            vn_put(cur);
            return -LX_ENAMETOOLONG;
        }
        memcpy(comp, p, l);
        comp[l] = 0;
        p = e;
        int last = 1;
        for (const char *q = p; *q; q++)
            if (*q != '/') {
                last = 0;
                break;
            }
        if (!LX_S_ISDIR(cur->mode)) {
            vn_put(cur);
            return -LX_ENOTDIR;
        }
        int deny = k_may_search(c, cur);
        if (deny) {
            vn_put(cur);
            return deny;
        }
        if (!strcmp(comp, "."))
            continue;
        if (!strcmp(comp, "..")) {
            vnode *up = vn_get(parent_of(cur));
            vn_put(cur);
            cur = up;
            continue;
        }
        vnode *child = NULL;
        int rc = cur->ops->lookup ? cur->ops->lookup(cur, comp, &child) : -LX_ENOTDIR;
        if (rc) {
            vn_put(cur);
            return rc;
        }
        if (child->mounted) {
            vnode *m = vn_get(child->mounted);
            vn_put(child);
            child = m;
        }
        /* /proc/<pid>/fd/N of a file is a magic link, as on Linux: the file
         * itself (a memfd's or a deleted file's link text names nothing). */
        vnode *file = LX_S_ISLNK(child->mode) && (!last || follow || *p == '/') ? synth_fd_vnode(child) : NULL;
        if (file) {
            vn_put(child);
            vn_put(cur);
            cur = file;
            continue;
        }
        if (LX_S_ISLNK(child->mode) && (!last || follow || *p == '/')) {
            /* A magic link (/proc/<pid>/fd/N of a socket) names no path:
             * its file system hands over what it stands for instead. */
            vnode *magic = NULL;
            if (child->ops->follow && child->ops->follow(child, &magic) == 0) {
                vn_put(child);
                vn_put(cur);
                cur = magic;
                continue;
            }
            char target[K_PATH_MAX];
            int n = child->ops->readlink(child, target, sizeof(target) - 1);
            vn_put(child);
            if (n < 0) {
                vn_put(cur);
                return n;
            }
            target[n] = 0;
            vnode *res = NULL;
            rc = walk(t, c, cur, target, 1, depth + 1, &res);
            vn_put(cur);
            if (rc)
                return rc;
            cur = res;
            continue;
        }
        vn_put(cur);
        cur = child;
    }
    /* A trailing slash names a directory. */
    size_t pl = strlen(path);
    if (pl && path[pl - 1] == '/' && !LX_S_ISDIR(cur->mode)) {
        vn_put(cur);
        return -LX_ENOTDIR;
    }
    *out = cur;
    return 0;
}

int vfs_lookup_cred(task *t, const kcred *c, int dirfd, const char *path, int follow, vnode **out)
{
    if (!path[0])
        return -LX_ENOENT;
    vnode *start;
    int rc = start_dir(t, dirfd, path, &start);
    if (rc)
        return rc;
    rc = walk(t, c, start, path, follow, 0, out);
    vn_put(start);
    return rc;
}

int vfs_lookup(task *t, int dirfd, const char *path, int follow, vnode **out)
{
    return vfs_lookup_cred(t, t ? &t->cred : NULL, dirfd, path, follow, out);
}

int vfs_lookup_parent(task *t, int dirfd, const char *path, vnode **dir, char *name)
{
    char buf[K_PATH_MAX];
    size_t l = strlen(path);
    if (!l)
        return -LX_ENOENT;
    if (l >= sizeof(buf))
        return -LX_ENAMETOOLONG;
    memcpy(buf, path, l + 1);
    while (l > 1 && buf[l - 1] == '/')
        buf[--l] = 0;
    char *slash = strrchr(buf, '/');
    const char *base;
    if (!slash) {
        base = buf;
        buf[0] = buf[0]; /* the directory is dirfd itself */
        if (strlen(base) >= 256)
            return -LX_ENAMETOOLONG;
        strcpy(name, base);
        vnode *start;
        int rc = start_dir(t, dirfd, "x", &start);
        if (rc)
            return rc;
        *dir = start;
        return 0;
    }
    base = slash + 1;
    if (strlen(base) >= 256)
        return -LX_ENAMETOOLONG;
    strcpy(name, *base ? base : ".");
    if (slash == buf)
        slash[1] = 0;
    else
        *slash = 0;
    vnode *d;
    int rc = vfs_lookup(t, dirfd, buf, 1, &d);
    if (rc)
        return rc;
    if (!LX_S_ISDIR(d->mode)) {
        vn_put(d);
        return -LX_ENOTDIR;
    }
    *dir = d;
    return 0;
}

int vfs_readfile(vnode *n, uint8_t **data, size_t *size)
{
    lx_stat st;
    vn_stat(n, &st);
    if (!LX_S_ISREG(n->mode) || !n->ops->pread)
        return -LX_EACCES;
    uint8_t *d = malloc(st.st_size ? (size_t)st.st_size : 1);
    if (!d)
        return -LX_ENOMEM;
    long r = n->ops->pread(n, d, (size_t)st.st_size, 0);
    if (r != st.st_size) {
        free(d);
        return r < 0 ? (int)r : -LX_EIO;
    }
    *data = d;
    *size = (size_t)st.st_size;
    return 0;
}

/* ---- open files ------------------------------------------------------- */

kfile *kfile_new(const fops *ops, int flags)
{
    kfile *f = calloc(1, sizeof(*f));
    f->refs = 1;
    f->ops = ops;
    f->flags = flags;
    return f;
}

kfile *kfile_get(kfile *f)
{
    if (f)
        f->refs++;
    return f;
}

void kfile_put(kfile *f)
{
    if (!f || --f->refs > 0)
        return;
    if (f->ops && f->ops->close)
        f->ops->close(f);
    vn_put(f->vn);
    free(f);
}

static long vf_pread(kfile *f, void *buf, size_t len, uint64_t off)
{
    if (!f->vn->ops->pread)
        return LX_S_ISDIR(f->vn->mode) ? -LX_EISDIR : -LX_EINVAL;
    return f->vn->ops->pread(f->vn, buf, len, off);
}

static long vf_read(kfile *f, void *buf, size_t len)
{
    long r = vf_pread(f, buf, len, f->pos);
    if (r > 0)
        f->pos += r;
    return r;
}

static long vf_pwrite(kfile *f, const void *buf, size_t len, uint64_t off)
{
    if (!f->vn->ops->pwrite)
        return -LX_EINVAL;
    return f->vn->ops->pwrite(f->vn, buf, len, off);
}

static long vf_write(kfile *f, const void *buf, size_t len)
{
    if (f->flags & LX_O_APPEND) {
        lx_stat st;
        vn_stat(f->vn, &st);
        f->pos = (uint64_t)st.st_size;
    }
    long r = vf_pwrite(f, buf, len, f->pos);
    if (r > 0)
        f->pos += r;
    return r;
}

static int vf_poll(kfile *f) { (void)f; return LX_POLLIN | LX_POLLOUT; }

const fops vnode_fops = {
    .read = vf_read,
    .write = vf_write,
    .pread = vf_pread,
    .pwrite = vf_pwrite,
    .poll = vf_poll,
};
