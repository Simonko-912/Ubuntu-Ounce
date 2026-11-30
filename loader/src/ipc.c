/* SPDX-License-Identifier: MIT
 *
 * SysV shared memory: shmget, shmat, shmdt and shmctl, and their files in
 * /proc (sysvipc/shm, sys/kernel/shmmax, shmall, shmmni). X's MIT-SHM is
 * the main user: cairo (GTK) and Qt hand the X server their images through
 * a segment instead of the socket.
 *
 * A segment is a shared memory object (shm.c) of kind SHM_SYSV, with
 * Linux's attributes around it. Its pages are all there from shmget on, in
 * one run (64 KiB-aligned when that big): nothing is paged in on demand, and
 * shmat then never has to move them. Every attachment, in any process, is
 * at that run's address; a second attachment in the same process is the
 * same address too (one page, one address: shm.h), counted twice.
 *
 * nattch is the object's mapping count, which counts pieces as Linux counts
 * VMAs (an attachment split by mprotect counts twice, as on Linux). A fork
 * child runs in its parent's memory: what it attaches is undone when it
 * gives that memory back (mm_restore), so fork adds nothing. A segment
 * goes once IPC_RMID was asked for and nothing is attached; until then a
 * removed segment keeps its id (key 0, mode | SHM_DEST), as on Linux.
 *
 * The table is one namespace: the isolation track's IPC namespaces would
 * key it (ns.c, later).
 */
#include "kernel.h"
#include "shm.h"
#include "cred.h"
#include "backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG AO_PAGE
#define PGUP(x) (((uint64_t)(x) + PG - 1) & ~(uint64_t)(PG - 1))

#define SHMMNI 4096
#define SHMMAX (~0ULL - (1ULL << 24))   /* Linux's defaults (64-bit): ULONG_MAX - 2^24 */
#define SHMALL (~0ULL - (1ULL << 24))   /* (pages) */
#define LX_IPC_PRIVATE 0
#define LX_IPC_CREAT 01000
#define LX_IPC_EXCL 02000
#define LX_IPC_RMID 0
#define LX_IPC_SET 1
#define LX_IPC_STAT 2
#define LX_IPC_INFO 3
#define LX_IPC_64 0x100
#define LX_SHM_LOCK 11
#define LX_SHM_UNLOCK 12
#define LX_SHM_STAT 13
#define LX_SHM_INFO 14
#define LX_SHM_STAT_ANY 15
#define LX_SHM_RDONLY 010000
#define LX_SHM_RND 020000
#define LX_SHM_REMAP 040000
#define LX_SHM_EXEC 0100000
#define LX_SHM_DEST 01000     /* in the mode: removed, still attached */
#define LX_SHM_LOCKED 02000

/* arm64's struct ipc64_perm and shmid64_ds (asm-generic). */
typedef struct {
    int32_t key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t seq, pad2;
    uint32_t pad3;
    uint64_t unused1, unused2;
} lx_ipc64_perm;

typedef struct {
    lx_ipc64_perm shm_perm;
    uint64_t shm_segsz;
    int64_t shm_atime, shm_dtime, shm_ctime;
    int32_t shm_cpid, shm_lpid;
    uint64_t shm_nattch;
    uint64_t unused4, unused5;
} lx_shmid64_ds;

_Static_assert(sizeof(lx_ipc64_perm) == 48, "ipc64_perm");
_Static_assert(sizeof(lx_shmid64_ds) == 112, "shmid64_ds");

typedef struct seg {
    int idx;
    uint16_t seq;
    int32_t key;
    uint64_t segsz;
    uint32_t uid, gid, cuid, cgid, mode;   /* mode: the permissions, SHM_LOCKED */
    int cpid, lpid;
    int64_t atime, dtime, ctime;
    int dest;                             /* IPC_RMID asked for */
    int busy;                             /* in shmat: it stays meanwhile (seg_unmapped) */
    shmobj *o;
} seg;

static seg *g_seg[SHMMNI];
static uint16_t g_seq;

