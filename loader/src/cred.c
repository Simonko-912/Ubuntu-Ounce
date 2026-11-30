/* SPDX-License-Identifier: MIT
 *
 * Users and groups: the id system calls (getuid .. setgroups, capget and
 * capset) with Linux's rules, and the permission checks on files that
 * vfs.c, fs.c and exec.c make. See cred.h.
 *
 * Every task has its own credentials (task.cred); fork copies them and the
 * threads of a process share them. pid 1 starts as root with no
 * supplementary groups.
 */
#include "kernel.h"
#include "cred.h"

#include <string.h>

#define NO_ID ((uint32_t)-1)

/* ---- permission checks ---------------------------------------------------- */

int cred_in_group(const kcred *c, uint32_t gid)
{
    if (!c || c->fsgid == gid)
        return 1;
    for (uint32_t i = 0; i < c->ngroups; i++)
        if (c->groups[i] == gid)
            return 1;
    return 0;
}

int cred_check(const kcred *c, uint32_t mode, uint32_t uid, uint32_t gid, int mask)
{
    mask &= K_MAY_READ | K_MAY_WRITE | K_MAY_EXEC;
    if (!c || !mask)
        return 0;
    if (c->fsuid == 0) {
        /* CAP_DAC_OVERRIDE: everything but running a file nobody may run. */
        if ((mask & K_MAY_EXEC) && !LX_S_ISDIR(mode) && !(mode & 0111))
            return -LX_EACCES;
        return 0;
    }
    uint32_t bits = c->fsuid == uid ? mode >> 6 : cred_in_group(c, gid) ? mode >> 3 : mode;
    return ((bits & (uint32_t)mask) == (uint32_t)mask) ? 0 : -LX_EACCES;
}

int k_permission(const kcred *c, vnode *n, int mask)
{
    mask &= K_MAY_READ | K_MAY_WRITE | K_MAY_EXEC;
    if (!c || !mask)
        return 0;
    uint32_t mode = n->mode, m = (uint32_t)mask;
    if (c->fsuid == 0)
        return cred_check(c, mode, 0, 0, mask);
    /* Owner, group and others all may: whoever c is, it may. */
    if ((mode & m) == m && ((mode >> 3) & m) == m && ((mode >> 6) & m) == m)
        return 0;
    lx_stat st;
    vn_stat(n, &st);
    /* /dev, /proc and /sys report root as the owner of everything, while on
     * Linux /proc/<pid> belongs to the process (and a process may always
     * look into its own /proc/self/fd). Their directories are looked into
     * as by their owner, so /proc/self/fd and /dev/stdout work for every
     * user; nothing there may be written. */
    if (LX_S_ISDIR(mode) && !(m & K_MAY_WRITE) && vfs_is_synth(n))
        st.st_uid = c->fsuid;
    return cred_check(c, mode, st.st_uid, st.st_gid, mask);
}

int k_owner_or_capable(const kcred *c, vnode *n)
{
    if (cred_fs_capable(c))
        return 1;
    lx_stat st;
    vn_stat(n, &st);
    return st.st_uid == c->fsuid;
}

int k_may_create(const kcred *c, vnode *dir, const char *name)
{
    int rc = k_permission(c, dir, K_MAY_WRITE | K_MAY_EXEC);
    if (rc && !k_permission(c, dir, K_MAY_EXEC) && dir->ops->lookup) {
        vnode *x;
        if (dir->ops->lookup(dir, name, &x) == 0) {
            vn_put(x);
            return -LX_EEXIST;   /* mkdir -p relies on it */
        }
    }
    return rc;
}

int k_may_delete(const kcred *c, vnode *dir, vnode *victim)
{
    int rc = k_permission(c, dir, K_MAY_WRITE | K_MAY_EXEC);
    if (rc || cred_fs_capable(c) || !(dir->mode & LX_S_ISVTX))
        return rc;
    lx_stat st;
    vn_stat(victim, &st);
    if (st.st_uid == c->fsuid)
        return 0;
    vn_stat(dir, &st);
    return st.st_uid == c->fsuid ? 0 : -LX_EPERM;
}

