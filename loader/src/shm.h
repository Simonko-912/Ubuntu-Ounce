/* SPDX-License-Identifier: MIT
 *
 * Shared memory objects (shm.c): what MAP_SHARED mappings show, in every
 * process at once. Shared anonymous memory, memfds, SysV segments (ipc.c)
 * and the page caches of files (rootfs.c, hostfs.c) are such objects.
 *
 * All Linux processes share one address space here, and the console gives
 * a page one alias at most (svcMapMemory locks its source, and the alias can
 * be neither reprotected nor aliased again), so one page cannot be seen at
 * two addresses at once. Instead every page of an object has one home: an
 * arena page the object owns, plain heap memory, the same in every process.
 * Every mapping of the object, in any process, shows each page at its home,
 * so the pages of one mapping are contiguous. No new SVC is needed, and a
 * futex in shared memory has the same address in every process.
 *
 *   - An object is a size, extents {offset, length, home} (holes read as
 *     zero), seals, a kind and a reference count: its vnode (a memfd), the
 *     SysV table, the file it caches, and each mapping hold one.
 *   - mm.c counts the mappings of each range of pages, and those that may
 *     write (F_SEAL_WRITE waits for none). A page some mapping shows never
 *     moves: guest pointers stay valid. A new mapping's pages must be
 *     contiguous: pages nothing maps move there (a copy), next to the ones
 *     a mapping shows, or all together into a new run of pages. write(),
 *     ftruncate and fallocate put new pages anywhere, so a growing file
 *     never fails for want of room next to its mapped pages (SQLite grows
 *     its WAL index one page at a time while the first part is mapped).
 *   - What cannot be done: a second view of mapped pages at another address
 *     (mirrored ring buffers, W^X double mappings, MAP_FIXED of mapped pages
 *     elsewhere, mremap with old_size 0): EINVAL or ENOMEM, and programs
 *     with a fallback take it. Protection is per mapping on Linux; here the
 *     pages stay read-write and only the system calls honour PROT_*. Stores
 *     past the end of a file land in zero pages (no SIGBUS: a fault would
 *     end the game). Nothing is paged in on demand: a mapping's pages are
 *     there from the start.
 *
 * A file's page cache has an owner (rootfs.c, hostfs.c), which reads into
 * it the pages a new mapping needs (a mapping of 4 KiB of a big file costs
 * 4 KiB), and is told when stores made through mappings may have changed
 * the file: msync, the last mapping that may write gone, a scan every 30 s
 * while such mappings exist, fsync, sync() and the quit. It looks only at
 * the pages writable mappings showed meanwhile (shm_take_wspan). rootfs
 * then has the file saved (persist.c) when its contents' hash changed;
 * hostfs writes the changed pages back to the card. The scan and the work
 * left for later run on one service thread (the flusher), started with the
 * first writable mapping of a file.
 *
 * The GPU's memory (VMA_GPU, gpu_nx.c) is mapped the same way, at one
 * address for everyone; mm.c treats both kinds alike wherever a system call
 * reads or writes guest memory (vma_direct).
 *
 * Locking: everything here runs with k_lock held. An owner's flush may let
 * it go while the card works (hostfs); its object stays referenced.
 */
#pragma once
#include "kernel.h"

typedef struct shmobj shmobj;

enum { SHM_ANON = 1, SHM_MEMFD = 2, SHM_SYSV = 3, SHM_FILE = 4 };

/* Linux's values that lx_abi.h does not have. */
#define LX_F_ADD_SEALS 1033
#define LX_F_GET_SEALS 1034
#define LX_F_SEAL_SEAL 0x1
#define LX_F_SEAL_SHRINK 0x2
#define LX_F_SEAL_GROW 0x4
#define LX_F_SEAL_WRITE 0x8
#define LX_F_SEAL_FUTURE_WRITE 0x10
#define LX_F_SEAL_EXEC 0x20
#define LX_MAP_SHARED_VALIDATE 0x03
#define LX_MAP_SYNC 0x80000
#define LX_MADV_REMOVE 9
#define LX_MREMAP_DONTUNMAP 4
#define LX_MS_ASYNC 1
#define LX_MS_INVALIDATE 2
#define LX_MS_SYNC 4
#define LX_FALLOC_FL_KEEP_SIZE 1
#define LX_FALLOC_FL_PUNCH_HOLE 2
/* clone() and unshare(): CLONE_NEWTIME, NEWNS, NEWCGROUP, NEWUTS, NEWIPC,
 * NEWUSER, NEWPID and NEWNET. */
