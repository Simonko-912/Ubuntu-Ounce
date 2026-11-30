/* SPDX-License-Identifier: MIT
 *
 * Descriptor tables and the file system calls.
 */
#include "kernel.h"
#include "cred.h"
#include "syscalls.h"
#include "shm.h"
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- descriptor tables ------------------------------------------------ */

fdtable *fdt_new(void)
{
    fdtable *f = calloc(1, sizeof(*f));
    if (f)
        f->refs = 1;
    return f;
}

fdtable *fdt_copy(fdtable *src)
{
    fdtable *f = fdt_new();
    if (!f)
        return NULL;
    for (int i = 0; i < K_MAX_FDS; i++) {
        f->fd[i] = kfile_get(src->fd[i]);
        f->cloexec[i] = src->cloexec[i];
    }
    return f;
}

void fdt_put(fdtable *f)
{
    if (!f || --f->refs > 0)
        return;
    for (int i = 0; i < K_MAX_FDS; i++)
        kfile_put(f->fd[i]);
    free(f);
}

void fdt_close_cloexec(fdtable *f)
{
    for (int i = 0; i < K_MAX_FDS; i++)
        if (f->fd[i] && f->cloexec[i]) {
            kfile_put(f->fd[i]);
            f->fd[i] = NULL;
            f->cloexec[i] = 0;
        }
}

/* The descriptors t may have: below its RLIMIT_NOFILE (sys.c), which is at
 * most K_MAX_FDS. */
static int fd_limit(const task *t)
{
    uint64_t l = t->rlim[7].rlim_cur;
    return l < K_MAX_FDS ? (int)l : K_MAX_FDS;
}

int fd_install(task *t, kfile *f, int min, int cloexec)
{
    for (int i = min < 0 ? 0 : min; i < fd_limit(t); i++)
        if (!t->fdt->fd[i]) {
            t->fdt->fd[i] = f;
            t->fdt->cloexec[i] = cloexec ? 1 : 0;
            return i;
        }
    kfile_put(f);
    return -LX_EMFILE;
}

kfile *fd_get(task *t, int fd)
{
    /* No table: the process has ended (another of its threads is still in
     * a call that looks a descriptor up). */
    if (!t || !t->fdt || fd < 0 || fd >= K_MAX_FDS)
        return NULL;
    return kfile_get(t->fdt->fd[fd]);
}

long sys_close(task *t, int fd)
{
    if (fd < 0 || fd >= K_MAX_FDS || !t->fdt->fd[fd])
        return -LX_EBADF;
    kfile *f = t->fdt->fd[fd];
    t->fdt->fd[fd] = NULL;
    t->fdt->cloexec[fd] = 0;
    kfile_put(f);
    return 0;
}

/* ---- helpers ------------------------------------------------------------ */

#define GET_PATH(buf, uaddr)                                     \
    char buf[K_PATH_MAX];                                        \
    do {                                                         \
        int _r = strncpy_from_user(buf, (uaddr), sizeof(buf));   \
        if (_r < 0)                                              \
            return _r;                                           \
    } while (0)

#define GET_FILE(f, fd)            \
    kfile *f = fd_get(T, (int)(fd)); \
    if (!f)                         \
        return -LX_EBADF

static int is_readable(int flags) { return (flags & LX_O_ACCMODE) != LX_O_WRONLY && !(flags & LX_O_PATH); }
static int is_writable(int flags) { return (flags & LX_O_ACCMODE) != LX_O_RDONLY && !(flags & LX_O_PATH); }

/* A write or truncation by anyone but root drops a file's setuid bit, and
 * its setgid bit when group execute is set (then it means setgid), as on
 * Linux. Cheap when the file has neither. */
static void drop_privs(task *T, vnode *n)
{
    uint32_t m = n->mode;
    if (!(m & (LX_S_ISUID | LX_S_ISGID)) || !LX_S_ISREG(m) || cred_fs_capable(&T->cred) || !n->ops->setattr)
        return;
    uint32_t nm = m & 07777 & ~(uint32_t)LX_S_ISUID;
    if ((nm & (LX_S_ISGID | 010)) == (LX_S_ISGID | 010))
        nm &= ~(uint32_t)LX_S_ISGID;
    if (nm != (m & 07777))
        n->ops->setattr(n, SETATTR_MODE, nm, 0, 0, NULL);
}

/* unlink, rmdir and rename: name must exist in dir (looked up with search
 * permission), then k_may_delete. Root skips all of it. */
static int may_delete_name(task *T, vnode *dir, const char *name)
{
    const kcred *c = &T->cred;
    if (cred_fs_capable(c))
        return 0;
    int rc = k_permission(c, dir, K_MAY_EXEC);
    if (rc)
        return rc;
    vnode *victim;
    if (!dir->ops->lookup)
        return -LX_ENOENT;
    rc = dir->ops->lookup(dir, name, &victim);
    if (rc)
        return rc;
    rc = k_may_delete(c, dir, victim);
    vn_put(victim);
    return rc;
}

/* ---- open and close --------------------------------------------------- */