static int64_t now_s(void) { return (int64_t)(k_realtime_ns() / 1000000000ULL); }
static int seg_id(const seg *s) { return s->idx + (int)s->seq * SHMMNI; }

static seg *seg_by_id(int id)
{
    if (id < 0)
        return NULL;
    seg *s = g_seg[id % SHMMNI];
    return s && seg_id(s) == id ? s : NULL;
}

static void seg_free(seg *s)
{
    g_seg[s->idx] = NULL;
    shm_set_owner(s->o, NULL, NULL);
    shm_put(s->o);
    free(s);
}

/* Nothing is attached any more (the last detach, exit or execve). A
 * removed segment goes then, unless a shmat is under way (SHM_REMAP over
 * its own last attachment: the new one comes right after, as Linux keeps
 * the segment across do_mmap). */
static void seg_unmapped(void *owner, shmobj *o)
{
    (void)o;
    seg *s = owner;
    task *t = k_task();
    s->dtime = now_s();
    if (t)
        s->lpid = t->pid;
    if (s->dest && !s->busy)
        seg_free(s);
}

static const shm_owner_ops seg_ops = {.unmapped = seg_unmapped};

/* Linux's ipcperms: the bits of flag (rwx for owner, group, others alike)
 * that the segment's mode grants the caller. 0, or -LX_EACCES. Root (who
 * has CAP_IPC_OWNER here) may do anything. */
static int seg_perm(task *T, const seg *s, int flag)
{
    const kcred *c = &T->cred;
    int want = (flag >> 6) | (flag >> 3) | flag;
    int granted = (int)s->mode;
    if (c->euid == s->cuid || c->euid == s->uid)
        granted >>= 6;
    else if (cred_in_group(c, s->cgid) || cred_in_group(c, s->gid))
        granted >>= 3;
    return (want & ~granted & 07) && c->euid != 0 ? -LX_EACCES : 0;
}

static int owner_or_root(task *T, const seg *s)
{
    uint32_t e = T->cred.euid;
    return e == 0 || e == s->uid || e == s->cuid;
}

long sys_shmget(task *T, int32_t key, uint64_t size, int flags)
{
    if (key != LX_IPC_PRIVATE) {
        for (int i = 0; i < SHMMNI; i++) {
            seg *s = g_seg[i];
            if (!s || s->key != key)
                continue;
            if ((flags & LX_IPC_CREAT) && (flags & LX_IPC_EXCL))
                return -LX_EEXIST;
            if (size > s->segsz)
                return -LX_EINVAL;
            int rc = seg_perm(T, s, flags & 0777);
            return rc ? rc : seg_id(s);
        }
        if (!(flags & LX_IPC_CREAT))
            return -LX_ENOENT;
    }
    if (size < 1 || size > SHMMAX)
        return -LX_EINVAL;
    int idx = -1;
    for (int i = 0; i < SHMMNI && idx < 0; i++)
        if (!g_seg[i])
            idx = i;
    if (idx < 0)
        return -LX_ENOSPC;
    char name[32];
    snprintf(name, sizeof(name), "SYSV%08x", (unsigned)key);
    seg *s = calloc(1, sizeof(*s));
    shmobj *o = shm_new(SHM_SYSV, name);
    uintptr_t base;
    /* All of its pages now, in one run: a segment never grows, and an
     * attachment then never has to wait for pages to move. */
    if (!s || !o || shm_truncate(o, size) || shm_map_base(o, 0, (size_t)size, &base)) {
        free(s);
        shm_put(o);
        return -LX_ENOMEM;
    }
    s->o = o;
    s->idx = idx;
    s->seq = g_seq++ & 0x7fff;
    s->key = key;
    s->segsz = size;
    s->uid = s->cuid = T->cred.euid;
    s->gid = s->cgid = T->cred.egid;
    s->mode = (uint32_t)flags & 0777;
    s->cpid = T->pid;
    s->ctime = now_s();
    shm_set_ident(o, 1, (uint64_t)seg_id(s));   /* maps: the inode is the id, as Linux's */
    shm_set_owner(o, &seg_ops, s);
    g_seg[idx] = s;
    return seg_id(s);
}