#define LX_CLONE_NEW_ANY 0x7e020080ULL

/* ---- objects ---------------------------------------------------------------- */
shmobj *shm_new(int kind, const char *name);
void shm_get(shmobj *o);
void shm_put(shmobj *o);
long shm_pread(shmobj *o, void *buf, size_t len, uint64_t off);
long shm_pwrite(shmobj *o, const void *buf, size_t len, uint64_t off);
int  shm_truncate(shmobj *o, uint64_t len);
long shm_fallocate(shmobj *o, int mode, uint64_t off, uint64_t len);
/* Zeroes [off, off + len) (MADV_REMOVE, a punched hole): whole pages that
 * nothing maps go. */
void shm_zero(shmobj *o, uint64_t off, uint64_t len);
/* For a file's page cache that holds only part of its file: shm_update
 * writes into the pages o has (the file has the others: holes stay holes)
 * and grows the size to off + len; shm_fill gives the holes of [off, off +
 * len) zeroed pages, for the owner to read the file into. */
long shm_update(shmobj *o, const void *buf, size_t len, uint64_t off);
int  shm_fill(shmobj *o, uint64_t off, uint64_t len);
uint64_t shm_size(shmobj *o);
size_t   shm_bytes(shmobj *o);   /* of pages it holds */
size_t   shm_size_bytes(shmobj *o);   /* ...before its end, or kept by fallocate: st_blocks' */
uint32_t shm_seals(shmobj *o);
int      shm_kind(shmobj *o);
const char *shm_name(shmobj *o);
void shm_set_name(shmobj *o, const char *name);   /* (a file's page cache that outlives the file) */
/* /proc/PID/maps: device and inode (memfds and the like: 0:1, Linux's
 * shmem; a file's page cache: the file's). */
void shm_ident(shmobj *o, uint64_t *dev, uint64_t *ino);
void shm_set_ident(shmobj *o, uint64_t dev, uint64_t ino);
/* A 64-bit hash of the contents (the bytes up to its size), and of one page
 * (zeros where there is none); shm_hash_bytes is shm_hash's for len bytes
 * at p (a copy of the contents gives the same value). */
uint64_t shm_hash(shmobj *o);
uint64_t shm_page_hash(shmobj *o, uint64_t off);
uint64_t shm_hash_bytes(const void *p, size_t len);

/* ---- mappings (mm.c) ----------------------------------------------------------- */
/* Makes [off, off + len) present and contiguous; *base: where page off is.
 * Pages some mapping shows fix it; the others move (see above). */
int  shm_map_base(shmobj *o, uint64_t off, size_t len, uintptr_t *base);
/* [off, off + len) at addr: where its pages are already, or they move there
 * onto free arena pages; adopt: onto the caller's own pages at addr (the
 * anonymous memory MAP_FIXED replaces), which become the object's. Pages a
 * mapping shows never move: -LX_EINVAL then. */
int  shm_place(shmobj *o, uint64_t off, size_t len, uintptr_t addr, int adopt);
int  shm_mapped(shmobj *o, uint64_t off, size_t len);   /* does a mapping show a page of it? */
int  shm_nmaps(shmobj *o);                              /* mappings (pieces of them: Linux's VMAs) */
int  shm_nmaps_w(shmobj *o);                            /* ...that may write */
/* Mapping counts, per object range: n more (or fewer) mappings show [off,
 * off + len), nw of which may write. */
void shm_map_ref(shmobj *o, uint64_t off, size_t len, int n, int nw);
void shm_map_unref(shmobj *o, uint64_t off, size_t len, int n, int nw);
/* The span [*lo, *hi) of pages that mappings that may write showed since
 * the last call (*lo >= *hi: none): only there can stores through mappings
 * be. From then on it is what such mappings show now. */
void shm_take_wspan(shmobj *o, uint64_t *lo, uint64_t *hi);
/* For the GPU's import of host memory (VK_EXT_external_memory_host): while
 * an object is pinned its pages neither move nor go, as if a mapping showed
 * every one of them (make the range present first: shm_map_base). */
void shm_pin(shmobj *o, int on);
void *shm_page_addr(shmobj *o, uint64_t off);   /* where page off is now (NULL: a hole) */

