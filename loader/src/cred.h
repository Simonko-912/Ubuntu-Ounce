/* SPDX-License-Identifier: MIT
 *
 * Users and groups (cred.c): who a process runs as (task.cred, kernel.h)
 * and Linux's permission checks on files (DAC).
 *
 * Capabilities follow the ids, as for a Linux process that never calls
 * capset: an effective uid of 0 has them all (CAP_SETUID, CAP_SETGID,
 * CAP_KILL, ...), and for files a file system uid of 0 does
 * (CAP_DAC_OVERRIDE, CAP_DAC_READ_SEARCH, CAP_FOWNER, CAP_CHOWN,
 * CAP_FSETID). The file system ids follow the effective ones unless
 * setfsuid/setfsgid change them.
 *
 * A NULL kcred is the kernel itself: it may do anything.
 */
#pragma once
#include "kernel.h"

/* What k_permission checks: Linux's MAY_* (and access()'s X_OK, W_OK, R_OK). */
#define K_MAY_EXEC 1
#define K_MAY_WRITE 2
#define K_MAY_READ 4

#ifndef LX_S_ISUID
#define LX_S_ISUID 04000
#define LX_S_ISGID 02000
#define LX_S_ISVTX 01000
#endif

static inline int cred_capable(const kcred *c) { return !c || c->euid == 0; }
static inline int cred_fs_capable(const kcred *c) { return !c || c->fsuid == 0; }
/* The file system gid, or one of the supplementary groups. */
int cred_in_group(const kcred *c, uint32_t gid);

/* The check for a node with this mode and owner: 0 or -LX_EACCES. Root
 * passes, except that executing a file needs at least one x bit. */
int cred_check(const kcred *c, uint32_t mode, uint32_t uid, uint32_t gid, int mask);
/* The same for a vnode (its owner comes from getattr only when needed). */
int k_permission(const kcred *c, vnode *n, int mask);

/* Search permission on a directory: cheap when every class may search. */
static inline int k_may_search(const kcred *c, vnode *dir)
{
    if (!c || c->fsuid == 0 || (dir->mode & 0111) == 0111)
        return 0;
    return k_permission(c, dir, K_MAY_EXEC);
}

/* The owner of n, or CAP_FOWNER (chmod, explicit times). */
int k_owner_or_capable(const kcred *c, vnode *n);

/* May c add name to dir? Search and write permission; EEXIST first when the
 * name exists and dir may be searched, as on Linux. */
int k_may_create(const kcred *c, vnode *dir, const char *name);
/* May c remove (or rename away) victim from dir? Search and write
 * permission on dir (-LX_EACCES), and in a sticky directory (/tmp) only
 * the owner of victim or of dir (-LX_EPERM). */
int k_may_delete(const kcred *c, vnode *dir, vnode *victim);

/* Creates name in dir as t (NULL: the kernel, as root): the permission
 * check, then the node with mode (its type and permissions, umask already
 * applied), owned by t's file system uid and gid, or by dir's group when
 * dir is setgid (a new directory inherits the setgid bit then). *out (if
 * out) holds a reference to the new node. */
int k_create(task *t, vnode *dir, const char *name, uint32_t mode, const char *symlink, vnode **out);

/* Path lookup that checks search permission with c instead of t's own
 * credentials (faccessat uses the real ids). vfs.c. */
int vfs_lookup_cred(task *t, const kcred *c, int dirfd, const char *path, int follow, vnode **out);
/* Is n on /dev, /proc or /sys? vfs.c. */
int vfs_is_synth(vnode *n);