long do_openat(task *T, int dirfd, const char *path, int flags, uint32_t mode)
{
    vnode *n = NULL;
    int follow = !(flags & LX_O_NOFOLLOW);
    int created = 0;
    int rc = vfs_lookup(T, dirfd, path, follow, &n);
    if (rc == -LX_ENOENT && (flags & LX_O_CREAT)) {
        vnode *dir;
        char name[256];
        rc = vfs_lookup_parent(T, dirfd, path, &dir, name);
        if (rc)
            return rc;
        rc = k_create(T, dir, name, LX_S_IFREG | (mode & 07777 & ~T->umask), NULL, &n);
        vn_put(dir);
        if (rc)
            return rc;
        created = 1;   /* its creator may open it whatever its mode */
    } else if (rc) {
        return rc;
    } else if ((flags & LX_O_CREAT) && (flags & LX_O_EXCL)) {
        vn_put(n);
        return -LX_EEXIST;
    }
    if (LX_S_ISLNK(n->mode) && !(flags & LX_O_PATH)) {
        vn_put(n);
        return -LX_ELOOP;
    }
    if ((n->mode & LX_S_IFMT) == LX_S_IFSOCK && !(flags & LX_O_PATH)) {
        vn_put(n);
        return -LX_ENXIO;   /* a socket's file is for connect, not open */
    }
    if ((flags & LX_O_DIRECTORY) && !LX_S_ISDIR(n->mode)) {
        vn_put(n);
        return -LX_ENOTDIR;
    }
    if (LX_S_ISDIR(n->mode) && is_writable(flags)) {
        vn_put(n);
        return -LX_EISDIR;
    }
    if (!created && !(flags & LX_O_PATH)) {
        int acc = flags & LX_O_ACCMODE;
        int mask = acc == LX_O_RDONLY ? K_MAY_READ : acc == LX_O_WRONLY ? K_MAY_WRITE : K_MAY_READ | K_MAY_WRITE;
        if (flags & LX_O_TRUNC)
            mask |= K_MAY_WRITE;
        rc = k_permission(&T->cred, n, mask);
        if (rc) {
            vn_put(n);
            return rc;
        }
    }
    kfile *f = kfile_new(&vnode_fops, flags & ~(LX_O_CREAT | LX_O_EXCL | LX_O_NOCTTY | LX_O_TRUNC | LX_O_CLOEXEC));
    f->vn = n;
    snprintf(f->path, sizeof(f->path), "%s", path);
    if (!(flags & LX_O_PATH) && n->ops->open) {
        rc = n->ops->open(n, f);
        if (rc) {
            kfile_put(f);
            return rc;
        }
    }
    if ((flags & LX_O_TRUNC) && LX_S_ISREG(n->mode) && is_writable(flags) && n->ops->truncate) {
        drop_privs(T, n);
        rc = n->ops->truncate(n, 0);
        if (rc) {
            kfile_put(f);
            return rc;
        }
    }
    return fd_install(T, f, 0, flags & LX_O_CLOEXEC);
}

long sys_openat(task *T, int dirfd, uint64_t upath, int flags, uint32_t mode)
{
    GET_PATH(path, upath);
    return do_openat(T, dirfd, path, flags, mode);
}

/* ---- read and write ------------------------------------------------------ */

static long rw(task *T, int fd, uint64_t ubuf, size_t len, int write, int64_t off)
{
    GET_FILE(f, fd);
    long r;
    if (write ? !is_writable(f->flags) : !is_readable(f->flags)) {
        kfile_put(f);
        return -LX_EBADF;
    }
    if (len > 0x7ffff000)
        len = 0x7ffff000;
    if (mm_check(T->mm, ubuf, len, !write)) {
        kfile_put(f);
        return -LX_EFAULT;
    }
    void *buf = (void *)(uintptr_t)ubuf;
    if (write && f->vn && (f->vn->mode & (LX_S_ISUID | LX_S_ISGID)))
        drop_privs(T, f->vn);
    if (off < 0) {
        fops const *o = f->ops;
        r = write ? (o->write ? o->write(f, buf, len) : -LX_EINVAL) : (o->read ? o->read(f, buf, len) : -LX_EINVAL);
    } else {
        fops const *o = f->ops;
        if (write ? !o->pwrite : !o->pread)
            r = -LX_ESPIPE;
        else
            r = write ? o->pwrite(f, buf, len, (uint64_t)off) : o->pread(f, buf, len, (uint64_t)off);
    }
    if (r == -LX_EPIPE && write)
        k_raise(T, LX_SIGPIPE);   /* dropped when ignored: never left pending */
    kfile_put(f);
    return r;
}

long sys_read(task *T, int fd, uint64_t buf, size_t len) { return rw(T, fd, buf, len, 0, -1); }
long sys_write(task *T, int fd, uint64_t buf, size_t len) { return rw(T, fd, buf, len, 1, -1); }
long sys_pread(task *T, int fd, uint64_t buf, size_t len, int64_t off)
{
    return off < 0 ? -LX_EINVAL : rw(T, fd, buf, len, 0, off);
}
long sys_pwrite(task *T, int fd, uint64_t buf, size_t len, int64_t off)
{
    return off < 0 ? -LX_EINVAL : rw(T, fd, buf, len, 1, off);
}

long sys_rwv(task *T, int fd, uint64_t uiov, int cnt, int write, int64_t off)
{
    if (cnt < 0 || cnt > 1024)
        return -LX_EINVAL;
    if (off < 0) {
        /* A socket: one message (sock.c), so a datagram stays one. */
        kfile *f = fd_get(T, fd);
        int sock = f && (f->flags & K_O_SOCKET);
        kfile_put(f);
        if (sock)
            return sock_rwv(T, fd, uiov, cnt, write);
    }
    lx_iovec iov[1024];
    if (copy_from_user(iov, uiov, sizeof(lx_iovec) * (size_t)cnt))
        return -LX_EFAULT;
    long total = 0;
    for (int i = 0; i < cnt; i++) {
        if (!iov[i].len)
            continue;
        long r = rw(T, fd, iov[i].base, iov[i].len, write, off < 0 ? -1 : off + total);
        if (r < 0)
            return total ? total : r;
        total += r;
        if ((uint64_t)r < iov[i].len)
            break;
    }
    return total;
}

long sys_lseek(task *T, int fd, int64_t off, int whence)
{
    GET_FILE(f, fd);
    long r;
    if (!f->vn || (f->vn->mode & LX_S_IFMT) == LX_S_IFIFO) {
        r = -LX_ESPIPE;
    } else {
        lx_stat st;
        vn_stat(f->vn, &st);
        int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)f->pos : whence == 2 ? st.st_size : -1;
        if (whence == 3 || whence == 4) { /* SEEK_DATA, SEEK_HOLE */
            r = off >= st.st_size ? -LX_ENXIO : whence == 3 ? off : st.st_size;
            if (r >= 0)
                f->pos = (uint64_t)r;
        } else if (base < 0 || base + off < 0) {
            r = -LX_EINVAL;
        } else {
            f->pos = (uint64_t)(base + off);
            if (LX_S_ISDIR(f->vn->mode))
                f->dir_cookie = f->pos;
            r = (long)f->pos;
        }
    }
    kfile_put(f);
    return r;
}