/* ---- owners (a file's page cache, a SysV segment) -------------------------------- */
enum {
    SHM_FLUSH_ASYNC = 1,   /* msync(MS_ASYNC): when convenient */
    SHM_FLUSH_SYNC,        /* msync(MS_SYNC), fsync: done before the call returns */
    SHM_FLUSH_UNMAP,       /* the last mapping that may write went (or a last close) */
    SHM_FLUSH_SCAN,        /* the 30 s scan, while writable mappings exist */
    SHM_FLUSH_QUIT,        /* sync(), syncfs() and the final save */
};
typedef struct shm_owner_ops {
    /* Stores through mappings may have changed o (why: SHM_FLUSH_*). May
     * let k_lock go meanwhile. */
    void (*flush)(void *owner, shmobj *o, int why);
    /* No mapping shows o any more. k_lock is held throughout. */
    void (*unmapped)(void *owner, shmobj *o);
    /* The file's path now, for /proc/PID/maps (its length, or < 0). */
    int (*path)(void *owner, char *buf, size_t len);
    /* A mapping (maywrite: one that may write) is about to show [off, off +
     * len): the file's pages there that o does not hold yet are read in
     * (a page cache holds only what mappings needed). 0, or -LX_errno.
     * k_lock is held throughout. NULL: o holds every page already. */
    int (*load)(void *owner, shmobj *o, uint64_t off, size_t len, int maywrite);
} shm_owner_ops;
void shm_set_owner(shmobj *o, const shm_owner_ops *ops, void *owner);
void *shm_owner(shmobj *o);
int  shm_load(shmobj *o, uint64_t off, size_t len, int maywrite);   /* the owner's load, if any */
void shm_flush(shmobj *o, int why);   /* now: the owner's flush */
void shm_flush_later(shmobj *o);      /* soon, on the flusher thread */
void shm_flush_all(int why);          /* every file with stores to look at (sync(), the quit) */
/* /proc/PID/maps' name: "/memfd:NAME (deleted)", "/SYSV0000002a (deleted)",
 * "/dev/zero (deleted)", or the file's path. */
int  shm_path(shmobj *o, char *buf, size_t len);

/* The object behind an open file for MAP_SHARED: a memfd's, or the file's
 * page cache (made now: rootfs and /mnt/sd files). NULL: none. */
shmobj *shm_of_file(vnode *vn);
shmobj *shm_of_memfd(vnode *vn);   /* a memfd's only */
/* A regular file's page cache (rootfs.c, hostfs.c), made when make and
 * there is none, holding the pages mappings needed (the owner's load). */
shmobj *rootfs_pagecache(vnode *v, int make);
shmobj *hostfs_pagecache(vnode *v, int make);
int rootfs_is(vnode *v);

/* mm.c. fixed: 0, 1 MAP_FIXED, 2 MAP_FIXED_NOREPLACE. */
long mm_map_object(task *t, shmobj *o, uintptr_t addr, size_t len, int prot, int fixed, uint64_t off, int maywrite,
                   int sysv);
/* shmdt: *obj gets the segment's object (a reference) when one is found. */
long mm_unmap_sysv(mm *m, uintptr_t addr, shmobj **obj);
long mm_msync(mm *m, uintptr_t addr, size_t len, int flags);
long mm_mincore(mm *m, uintptr_t addr, size_t len, uint64_t uvec);

/* ---- system calls -------------------------------------------------------------- */
long sys_memfd_create(task *T, uint64_t uname, unsigned flags);
long shm_fcntl_seals(kfile *f, int cmd, uint64_t arg);   /* F_ADD_SEALS, F_GET_SEALS */
long sys_fallocate(task *T, int fd, int mode, int64_t off, int64_t len);   /* fs.c; memfds: shm_fallocate */
void shm_fsync(task *T, int fd);   /* fsync: stores through mappings of fd's file */
/* ipc.c: SysV shared memory. */
long sys_shmget(task *T, int32_t key, uint64_t size, int flags);
long sys_shmat(task *T, int id, uint64_t addr, int flags);
long sys_shmdt(task *T, uint64_t addr);
long sys_shmctl(task *T, int id, int cmd, uint64_t ubuf);
int  ipc_shm_text(char **out, size_t *len);   /* /proc/sysvipc/shm */
/* /proc/meminfo: Shmem (anonymous, memfd and SysV pages) and the pages of
 * file page caches. */
size_t shm_total_bytes(void);
size_t shm_file_bytes(void);