int k_create(task *t, vnode *dir, const char *name, uint32_t mode, const char *symlink, vnode **out)
{
    if (!dir->ops->create)
        return -LX_EROFS;
    const kcred *c = t ? &t->cred : NULL;
    int rc = k_may_create(c, dir, name);
    if (rc)
        return rc;
    uint32_t uid = c ? c->fsuid : 0, gid = c ? c->fsgid : 0;
    if (dir->mode & LX_S_ISGID) {
        lx_stat st;
        vn_stat(dir, &st);
        gid = st.st_gid;
        if (LX_S_ISDIR(mode))
            mode |= LX_S_ISGID;
    }
    /* A setgid file in a group its creator is not in loses the bit. */
    if (!LX_S_ISDIR(mode) && (mode & (LX_S_ISGID | 010)) == (LX_S_ISGID | 010) && !cred_fs_capable(c) &&
        !cred_in_group(c, gid))
        mode &= ~(uint32_t)LX_S_ISGID;
    vnode *n = NULL;
    rc = dir->ops->create(dir, name, mode, symlink, &n);
    if (rc)
        return rc;
    /* New nodes start as root's; anyone else's are given away. */
    if ((uid || gid) && n && n->ops->setattr)
        n->ops->setattr(n, SETATTR_OWNER, 0, uid, gid, NULL);
    if (out)
        *out = n;
    else
        vn_put(n);
    return 0;
}

/* ---- the id system calls ------------------------------------------------------ */

static long put3(const uint64_t a[6], uint32_t x, uint32_t y, uint32_t z)
{
    if (copy_to_user(a[0], &x, 4) || copy_to_user(a[1], &y, 4) || copy_to_user(a[2], &z, 4))
        return -LX_EFAULT;
    return 0;
}

/* setuid and setgid (one function: ids[0..3] are real, effective, saved and
 * file system ids of one kind). */
static long set_id(kcred *c, uint32_t *ids, uint32_t id)
{
    if (id == NO_ID)
        return -LX_EINVAL;
    if (cred_capable(c)) {
        ids[0] = ids[1] = ids[2] = ids[3] = id;
        return 0;
    }
    if (id != ids[0] && id != ids[2])
        return -LX_EPERM;
    ids[1] = ids[3] = id;
    return 0;
}

static long set_re_id(kcred *c, uint32_t *ids, uint32_t r, uint32_t e)
{
    int cap = cred_capable(c);
    if (r != NO_ID && r != ids[0] && r != ids[1] && !cap)
        return -LX_EPERM;
    if (e != NO_ID && e != ids[0] && e != ids[1] && e != ids[2] && !cap)
        return -LX_EPERM;
    uint32_t old_real = ids[0];
    if (r != NO_ID)
        ids[0] = r;
    if (e != NO_ID)
        ids[1] = e;
    /* The saved id follows the effective one when the real id is set, or
     * the effective one becomes anything but the (old) real id. */
    if (r != NO_ID || (e != NO_ID && e != old_real))
        ids[2] = ids[1];
    ids[3] = ids[1];
    return 0;
}

static long set_res_id(kcred *c, uint32_t *ids, uint32_t r, uint32_t e, uint32_t s)
{
    if (!cred_capable(c)) {
        uint32_t v[3] = {r, e, s};
        for (int i = 0; i < 3; i++)
            if (v[i] != NO_ID && v[i] != ids[0] && v[i] != ids[1] && v[i] != ids[2])
                return -LX_EPERM;
    }
    if (r != NO_ID)
        ids[0] = r;
    if (e != NO_ID)
        ids[1] = e;
    if (s != NO_ID)
        ids[2] = s;
    ids[3] = ids[1];
    return 0;
}

/* setfsuid and setfsgid return the old value whatever happens. */
static long set_fs_id(kcred *c, uint32_t *ids, uint32_t id)
{
    uint32_t old = ids[3];
    if (id != NO_ID && (id == ids[0] || id == ids[1] || id == ids[2] || id == ids[3] || cred_capable(c)))
        ids[3] = id;
    return old;
}

static long get_groups(kcred *c, int size, uint64_t ulist)
{
    if (size < 0)
        return -LX_EINVAL;
    if (size == 0)
        return c->ngroups;
    if ((uint32_t)size < c->ngroups)
        return -LX_EINVAL;
    if (c->ngroups && copy_to_user(ulist, c->groups, c->ngroups * sizeof(uint32_t)))
        return -LX_EFAULT;
    return c->ngroups;
}

static long set_groups(kcred *c, int size, uint64_t ulist)
{
    if (!cred_capable(c))
        return -LX_EPERM;
    /* Linux allows 65536; more than K_NGROUPS is refused here. */
    if (size < 0 || size > K_NGROUPS)
        return -LX_EINVAL;
    uint32_t g[K_NGROUPS];
    if (size && copy_from_user(g, ulist, (size_t)size * sizeof(uint32_t)))
        return -LX_EFAULT;
    /* Sorted, as Linux keeps (and getgroups returns) them. */
    for (int i = 1; i < size; i++)
        for (int j = i; j > 0 && g[j - 1] > g[j]; j--) {
            uint32_t x = g[j];
            g[j] = g[j - 1];
            g[j - 1] = x;
        }
    memcpy(c->groups, g, (size_t)size * sizeof(uint32_t));
    c->ngroups = (uint32_t)size;
    return 0;
}