/* ---- stat ---------------------------------------------------------------- */

static int stat_target_cred(task *T, const kcred *c, int dirfd, const char *path, int flags, vnode **out);

static int stat_target(task *T, int dirfd, const char *path, int flags, vnode **out)
{
    return stat_target_cred(T, &T->cred, dirfd, path, flags, out);
}

static int stat_target_cred(task *T, const kcred *c, int dirfd, const char *path, int flags, vnode **out)
{
    if (!path[0] && (flags & LX_AT_EMPTY_PATH)) {
        if (dirfd == LX_AT_FDCWD) {
            *out = vn_get(T->cwd);
            return 0;
        }
        kfile *f = fd_get(T, dirfd);
        if (!f)
            return -LX_EBADF;
        if (!f->vn) {
            kfile_put(f);
            return -LX_EINVAL;   /* the caller handles pipes through fstat */
        }
        *out = vn_get(f->vn);
        kfile_put(f);
        return 0;
    }
    return vfs_lookup_cred(T, c, dirfd, path, !(flags & LX_AT_SYMLINK_NOFOLLOW), out);
}

static void stat_file(kfile *f, lx_stat *st)
{
    memset(st, 0, sizeof(*st));
    if (f->vn) {
        vn_stat(f->vn, st);
        return;
    }
    /* The terminal the platform hands pid 1 (the console, the TCP
     * terminal) has no vnode but names its device: it is that character
     * device, so ttyname() finds it (login and su check their terminal). */
    if (!strncmp(f->path, "/dev/", 5) && !(f->flags & K_O_SOCKET)) {
        vnode *dev;
        if (vfs_lookup(NULL, LX_AT_FDCWD, f->path, 1, &dev) == 0) {
            int chr = (dev->mode & LX_S_IFMT) == LX_S_IFCHR;
            if (chr)
                vn_stat(dev, st);
            vn_put(dev);
            if (chr)
                return;
        }
    }
    /* pipes and sockets */
    st->st_mode = (f->flags & K_O_SOCKET) ? LX_S_IFSOCK | 0777 : LX_S_IFIFO | 0600;
    st->st_ino = (uint64_t)(uintptr_t)f >> 4;
    /* A socket's inode is the one its name says ("socket:[N]"), as on
     * Linux: /proc/net's tables show it, and ss and lsof match the two. */
    if ((f->flags & K_O_SOCKET) && !strncmp(f->path, "socket:[", 8))
        st->st_ino = strtoull(f->path + 8, NULL, 10);
    st->st_dev = 0xc;
    st->st_nlink = 1;
    st->st_blksize = 4096;
}

long sys_fstat(task *T, int fd, uint64_t ust)
{
    GET_FILE(f, fd);
    lx_stat st;
    stat_file(f, &st);
    kfile_put(f);
    return copy_to_user(ust, &st, sizeof(st)) ? -LX_EFAULT : 0;
}

long sys_newfstatat(task *T, int dirfd, uint64_t upath, uint64_t ust, int flags)
{
    GET_PATH(path, upath);
    if (!path[0] && (flags & LX_AT_EMPTY_PATH) && dirfd != LX_AT_FDCWD)
        return sys_fstat(T, dirfd, ust);
    vnode *n;
    int rc = stat_target(T, dirfd, path, flags, &n);
    if (rc)
        return rc;
    lx_stat st;
    vn_stat(n, &st);
    vn_put(n);
    return copy_to_user(ust, &st, sizeof(st)) ? -LX_EFAULT : 0;
}

long sys_statx(task *T, int dirfd, uint64_t upath, int flags, uint32_t mask, uint64_t ubuf)
{
    GET_PATH(path, upath);
    lx_stat st;
    if (!path[0] && (flags & LX_AT_EMPTY_PATH) && dirfd != LX_AT_FDCWD) {
        GET_FILE(f, dirfd);
        stat_file(f, &st);
        kfile_put(f);
    } else {
        vnode *n;
        int rc = stat_target(T, dirfd, path, flags, &n);
        if (rc)
            return rc;
        vn_stat(n, &st);
        vn_put(n);
    }
    lx_statx x;
    memset(&x, 0, sizeof(x));
    x.stx_mask = LX_STATX_BASIC_STATS;
    /* The mount it is on (systemd's chase() wants it) and whether it is a
     * mount's root. */
    {
        vnode *wn = NULL;
        if (!path[0] && (flags & LX_AT_EMPTY_PATH) && dirfd != LX_AT_FDCWD) {
            kfile *f = fd_get(T, dirfd);
            if (f) {
                wn = vn_get(f->vn);
                kfile_put(f);
            }
        } else if (stat_target(T, dirfd, path, flags, &wn)) {
            wn = NULL;
        }
        if (wn) {
            uint64_t magic;
            int id, root;
            fs_where(wn, &magic, &id, &root);
            vn_put(wn);
            x.stx_mask |= LX_STATX_MNT_ID | (mask & LX_STATX_MNT_ID_UNIQUE);
            x.stx_mnt_id = (uint64_t)id;
            x.stx_attributes_mask |= LX_STATX_ATTR_MOUNT_ROOT;
            if (root)
                x.stx_attributes |= LX_STATX_ATTR_MOUNT_ROOT;
        }
    }
    x.stx_blksize = (uint32_t)st.st_blksize;
    x.stx_nlink = st.st_nlink;
    x.stx_uid = st.st_uid;
    x.stx_gid = st.st_gid;
    x.stx_mode = (uint16_t)st.st_mode;
    x.stx_ino = st.st_ino;
    x.stx_size = (uint64_t)st.st_size;
    x.stx_blocks = (uint64_t)st.st_blocks;
    x.stx_atime.tv_sec = st.st_atime_;
    x.stx_mtime.tv_sec = st.st_mtime_;
    x.stx_ctime.tv_sec = st.st_ctime_;
    x.stx_btime.tv_sec = st.st_ctime_;
    x.stx_rdev_major = (uint32_t)(st.st_rdev >> 8);
    x.stx_rdev_minor = (uint32_t)(st.st_rdev & 0xff);
    x.stx_dev_major = (uint32_t)(st.st_dev >> 8);
    x.stx_dev_minor = (uint32_t)(st.st_dev & 0xff);
    return copy_to_user(ubuf, &x, sizeof(x)) ? -LX_EFAULT : 0;
}