long sys_shmat(task *T, int id, uint64_t addr, int flags)
{
    seg *s = seg_by_id(id);
    if (!s)
        return -LX_EINVAL;
    if (addr) {
        if (flags & LX_SHM_RND)
            addr &= ~(uint64_t)(PG - 1);   /* SHMLBA is a page on arm64 */
        else if (addr & (PG - 1))
            return -LX_EINVAL;
    }
    if (!addr && (flags & LX_SHM_REMAP))
        return -LX_EINVAL;   /* nothing to replace */
    int rdonly = (flags & LX_SHM_RDONLY) != 0;
    int rc = seg_perm(T, s, rdonly ? 0444 : 0666);
    if (rc)
        return rc;
    if (flags & LX_SHM_EXEC)
        return -LX_EACCES;   /* heap memory never becomes executable */
    /* At an address: what is there stays unless SHM_REMAP (which replaces
     * it, as MAP_FIXED); an overlap is EINVAL. */
    int fixed = !addr ? 0 : (flags & LX_SHM_REMAP) ? 1 : 2;
    int prot = LX_PROT_READ | (rdonly ? 0 : LX_PROT_WRITE);
    s->busy++;
    long r = mm_map_object(T, s->o, addr, PGUP(s->segsz), prot, fixed, 0, !rdonly, 1);
    s->busy--;
    if (r == -LX_EEXIST)
        r = -LX_EINVAL;
    if (r >= 0) {
        s->atime = now_s();
        s->lpid = T->pid;
    }
    /* Removed, and the attachment SHM_REMAP replaced was its last while the
     * new one failed: it goes now, as seg_unmapped would have let it. */
    if (s->dest && !shm_nmaps(s->o))
        seg_free(s);
    return r;
}

long sys_shmdt(task *T, uint64_t addr)
{
    if (addr & (PG - 1))
        return -LX_EINVAL;
    shmobj *o = NULL;
    long r = mm_unmap_sysv(T->mm, addr, &o);
    if (o) {
        /* Linux sets these at every detach (the segment may be gone now:
         * removed, and that was its last attachment). */
        seg *s = shm_owner(o);
        if (s) {
            s->lpid = T->pid;
            s->dtime = now_s();
        }
        shm_put(o);
    }
    return r;
}

static void fill_ds(const seg *s, lx_shmid64_ds *d)
{
    memset(d, 0, sizeof(*d));
    d->shm_perm.key = s->key;
    d->shm_perm.uid = s->uid;
    d->shm_perm.gid = s->gid;
    d->shm_perm.cuid = s->cuid;
    d->shm_perm.cgid = s->cgid;
    d->shm_perm.mode = s->mode | (s->dest ? LX_SHM_DEST : 0);
    d->shm_perm.seq = s->seq;
    d->shm_segsz = s->segsz;
    d->shm_atime = s->atime;
    d->shm_dtime = s->dtime;
    d->shm_ctime = s->ctime;
    d->shm_cpid = s->cpid;
    d->shm_lpid = s->lpid;
    d->shm_nattch = (uint64_t)shm_nmaps(s->o);
}

static int top_index(void)
{
    int top = 0;
    for (int i = 0; i < SHMMNI; i++)
        if (g_seg[i])
            top = i;
    return top;
}