/* capget and capset: the header's version decides how many 32-bit words of
 * each set there are (1 for version 1, 2 for versions 2 and 3). */
#define CAP_V1 0x19980330u
#define CAP_V2 0x20071026u
#define CAP_V3 0x20080522u

static long cap_header(uint64_t uhdr, int has_data, int *words, int *pid)
{
    uint32_t h[2];
    if (copy_from_user(h, uhdr, sizeof(h)))
        return -LX_EFAULT;
    if (h[0] == CAP_V1)
        *words = 1;
    else if (h[0] == CAP_V2 || h[0] == CAP_V3)
        *words = 2;
    else {
        /* An unknown version: the kernel answers with its own. */
        uint32_t v = CAP_V3;
        if (copy_to_user(uhdr, &v, 4))
            return -LX_EFAULT;
        return has_data ? -LX_EINVAL : 1;
    }
    *pid = (int)h[1];
    return 0;
}

static long sys_capget(task *t, uint64_t uhdr, uint64_t udata)
{
    int words, pid;
    long r = cap_header(uhdr, udata != 0, &words, &pid);
    if (r)
        return r < 0 ? r : 0;
    if (!udata)
        return 0;
    if (pid < 0)
        return -LX_EINVAL;
    task *target = pid ? task_by_pid(pid) : t;
    if (!target)
        return -LX_ESRCH;
    /* struct __user_cap_data_struct[2]: effective, permitted, inheritable.
     * Root has the 41 capabilities Linux 6.12 knows (CAP_LAST_CAP 40). */
    uint32_t d[6] = {0, 0, 0, 0, 0, 0};
    if (target->cred.euid == 0) {
        d[0] = d[1] = 0xffffffffu;
        d[3] = d[4] = 0x1ffu;
    }
    return copy_to_user(udata, d, (size_t)words * 12) ? -LX_EFAULT : 0;
}

static long sys_capset(task *t, uint64_t uhdr, uint64_t udata)
{
    int words, pid;
    long r = cap_header(uhdr, 1, &words, &pid);
    if (r)
        return r < 0 ? r : -LX_EINVAL;
    if (pid != 0 && pid != t->pid)
        return -LX_EPERM;
    uint32_t d[6] = {0, 0, 0, 0, 0, 0};
    if (copy_from_user(d, udata, (size_t)words * 12))
        return -LX_EFAULT;
    /* Root keeps every capability whatever it asks for (they follow the
     * ids); anyone else has none and can only ask for none. */
    if (cred_capable(&t->cred))
        return 0;
    for (int i = 0; i < 6; i++)
        if (d[i])
            return -LX_EPERM;
    return 0;
}

long sys_cred(task *t, uint64_t nr, const uint64_t a[6])
{
    kcred *c = &t->cred;
    uint32_t u[2][4] = {{c->uid, c->euid, c->suid, c->fsuid}, {c->gid, c->egid, c->sgid, c->fsgid}};
    int grp = 0;
    long r;
    switch (nr) {
    case NR_getuid: return c->uid;
    case NR_geteuid: return c->euid;
    case NR_getgid: return c->gid;
    case NR_getegid: return c->egid;
    case NR_getresuid: return put3(a, c->uid, c->euid, c->suid);
    case NR_getresgid: return put3(a, c->gid, c->egid, c->sgid);
    case NR_getgroups: return get_groups(c, (int)a[0], a[1]);
    case NR_setgroups: return set_groups(c, (int)a[0], a[1]);
    case NR_capget: return sys_capget(t, a[0], a[1]);
    case NR_capset: return sys_capset(t, a[0], a[1]);
    case NR_setgid: grp = 1; /* fall through */
    case NR_setuid: r = set_id(c, u[grp], (uint32_t)a[0]); break;
    case NR_setregid: grp = 1; /* fall through */
    case NR_setreuid: r = set_re_id(c, u[grp], (uint32_t)a[0], (uint32_t)a[1]); break;
    case NR_setresgid: grp = 1; /* fall through */
    case NR_setresuid: r = set_res_id(c, u[grp], (uint32_t)a[0], (uint32_t)a[1], (uint32_t)a[2]); break;
    case NR_setfsgid: grp = 1; /* fall through */
    case NR_setfsuid: r = set_fs_id(c, u[grp], (uint32_t)a[0]); break;
    default: return -LX_ENOSYS;
    }
    if (r < 0)
        return r;
    /* The checks above saw the credentials before the call; now the change. */
    if (grp) {
        c->gid = u[1][0];
        c->egid = u[1][1];
        c->sgid = u[1][2];
        c->fsgid = u[1][3];
    } else {
        c->uid = u[0][0];
        c->euid = u[0][1];
        c->suid = u[0][2];
        c->fsuid = u[0][3];
    }
    return r;
}