long sys_readlinkat(task *T, int dirfd, uint64_t upath, uint64_t ubuf, int len)
{
    GET_PATH(path, upath);
    if (len <= 0)
        return -LX_EINVAL;
    vnode *n;
    /* An empty path names dirfd itself: a symlink opened with O_PATH and
     * O_NOFOLLOW, as Linux allows since 2.6.39. systemd reads links that
     * way (chase(), so systemd-tmpfiles' L lines), and failed with ENOENT
     * here. As on Linux, an empty path that is not a symlink is ENOENT,
     * a named file that is not one EINVAL. */
    int empty = !path[0];
    int rc = empty ? stat_target(T, dirfd, path, LX_AT_EMPTY_PATH, &n) : vfs_lookup(T, dirfd, path, 0, &n);
    if (rc)
        return empty && rc == -LX_EINVAL ? -LX_ENOENT : rc;
    char buf[K_PATH_MAX];
    rc = LX_S_ISLNK(n->mode) && n->ops->readlink ? n->ops->readlink(n, buf, sizeof(buf))
                                                 : (empty ? -LX_ENOENT : -LX_EINVAL);
    vn_put(n);
    if (rc < 0)
        return rc;
    if (rc > len)
        rc = len;
    return copy_to_user(ubuf, buf, (size_t)rc) ? -LX_EFAULT : rc;
}

long sys_faccessat(task *T, int dirfd, uint64_t upath, int mode, int flags)
{
    if (mode & ~7)
        return -LX_EINVAL;
    if (flags & ~(LX_AT_EACCESS | LX_AT_SYMLINK_NOFOLLOW | LX_AT_EMPTY_PATH))
        return -LX_EINVAL;
    GET_PATH(path, upath);
    /* With the real ids (the lookup too), unless AT_EACCESS: what a setuid
     * program asks is whether its user could. */
    const kcred *c = &T->cred;
    kcred real;
    if (!(flags & LX_AT_EACCESS) && (c->fsuid != c->uid || c->fsgid != c->gid)) {
        real = *c;
        real.fsuid = real.uid;
        real.fsgid = real.gid;
        c = &real;
    }
    vnode *n;
    int rc = stat_target_cred(T, c, dirfd, path, flags, &n);
    if (rc)
        return rc;
    rc = k_permission(c, n, mode);   /* R_OK, W_OK, X_OK are K_MAY_* */
    vn_put(n);
    return rc;
}

/* ---- directories ------------------------------------------------------- */

long sys_getdents64(task *T, int fd, uint64_t ubuf, size_t len)
{
    GET_FILE(f, fd);
    long r = 0;
    if (!f->vn || !LX_S_ISDIR(f->vn->mode) || !f->vn->ops->readdir) {
        kfile_put(f);
        return -LX_ENOTDIR;
    }
    if (mm_check(T->mm, ubuf, len, 1)) {
        kfile_put(f);
        return -LX_EFAULT;
    }
    uint8_t *out = (uint8_t *)(uintptr_t)ubuf;
    size_t pos = 0;
    /* "." and ".." first: cookies 0 and 1; the file system's own from 2. */
    while (1) {
        kdirent e;
        uint64_t cookie = f->dir_cookie;
        int got;
        if (cookie == 0) {
            strcpy(e.name, ".");
            e.ino = f->vn->ino;
            e.type = LX_DT_DIR;
            got = 0;
            cookie = 1;
        } else if (cookie == 1) {
            strcpy(e.name, "..");
            e.ino = 2;
            e.type = LX_DT_DIR;
            got = 0;
            cookie = 2;
        } else {
            uint64_t c = cookie - 2;
            got = f->vn->ops->readdir(f->vn, &c, &e);
            cookie = c + 2;
        }
        if (got < 0) {   /* the directory could not be read (ENOMEM): an error, not its end */
            if (!pos)
                r = got;
            break;
        }
        if (got > 0)
            break;
        size_t nl = strlen(e.name);
        size_t rec = (19 + nl + 1 + 7) & ~(size_t)7;
        if (pos + rec > len) {
            if (!pos)
                r = -LX_EINVAL;
            break;
        }
        uint8_t *d = out + pos;
        memset(d, 0, rec);
        memcpy(d, &e.ino, 8);
        int64_t off = (int64_t)cookie;
        memcpy(d + 8, &off, 8);
        uint16_t reclen = (uint16_t)rec;
        memcpy(d + 16, &reclen, 2);
        d[18] = e.type;
        memcpy(d + 19, e.name, nl);
        pos += rec;
        f->dir_cookie = cookie;
    }
    if (r == 0)
        r = (long)pos;
    kfile_put(f);
    return r;
}

long sys_getcwd(task *T, uint64_t ubuf, size_t len)
{
    char p[K_PATH_MAX];
    int r = vfs_path_of(T->cwd, p, sizeof(p));
    if (r < 0)
        return r;
    if ((size_t)r + 1 > len)
        return -LX_ERANGE;
    return copy_to_user(ubuf, p, (size_t)r + 1) ? -LX_EFAULT : r + 1;
}

long sys_chdir(task *T, uint64_t upath)
{
    GET_PATH(path, upath);
    vnode *n;
    int rc = vfs_lookup(T, LX_AT_FDCWD, path, 1, &n);
    if (rc)
        return rc;
    if (!LX_S_ISDIR(n->mode)) {
        vn_put(n);
        return -LX_ENOTDIR;
    }
    rc = k_permission(&T->cred, n, K_MAY_EXEC);
    if (rc) {
        vn_put(n);
        return rc;
    }
    vn_put(T->cwd);
    T->cwd = n;
    return 0;
}

