/* SPDX-License-Identifier: MIT */
#pragma once
#include "kernel.h"

/* fs.c */
long do_openat(task *T, int dirfd, const char *path, int flags, uint32_t mode);
long sys_openat(task *T, int dirfd, uint64_t upath, int flags, uint32_t mode);
long sys_read(task *T, int fd, uint64_t buf, size_t len);
long sys_write(task *T, int fd, uint64_t buf, size_t len);
long sys_pread(task *T, int fd, uint64_t buf, size_t len, int64_t off);
long sys_pwrite(task *T, int fd, uint64_t buf, size_t len, int64_t off);
long sys_rwv(task *T, int fd, uint64_t uiov, int cnt, int write, int64_t off);
long sys_lseek(task *T, int fd, int64_t off, int whence);
long sys_fstat(task *T, int fd, uint64_t ust);
long sys_newfstatat(task *T, int dirfd, uint64_t upath, uint64_t ust, int flags);
long sys_statx(task *T, int dirfd, uint64_t upath, int flags, uint32_t mask, uint64_t ubuf);
long sys_readlinkat(task *T, int dirfd, uint64_t upath, uint64_t ubuf, int len);
long sys_faccessat(task *T, int dirfd, uint64_t upath, int mode, int flags);
long sys_getdents64(task *T, int fd, uint64_t ubuf, size_t len);
long sys_getcwd(task *T, uint64_t ubuf, size_t len);
long sys_chdir(task *T, uint64_t upath);
long sys_fchdir(task *T, int fd);
long sys_mkdirat(task *T, int dirfd, uint64_t upath, uint32_t mode);
long sys_mknodat(task *T, int dirfd, uint64_t upath, uint32_t mode, uint64_t dev);
long sys_unlinkat(task *T, int dirfd, uint64_t upath, int flags);
long sys_symlinkat(task *T, uint64_t utarget, int dirfd, uint64_t upath);
long sys_linkat(task *T, int odirfd, uint64_t uold, int ndirfd, uint64_t unew, int flags);
long sys_renameat2(task *T, int odirfd, uint64_t uold, int ndirfd, uint64_t unew, unsigned flags);
long sys_fchmodat(task *T, int dirfd, uint64_t upath, uint32_t mode, int flags);
long sys_fchownat(task *T, int dirfd, uint64_t upath, uint32_t uid, uint32_t gid, int flags);
long sys_fchmod(task *T, int fd, uint32_t mode);
long sys_fchown(task *T, int fd, uint32_t uid, uint32_t gid);
long sys_utimensat(task *T, int dirfd, uint64_t upath, uint64_t utimes, int flags);
long sys_ftruncate(task *T, int fd, int64_t len);
long sys_truncate(task *T, uint64_t upath, int64_t len);
long sys_statfs(task *T, uint64_t nr, const uint64_t a[6]);
/* fs.c: which file system a node is on (statfs type, mount id, a mount's root). */
void fs_where(vnode *n, uint64_t *magic, int *mnt_id, int *is_root);
long sys_dup(task *T, int fd);
long sys_dup3(task *T, int oldfd, int newfd, int flags);
long sys_fcntl(task *T, int fd, int cmd, uint64_t arg);
long sys_ioctl(task *T, int fd, unsigned long req, uint64_t arg);
long sys_close_range(task *T, unsigned first, unsigned last, unsigned flags);

/* pipe.c */
long sys_pipe2(task *T, uint64_t ufds, int flags);
long sys_eventfd2(task *T, unsigned initval, int flags);
long sys_timerfd_create(task *T, int clock, int flags);
long sys_timerfd_settime(task *T, int fd, int flags, uint64_t unew, uint64_t uold);
long sys_timerfd_gettime(task *T, int fd, uint64_t ucur);
long sys_epoll_create1(task *T, int flags);
long sys_epoll_ctl(task *T, int epfd, int op, int fd, uint64_t uev);
long sys_epoll_pwait(ao_thread *th, int epfd, uint64_t uev, int maxevents, int timeout_ms);
long sys_epoll_pwait2(ao_thread *th, int epfd, uint64_t uev, int maxevents, uint64_t uts);
long sys_ppoll(ao_thread *th, uint64_t ufds, unsigned nfds, uint64_t uts, int is_ms);
long sys_pselect6(ao_thread *th, int nfds, uint64_t r, uint64_t w, uint64_t e, uint64_t uts);

/* sock.c */
long sys_socket(task *T, int family, int type, int proto);
long sys_socketpair(task *T, int family, int type, int proto, uint64_t usv);
long sys_bind(task *T, int fd, uint64_t uaddr, uint32_t len);
long sys_listen(task *T, int fd, int backlog);
long sys_accept4(ao_thread *th, int fd, uint64_t uaddr, uint64_t ulen, int flags);
long sys_connect(ao_thread *th, int fd, uint64_t uaddr, uint32_t len);
long sys_getsockname(task *T, int fd, uint64_t uaddr, uint64_t ulen, int peer);
long sys_sendto(ao_thread *th, int fd, uint64_t ubuf, size_t len, int flags, uint64_t uaddr, uint32_t alen);
long sys_recvfrom(ao_thread *th, int fd, uint64_t ubuf, size_t len, int flags, uint64_t uaddr, uint64_t ualen);
long sys_setsockopt(task *T, int fd, int level, int name, uint64_t uval, uint32_t len);
long sys_getsockopt(task *T, int fd, int level, int name, uint64_t uval, uint64_t ulen);
long sys_shutdown(task *T, int fd, int how);
long sys_sendmsg(ao_thread *th, int fd, uint64_t umsg, int flags);
long sys_recvmsg(ao_thread *th, int fd, uint64_t umsg, int flags);
long sys_sendmmsg(ao_thread *th, int fd, uint64_t uvec, unsigned vlen, int flags);
long sys_recvmmsg(ao_thread *th, int fd, uint64_t uvec, unsigned vlen, int flags, uint64_t uts);
/* readv and writev on a socket (fs.c's sys_rwv): one sendmsg or recvmsg. */
long sock_rwv(task *T, int fd, uint64_t uiov, int cnt, int write);

/* proc.c */
int  k_new_tid(void);
long sys_exit(ao_thread *th, int code);
long sys_exit_group(ao_thread *th, int code);
long k_exit_group(ao_thread *th, int status);
long sys_clone(ao_thread *th, uint64_t flags, uint64_t newsp, uint64_t ptid, uint64_t tls, uint64_t ctid);
long sys_wait4(ao_thread *th, int pid, uint64_t ustatus, int options, uint64_t urusage);
long sys_waitid(ao_thread *th, int idtype, int id, uint64_t uinfo, int options, uint64_t urusage);
long sys_kill(ao_thread *th, int pid, int sig);
long sys_tgkill(ao_thread *th, int tgid, int tid, int sig);
long sys_tkill(ao_thread *th, int tid, int sig);
long sys_rt_sigaction(ao_thread *th, int sig, uint64_t uact, uint64_t uold, size_t sz);
long sys_rt_sigprocmask(ao_thread *th, int how, uint64_t uset, uint64_t uold, size_t sz);
long sys_futex(ao_thread *th, uint64_t uaddr, int op, uint32_t val, uint64_t utimeout, uint64_t uaddr2, uint32_t val3);
void k_check_fatal(ao_thread *th);

/* backend.h, for the files that need the arena's figures */
void be_arena_stats(size_t *total, size_t *used);
void be_random(void *buf, size_t len);