long sys_shmctl(task *T, int id, int cmd, uint64_t ubuf)
{
    cmd &= ~LX_IPC_64;   /* arm64 has one layout: the flag means nothing */
    seg *s;
    lx_shmid64_ds d;
    switch (cmd) {
    case LX_IPC_INFO: {
        /* struct shminfo64: shmmax, shmmin, shmmni, shmseg, shmall, 4 unused */
        uint64_t info[9] = {SHMMAX, 1, SHMMNI, SHMMNI, SHMALL, 0, 0, 0, 0};
        return copy_to_user(ubuf, info, sizeof(info)) ? -LX_EFAULT : top_index();
    }
    case LX_SHM_INFO: {
        struct {
            int32_t used_ids, pad;
            uint64_t shm_tot, shm_rss, shm_swp, swap_attempts, swap_successes;
        } in;
        memset(&in, 0, sizeof(in));
        for (int i = 0; i < SHMMNI; i++)
            if (g_seg[i]) {
                in.used_ids++;
                in.shm_tot += PGUP(g_seg[i]->segsz) / PG;
            }
        in.shm_rss = in.shm_tot;
        return copy_to_user(ubuf, &in, sizeof(in)) ? -LX_EFAULT : top_index();
    }
    case LX_SHM_STAT:
    case LX_SHM_STAT_ANY:
        /* By index: the id comes back. */
        if (id < 0 || id >= SHMMNI || !(s = g_seg[id]))
            return -LX_EINVAL;
        if (cmd == LX_SHM_STAT && seg_perm(T, s, 0444))
            return -LX_EACCES;
        fill_ds(s, &d);
        return copy_to_user(ubuf, &d, sizeof(d)) ? -LX_EFAULT : seg_id(s);
    }
    s = seg_by_id(id);
    if (!s)
        return -LX_EINVAL;
    switch (cmd) {
    case LX_IPC_STAT:
        if (seg_perm(T, s, 0444))
            return -LX_EACCES;
        fill_ds(s, &d);
        return copy_to_user(ubuf, &d, sizeof(d)) ? -LX_EFAULT : 0;
    case LX_IPC_SET:
        if (copy_from_user(&d, ubuf, sizeof(d)))
            return -LX_EFAULT;
        if (!owner_or_root(T, s))
            return -LX_EPERM;
        s->uid = d.shm_perm.uid;
        s->gid = d.shm_perm.gid;
        s->mode = (s->mode & ~0777u) | (d.shm_perm.mode & 0777);
        s->ctime = now_s();
        return 0;
    case LX_IPC_RMID:
        if (!owner_or_root(T, s))
            return -LX_EPERM;
        s->dest = 1;
        s->key = LX_IPC_PRIVATE;   /* no shmget finds it again */
        if (!shm_nmaps(s->o))
            seg_free(s);
        return 0;
    case LX_SHM_LOCK:
    case LX_SHM_UNLOCK:
        /* Nothing is ever swapped here: only the mode bit changes. */
        if (!owner_or_root(T, s))
            return -LX_EPERM;
        s->mode = cmd == LX_SHM_LOCK ? s->mode | LX_SHM_LOCKED : s->mode & ~(uint32_t)LX_SHM_LOCKED;
        s->ctime = now_s();
        return 0;
    }
    return -LX_EINVAL;
}

/* /proc/sysvipc/shm, in Linux's columns. */
int ipc_shm_text(char **out, size_t *len)
{
    size_t cap = 256, n = 0;
    char *b = malloc(cap);
    if (!b)
        return -LX_ENOMEM;
    n += (size_t)snprintf(b, cap,
                          "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid"
                          "      atime      dtime      ctime                   rss                  swap\n");
    for (int i = 0; i < SHMMNI; i++) {
        seg *s = g_seg[i];
        if (!s)
            continue;
        if (cap - n < 256) {
            char *nb = realloc(b, cap * 2);
            if (!nb)
                break;
            b = nb;
            cap *= 2;
        }
        n += (size_t)snprintf(b + n, cap - n,
                              "%10d %10d  %4o %21llu %5d %5d  %5d %5u %5u %5u %5u %10lld %10lld %10lld %21llu %21llu\n",
                              s->key, seg_id(s), s->mode | (s->dest ? LX_SHM_DEST : 0), (unsigned long long)s->segsz,
                              s->cpid, s->lpid, shm_nmaps(s->o), s->uid, s->gid, s->cuid, s->cgid, (long long)s->atime,
                              (long long)s->dtime, (long long)s->ctime, (unsigned long long)shm_bytes(s->o), 0ULL);
    }
    *out = b;
    *len = n;
    return 0;
}