long sys_fchdir(task *T, int fd)
{
    GET_FILE(f, fd);
    long r = -LX_ENOTDIR;
    if (f->vn && LX_S_ISDIR(f->vn->mode)) {
        r = k_permission(&T->cred, f->vn, K_MAY_EXEC);
        if (!r) {
            vn_put(T->cwd);
            T->cwd = vn_get(f->vn);
        }
    }
    kfile_put(f);
    return r;
}

long sys_mkdirat(task *T, int dirfd, uint64_t upath, uint32_t mode)
{
    GET_PATH(path, upath);
    vnode *dir;
    char name[256];
    int rc = vfs_lookup_parent(T, dirfd, path, &dir, name);
    if (rc)
        return rc;
    /* mkdir keeps only the permissions and the sticky bit (a setgid parent
     * adds its setgid bit: k_create). */
    rc = k_create(T, dir, name, LX_S_IFDIR | (mode & 01777 & ~T->umask), NULL, NULL);
    vn_put(dir);
    return rc;
}

long sys_mknodat(task *T, int dirfd, uint64_t upath, uint32_t mode, uint64_t dev)
{
    (void)dev;
    GET_PATH(path, upath);
    uint32_t type = mode & LX_S_IFMT;
    if (type != LX_S_IFREG && type != LX_S_IFIFO && type != 0)
        return -LX_EPERM;
    vnode *dir;
    char name[256];
    int rc = vfs_lookup_parent(T, dirfd, path, &dir, name);
    if (rc)
        return rc;
    rc = k_create(T, dir, name, (type ? type : LX_S_IFREG) | (mode & 07777 & ~T->umask), NULL, NULL);
    vn_put(dir);
    return rc;
}

long sys_unlinkat(task *T, int dirfd, uint64_t upath, int flags)
{
    GET_PATH(path, upath);
    vnode *dir;
    char name[256];
    int rc = vfs_lookup_parent(T, dirfd, path, &dir, name);
    if (rc)
        return rc;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        rc = -LX_EINVAL;
    else if (!dir->ops->unlink)
        rc = -LX_EROFS;
    else if (!(rc = may_delete_name(T, dir, name)))
        rc = dir->ops->unlink(dir, name, flags & LX_AT_REMOVEDIR);
    vn_put(dir);
    return rc;
}

long sys_symlinkat(task *T, uint64_t utarget, int dirfd, uint64_t upath)
{
    GET_PATH(target, utarget);
    GET_PATH(path, upath);
    vnode *dir;
    char name[256];
    int rc = vfs_lookup_parent(T, dirfd, path, &dir, name);
    if (rc)
        return rc;
    rc = k_create(T, dir, name, LX_S_IFLNK | 0777, target, NULL);
    vn_put(dir);
    return rc;
}

long sys_linkat(task *T, int odirfd, uint64_t uold, int ndirfd, uint64_t unew, int flags)
{
    GET_PATH(oldp, uold);
    GET_PATH(newp, unew);
    vnode *target, *dir;
    char name[256];
    int rc = vfs_lookup(T, odirfd, oldp, flags & LX_AT_SYMLINK_FOLLOW, &target);
    if (rc)
        return rc;
    rc = vfs_lookup_parent(T, ndirfd, newp, &dir, name);
    if (!rc) {
        rc = !dir->ops->link ? -LX_EPERM : k_may_create(&T->cred, dir, name);
        if (!rc)
            rc = dir->ops->link(dir, name, target);
        vn_put(dir);
    }
    vn_put(target);
    return rc;
}

/* rename: the source may be removed from its directory, the target
 * replaced or created in its own, and a directory that changes parent needs
 * write permission on itself (its ".." changes). */
static int may_rename(task *T, vnode *od, const char *on, vnode *nd, const char *nn)
{
    const kcred *c = &T->cred;
    if (cred_fs_capable(c))
        return 0;
    int rc = may_delete_name(T, od, on);
    if (rc)
        return rc;
    vnode *src, *dst;
    if (od->ops->lookup(od, on, &src))
        return -LX_ENOENT;
    if (k_permission(c, nd, K_MAY_EXEC))
        rc = -LX_EACCES;
    else if (nd->ops->lookup && nd->ops->lookup(nd, nn, &dst) == 0) {
        rc = dst == src ? 0 : k_may_delete(c, nd, dst);
        vn_put(dst);
    } else
        rc = k_permission(c, nd, K_MAY_WRITE | K_MAY_EXEC);
    if (!rc && LX_S_ISDIR(src->mode) && od != nd)
        rc = k_permission(c, src, K_MAY_WRITE);
    vn_put(src);
    return rc;
}

long sys_renameat2(task *T, int odirfd, uint64_t uold, int ndirfd, uint64_t unew, unsigned flags)
{
    GET_PATH(oldp, uold);
    GET_PATH(newp, unew);
    vnode *od, *nd;
    char on[256], nn[256];
    int rc = vfs_lookup_parent(T, odirfd, oldp, &od, on);
    if (rc)
        return rc;
    rc = vfs_lookup_parent(T, ndirfd, newp, &nd, nn);
    if (rc) {
        vn_put(od);
        return rc;
    }
    if (flags & 1) { /* RENAME_NOREPLACE */
        vnode *x;
        if (nd->ops->lookup && nd->ops->lookup(nd, nn, &x) == 0) {
            vn_put(x);
            rc = -LX_EEXIST;
        }
    }
    if (!rc && od->ops == nd->ops && od->ops->rename)
        rc = may_rename(T, od, on, nd, nn);
    if (!rc)
        rc = od->ops != nd->ops ? -LX_EXDEV : od->ops->rename ? od->ops->rename(od, on, nd, nn) : -LX_EROFS;
    vn_put(od);
    vn_put(nd);
    return rc;
}

/* chmod: by the owner or root. The setgid bit stays only for a member of
 * the file's group (or root). */
static int do_chmod(task *T, vnode *n, uint32_t mode)
{
    if (!n->ops->setattr)
        return -LX_EPERM;
    const kcred *c = &T->cred;
    mode &= 07777;
    if (!cred_fs_capable(c)) {
        lx_stat st;
        vn_stat(n, &st);
        if (st.st_uid != c->fsuid)
            return -LX_EPERM;
        if ((mode & LX_S_ISGID) && !cred_in_group(c, st.st_gid))
            mode &= ~(uint32_t)LX_S_ISGID;
    }
    return n->ops->setattr(n, SETATTR_MODE, mode, 0, 0, NULL);
}

/* chown: root gives files away; an owner may only change the group, to one
 * of its own. -1 leaves an id as it is. A file (not a directory) loses its
 * setuid bit, and its setgid bit when group execute is set, even when root
 * changes it, as on Linux. */
static int do_chown(task *T, vnode *n, uint32_t uid, uint32_t gid)
{
    if (!n->ops->setattr)
        return -LX_EPERM;
    const kcred *c = &T->cred;
    lx_stat st;
    vn_stat(n, &st);
    if (!cred_fs_capable(c)) {
        int owner = st.st_uid == c->fsuid;
        if (uid != (uint32_t)-1 && !(owner && uid == st.st_uid))
            return -LX_EPERM;
        if (gid != (uint32_t)-1 && !(owner && (gid == st.st_gid || cred_in_group(c, gid))))
            return -LX_EPERM;
    }
    int rc = n->ops->setattr(n, SETATTR_OWNER, 0, uid, gid, NULL);
    if (rc || LX_S_ISDIR(n->mode) || !(n->mode & (LX_S_ISUID | LX_S_ISGID)))
        return rc;
    uint32_t m = n->mode & 07777 & ~(uint32_t)LX_S_ISUID;
    if ((m & LX_S_ISGID) && ((m & 010) || (!cred_fs_capable(c) && !cred_in_group(c, st.st_gid))))
        m &= ~(uint32_t)LX_S_ISGID;
    if (m != (n->mode & 07777))
        n->ops->setattr(n, SETATTR_MODE, m, 0, 0, NULL);
    return 0;
}

long sys_fchmodat(task *T, int dirfd, uint64_t upath, uint32_t mode, int flags)
{
    GET_PATH(path, upath);
    if (flags & ~(LX_AT_SYMLINK_NOFOLLOW | LX_AT_EMPTY_PATH))
        return -LX_EINVAL;
    vnode *n;
    int rc = stat_target(T, dirfd, path, flags, &n);
    if (rc)
        return rc;
    rc = LX_S_ISLNK(n->mode) ? -LX_EOPNOTSUPP : do_chmod(T, n, mode);   /* fchmodat2 AT_SYMLINK_NOFOLLOW */
    vn_put(n);
    return rc;
}

long sys_fchownat(task *T, int dirfd, uint64_t upath, uint32_t uid, uint32_t gid, int flags)
{
    GET_PATH(path, upath);
    vnode *n;
    int rc = stat_target(T, dirfd, path, flags, &n);
    if (rc)
        return rc;
    rc = do_chown(T, n, uid, gid);
    vn_put(n);
    return rc;
}

long sys_fchmod(task *T, int fd, uint32_t mode)
{
    GET_FILE(f, fd);
    long rc = f->vn ? do_chmod(T, f->vn, mode) : 0;
    kfile_put(f);
    return rc;
}

long sys_fchown(task *T, int fd, uint32_t uid, uint32_t gid)
{
    GET_FILE(f, fd);
    long rc = f->vn ? do_chown(T, f->vn, uid, gid) : 0;
    kfile_put(f);
    return rc;
}

#define UTIME_NOW ((1L << 30) - 1)
#define UTIME_OMIT ((1L << 30) - 2)

long sys_utimensat(task *T, int dirfd, uint64_t upath, uint64_t utimes, int flags)
{
    lx_timespec ts[2];
    uint64_t now = k_realtime_ns();
    int explicit = 0;   /* times given (not just "now"): only the owner or root */
    if (utimes) {
        if (copy_from_user(ts, utimes, sizeof(ts)))
            return -LX_EFAULT;
        for (int i = 0; i < 2; i++)
            if ((ts[i].tv_nsec < 0 || ts[i].tv_nsec > 999999999) && ts[i].tv_nsec != UTIME_NOW &&
                ts[i].tv_nsec != UTIME_OMIT)
                return -LX_EINVAL;
        if (ts[0].tv_nsec == UTIME_OMIT && ts[1].tv_nsec == UTIME_OMIT)
            return 0;   /* nothing to do: not even the path is looked at */
        explicit = !(ts[0].tv_nsec == UTIME_NOW && ts[1].tv_nsec == UTIME_NOW);
        for (int i = 0; i < 2; i++)
            if (ts[i].tv_nsec == UTIME_NOW) {
                ts[i].tv_sec = (int64_t)(now / 1000000000ULL);
                ts[i].tv_nsec = 0;
            }
    } else {
        ts[0].tv_sec = ts[1].tv_sec = (int64_t)(now / 1000000000ULL);
        ts[0].tv_nsec = ts[1].tv_nsec = 0;
    }
    vnode *n;
    int rc;
    if (!upath) {
        GET_FILE(f, dirfd);
        n = vn_get(f->vn);
        kfile_put(f);
        if (!n)
            return -LX_EBADF;
    } else {
        GET_PATH(path, upath);
        rc = stat_target(T, dirfd, path, flags, &n);
        if (rc)
            return rc;
    }
    /* Explicit times: the owner or root. Now: also anyone who may write. */
    rc = 0;
    if (!k_owner_or_capable(&T->cred, n))
        rc = explicit ? -LX_EPERM : k_permission(&T->cred, n, K_MAY_WRITE);
    if (!rc && (ts[0].tv_nsec == UTIME_OMIT || ts[1].tv_nsec == UTIME_OMIT)) {
        lx_stat st;   /* UTIME_OMIT: that time stays */
        vn_stat(n, &st);
        if (ts[0].tv_nsec == UTIME_OMIT)
            ts[0] = (lx_timespec){st.st_atime_, (int64_t)st.st_atime_nsec};
        if (ts[1].tv_nsec == UTIME_OMIT)
            ts[1] = (lx_timespec){st.st_mtime_, (int64_t)st.st_mtime_nsec};
    }
    if (!rc)
        rc = n->ops->setattr ? n->ops->setattr(n, SETATTR_TIMES, 0, 0, 0, ts) : 0;
    vn_put(n);
    return rc;
}

long sys_ftruncate(task *T, int fd, int64_t len)
{
    GET_FILE(f, fd);
    long rc = -LX_EINVAL;
    if (len >= 0 && f->vn && is_writable(f->flags) && f->vn->ops->truncate) {
        drop_privs(T, f->vn);
        rc = f->vn->ops->truncate(f->vn, (uint64_t)len);
    }
    kfile_put(f);
    return rc;
}

long sys_truncate(task *T, uint64_t upath, int64_t len)
{
    GET_PATH(path, upath);
    vnode *n;
    int rc = vfs_lookup(T, LX_AT_FDCWD, path, 1, &n);
    if (rc)
        return rc;
    if (len < 0)
        rc = -LX_EINVAL;
    else if (LX_S_ISDIR(n->mode))
        rc = -LX_EISDIR;
    else if (!(rc = k_permission(&T->cred, n, K_MAY_WRITE))) {
        drop_privs(T, n);
        rc = n->ops->truncate ? n->ops->truncate(n, (uint64_t)len) : -LX_EINVAL;
    }
    vn_put(n);
    return rc;
}

/* fallocate: mode 0 makes the file at least off + len bytes long (the
 * bytes are there at once: nothing here is sparse), KEEP_SIZE alone has
 * nothing to do, PUNCH_HOLE|KEEP_SIZE zeroes the range inside the file;
 * the other modes are EOPNOTSUPP (posix_fallocate then writes the zeros
 * itself). Before, every mode did nothing and a posix_fallocate'd file
 * stayed empty. */
long sys_fallocate(task *T, int fd, int mode, int64_t off, int64_t len)
{
    GET_FILE(f, fd);
    long rc = 0;
    uint32_t type = f->vn ? f->vn->mode & LX_S_IFMT : 0;
    /* (In vfs_fallocate's order.) */
    if (off < 0 || len <= 0)
        rc = -LX_EINVAL;
    else if (mode & ~(LX_FALLOC_FL_KEEP_SIZE | LX_FALLOC_FL_PUNCH_HOLE))
        rc = -LX_EOPNOTSUPP;
    else if ((mode & LX_FALLOC_FL_PUNCH_HOLE) && !(mode & LX_FALLOC_FL_KEEP_SIZE))
        rc = -LX_EOPNOTSUPP;   /* a hole never changes the size */
    else if (!is_writable(f->flags))
        rc = -LX_EBADF;
    else if (!f->vn || type == LX_S_IFIFO)
        rc = (f->flags & K_O_SOCKET) ? -LX_ENODEV : -LX_ESPIPE;
    else if (type == LX_S_IFDIR)
        rc = -LX_EISDIR;
    else if (type != LX_S_IFREG)
        rc = -LX_ENODEV;
    else if (len > INT64_MAX - off)
        rc = -LX_EFBIG;   /* (off >= 0 and len > 0 here: no signed overflow) */
    if (rc) {
        kfile_put(f);
        return rc;
    }
    vnode *n = f->vn;
    /* A memfd's pages are its object's (shm.c): mode 0 and KEEP_SIZE put
     * them there, a punched hole gives back the whole pages nothing maps,
     * and its seals have their say. (A file's page cache, when it has one,
     * is reached below through the file's own operations.) */
    shmobj *o = shm_of_memfd(n);
    if (o) {
        rc = shm_fallocate(o, mode, (uint64_t)off, (uint64_t)len);
        kfile_put(f);
        return rc;
    }
    lx_stat st;
    vn_stat(n, &st);
    uint64_t size = (uint64_t)st.st_size, end = (uint64_t)(off + len);
    if (mode & LX_FALLOC_FL_PUNCH_HOLE) {
        /* Zeroes over [off, end) inside the file, a piece at a time. */
        static const uint8_t zeros[16384];
        if (end > size)
            end = size;
        drop_privs(T, n);
        for (uint64_t a = (uint64_t)off; a < end && !rc;) {
            size_t c = end - a < sizeof(zeros) ? (size_t)(end - a) : sizeof(zeros);
            long w = n->ops->pwrite ? n->ops->pwrite(n, zeros, c, a) : -LX_EOPNOTSUPP;
            if (w <= 0)
                rc = w ? w : -LX_EIO;
            else
                a += (uint64_t)w;
        }
    } else if (!mode && end > size) {
        drop_privs(T, n);
        rc = n->ops->truncate ? n->ops->truncate(n, end) : -LX_EOPNOTSUPP;
    }
    kfile_put(f);
    return rc;
}

/* Which of the loader's file systems a node is on, by where vfs_init
 * mounts them: its statfs type and its mount id (statx, and
 * /proc/self/mountinfo, synth.c, which lists the same ids). systemd's tools
 * look for /proc by its type and for mounts by their ids. */
static int under(const char *p, const char *dir)
{
    size_t n = strlen(dir);
    return !strncmp(p, dir, n) && (p[n] == 0 || p[n] == '/');
}

void fs_where(vnode *n, uint64_t *magic, int *mnt_id, int *is_root)
{
    char p[K_PATH_MAX];
    if (!n || vfs_path_of(n, p, sizeof(p)) < 0)
        p[0] = 0;
    static const struct {
        const char *dir;
        uint64_t magic;
        int id;
    } m[] = {
        {"/proc", 0x9fa0, K_MNT_PROC},              /* PROC_SUPER_MAGIC */
        {"/sys", 0x62656572, K_MNT_SYS},            /* SYSFS_MAGIC */
        {"/dev/pts", 0x1cd1, K_MNT_DEVPTS},         /* DEVPTS_SUPER_MAGIC */
        {"/dev", 0x01021994, K_MNT_DEV},            /* TMPFS_MAGIC (devtmpfs) */
        {"/mnt/sd", 0x4d44, K_MNT_SD},              /* MSDOS_SUPER_MAGIC */
    };
    for (size_t i = 0; i < sizeof(m) / sizeof(*m); i++)
        if (under(p, m[i].dir) && (m[i].id != K_MNT_SD || k_hostfs_dir)) {
            *magic = m[i].magic;
            *mnt_id = m[i].id;
            if (is_root)
                *is_root = !strcmp(p, m[i].dir);
            return;
        }
    *magic = 0x01021994;   /* TMPFS_MAGIC: the root, in memory (persist.c says overlayfs when it saves) */
    *mnt_id = K_MNT_ROOT;
    if (is_root)
        *is_root = !strcmp(p, "/");
}

long sys_statfs(task *T, uint64_t nr, const uint64_t a[6])
{
    uint64_t st[15] = {0};
    uint64_t ubuf = a[1];
    vnode *n = NULL;
    if (nr == NR_statfs) {
        GET_PATH(path, a[0]);
        int rc = vfs_lookup(T, LX_AT_FDCWD, path, 1, &n);
        if (rc)
            return rc;
    } else {
        kfile *f = fd_get(T, (int)a[0]);
        if (!f)
            return -LX_EBADF;
        n = vn_get(f->vn);
        int sock = (f->flags & K_O_SOCKET) != 0;
        kfile_put(f);
        if (!n)
            st[0] = sock ? 0x534f434b : 0x50495045;   /* SOCKFS_MAGIC, PIPEFS_MAGIC */
    }
    if (n) {
        int id;
        fs_where(n, &st[0], &id, NULL);
        vn_put(n);
    }
    size_t total, used;
    be_arena_stats(&total, &used);
    st[1] = 4096;                /* f_bsize */
    st[2] = total / 4096;        /* f_blocks */
    st[3] = st[4] = (total - used) / 4096;
    st[5] = 1 << 20;             /* f_files */
    st[6] = 1 << 19;             /* f_ffree */
    st[8] = 255;                 /* f_namelen */
    st[9] = 4096;                /* f_frsize */
    return copy_to_user(ubuf, st, 120) ? -LX_EFAULT : 0;
}

/* ---- descriptors ------------------------------------------------------- */

long sys_dup3(task *T, int oldfd, int newfd, int flags)
{
    if (oldfd == newfd)
        return -LX_EINVAL;
    if (newfd < 0 || newfd >= fd_limit(T))
        return -LX_EBADF;
    kfile *f = fd_get(T, oldfd);
    if (!f)
        return -LX_EBADF;
    if (T->fdt->fd[newfd])
        sys_close(T, newfd);
    T->fdt->fd[newfd] = f;
    T->fdt->cloexec[newfd] = (flags & LX_O_CLOEXEC) ? 1 : 0;
    return newfd;
}

long sys_dup(task *T, int fd)
{
    kfile *f = fd_get(T, fd);
    if (!f)
        return -LX_EBADF;
    return fd_install(T, f, 0, 0);
}

long sys_fcntl(task *T, int fd, int cmd, uint64_t arg)
{
    if (fd < 0 || fd >= K_MAX_FDS || !T->fdt->fd[fd])
        return -LX_EBADF;
    kfile *f = T->fdt->fd[fd];
    switch (cmd) {
    case LX_F_DUPFD:
    case LX_F_DUPFD_CLOEXEC:
        if (arg >= (uint64_t)fd_limit(T))
            return -LX_EINVAL;
        return fd_install(T, kfile_get(f), (int)arg, cmd == LX_F_DUPFD_CLOEXEC);
    case LX_F_GETFD:
        return T->fdt->cloexec[fd] ? LX_FD_CLOEXEC : 0;
    case LX_F_SETFD:
        T->fdt->cloexec[fd] = (arg & LX_FD_CLOEXEC) ? 1 : 0;
        return 0;
    case LX_F_GETFL:
        return f->flags & ~K_O_SOCKET;
    case LX_F_SETFL: {
        int keep = LX_O_ACCMODE | LX_O_PATH | K_O_SOCKET;
        f->flags = (f->flags & keep) | ((int)arg & (LX_O_APPEND | LX_O_NONBLOCK));
        return 0;
    }
    case LX_F_GETLK:
    case LX_F_OFD_GETLK: {
        /* Nobody else holds a lock: l_type = F_UNLCK. */
        int16_t unlck = 2;
        return copy_to_user(arg, &unlck, 2) ? -LX_EFAULT : 0;
    }
    case LX_F_SETLK:
    case LX_F_SETLKW:
    case LX_F_OFD_SETLK:
    case LX_F_OFD_SETLKW:
        return 0;
    case LX_F_GETPIPE_SZ:
        return 65536;
    case LX_F_SETPIPE_SZ:
        return (long)arg;
    case LX_F_SETOWN:
    case LX_F_GETOWN:
        return 0;
    case LX_F_ADD_SEALS:
    case LX_F_GET_SEALS:
        return shm_fcntl_seals(f, cmd, arg);   /* memfds' (shm.c) */
    }
    return -LX_EINVAL;
}

long sys_ioctl(task *T, int fd, unsigned long req, uint64_t arg)
{
    GET_FILE(f, fd);
    long r;
    if (req == LX_FIOCLEX || req == LX_FIONCLEX) {
        T->fdt->cloexec[fd] = req == LX_FIOCLEX;
        r = 0;
    } else if (req == LX_FIONBIO) {
        int on = 0;
        if (copy_from_user(&on, arg, 4))
            r = -LX_EFAULT;
        else {
            f->flags = on ? f->flags | LX_O_NONBLOCK : f->flags & ~LX_O_NONBLOCK;
            r = 0;
        }
    } else if (f->ops && f->ops->ioctl) {
        r = f->ops->ioctl(f, req, arg);
    } else {
        r = -LX_ENOTTY;
    }
    kfile_put(f);
    return r;
}

long sys_close_range(task *T, unsigned first, unsigned last, unsigned flags)
{
    for (unsigned i = first; i <= last && i < K_MAX_FDS; i++) {
        if (!T->fdt->fd[i])
            continue;
        if (flags & 4) /* CLOSE_RANGE_CLOEXEC */
            T->fdt->cloexec[i] = 1;
        else
            sys_close(T, (int)i);
    }
    return 0;
}
