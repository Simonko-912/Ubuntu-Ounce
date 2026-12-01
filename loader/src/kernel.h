/* SPDX-License-Identifier: MIT
 *
 * The loader's "kernel": Linux processes, threads, files and memory, kept
 * inside one Horizon process.
 *
 * Locking: one big lock (k_lock) is held while a system call runs and
 * released while it waits (kcond_wait). Guest code runs without it.
 */
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include "image.h"
#include "lx_abi.h"
#include "ao_ctx.h"
#include "ao_lock.h"

#define K_PATH_MAX 4096
#define K_MAX_FDS 1024
#define K_MAX_IMAGES 256
#define K_NRLIMITS 16       /* RLIMIT_CPU .. RLIMIT_RTTIME */

/* ---- logging ---------------------------------------------------------- */
void klog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern int k_trace;   /* 1: every system call is logged */

/* ---- the big lock and waiting ----------------------------------------- */
#ifdef AO_HOST
#include <pthread.h>
typedef pthread_cond_t kcond_t;
#else
#include <switch.h>
typedef CondVar kcond_t;
#endif
extern ao_lock_t k_lock;
void kcond_init(kcond_t *c);
/* Waits with k_lock held; timeout_ns < 0: none. Returns 0, or -1 on timeout. */
int  kcond_wait(kcond_t *c, int64_t timeout_ns);
void kcond_broadcast(kcond_t *c);

/* ---- vfs -------------------------------------------------------------- */
typedef struct vnode vnode;
typedef struct kfile kfile;

typedef struct {
    char name[256];
    uint64_t ino;
    uint8_t type; /* LX_DT_* */
} kdirent;

typedef struct vops {
    int  (*lookup)(vnode *dir, const char *name, vnode **out);
    int  (*readdir)(vnode *dir, uint64_t *cookie, kdirent *out); /* 0 entry, 1 end, <0 error */
    int  (*readlink)(vnode *n, char *buf, size_t len);           /* length, or <0 */
    long (*pread)(vnode *n, void *buf, size_t len, uint64_t off);
    long (*pwrite)(vnode *n, const void *buf, size_t len, uint64_t off);
    int  (*truncate)(vnode *n, uint64_t len);
    int  (*create)(vnode *dir, const char *name, uint32_t mode, const char *symlink, vnode **out);
    int  (*unlink)(vnode *dir, const char *name, int dir_wanted);
    int  (*rename)(vnode *odir, const char *oname, vnode *ndir, const char *nname);
    int  (*link)(vnode *dir, const char *name, vnode *target);
    void (*getattr)(vnode *n, lx_stat *st);
    int  (*setattr)(vnode *n, int what, uint32_t mode, uint32_t uid, uint32_t gid, const lx_timespec *times);
    int  (*open)(vnode *n, kfile *f);   /* devices: set f->ops */
    void (*release)(vnode *n);
    /* Optional, for file systems other than rootfs and synth (hostfs): the
     * directory above n (n itself for the file system's root, which vfs.c
     * then resolves through its mount table) and n's name in it. */
    vnode *(*parent)(vnode *n);
    const char *(*name)(vnode *n);
    /* Optional: a symlink that is a magic link (synth's /proc/<pid>/fd/N of
     * a socket), followed to the vnode that stands for its file. Else
     * -LX_ENOENT, and the link's text is followed. */
    int  (*follow)(vnode *n, vnode **out);
} vops;

/* Mounts root's file system on the directory mp (vfs.c). */
void vfs_mount(vnode *mp, vnode *root);

struct vnode {
    int refs;
    uint32_t mode;
    uint64_t ino;
    uint64_t dev;
    const vops *ops;
    void *priv;
    vnode *mounted;     /* a file system mounted on this directory */
};

enum { SETATTR_MODE = 1, SETATTR_OWNER = 2, SETATTR_TIMES = 4 };

vnode *vn_get(vnode *n);
void   vn_put(vnode *n);
void   vn_stat(vnode *n, lx_stat *st);

int  vfs_init(const char *image_path);
vnode *vfs_root(void);
/* Path lookup relative to dir (NULL: the process's cwd). follow: follow a
 * final symlink. Fills *out with a reference. */
struct task;
int  vfs_lookup(struct task *t, int dirfd, const char *path, int follow, vnode **out);
/* The parent directory and the last component of path. */
int  vfs_lookup_parent(struct task *t, int dirfd, const char *path, vnode **dir, char *name);
int  vfs_path_of(vnode *n, char *buf, size_t len);   /* best effort, for /proc */
int  vfs_readfile(vnode *n, uint8_t **data, size_t *size); /* whole file, malloc'd */

/* ---- files ------------------------------------------------------------ */
typedef struct fops {
    long (*read)(kfile *f, void *buf, size_t len);
    long (*write)(kfile *f, const void *buf, size_t len);
    long (*pread)(kfile *f, void *buf, size_t len, uint64_t off);
    long (*pwrite)(kfile *f, const void *buf, size_t len, uint64_t off);
    long (*ioctl)(kfile *f, unsigned long req, uint64_t arg);
    int  (*poll)(kfile *f);  /* LX_POLL* bits ready now */
    void (*close)(kfile *f);
    /* Optional: poll/select are about to sleep waiting for these events
     * on f (host sockets: the network watcher starts watching them). */
    void (*poll_arm)(kfile *f, int events);
    /* Optional, devices (/dev/fb0): the device's own memory for mmap at
     * file offset off: page-aligned host memory that stays valid while
     * the device exists (mm.c maps it as VMA_DEVICE and never frees it).
     * 0 and *addr, or -LX_errno. */
    long (*mmap)(kfile *f, uint64_t off, size_t len, int prot, uintptr_t *addr);
} fops;

/* kfile.flags: a socket (fstat says S_IFSOCK; F_GETFL hides it). */
#define K_O_SOCKET 0x40000000

struct kfile {
    int refs;
    int flags;          /* O_ACCMODE and status flags */
    uint64_t pos;
    vnode *vn;          /* NULL for pipes and sockets */
    const fops *ops;
    void *priv;
    uint64_t dir_cookie;
    char path[256];     /* for /proc/self/fd */
};

kfile *kfile_new(const fops *ops, int flags);
kfile *kfile_get(kfile *f);
void   kfile_put(kfile *f);
extern const fops vnode_fops;

typedef struct fdtable {
    int refs;
    kfile *fd[K_MAX_FDS];
    uint8_t cloexec[K_MAX_FDS];
} fdtable;

/* ---- memory ----------------------------------------------------------- */
enum { VMA_ANON = 1, VMA_IMAGE = 2, VMA_RESERVE = 3, VMA_DEVICE = 5 };

typedef struct vma {
    uintptr_t start, end;
    uint8_t prot;
    uint8_t kind;
    ao_image *img;     /* VMA_IMAGE */
    struct vma *next;
} vma;

typedef struct mm {
    vma *list;          /* sorted by start */
    uintptr_t brk;
    ao_image *interp;  /* ld.so, whose mmap calls place images */
    ao_image *images[K_MAX_IMAGES];
    int nimages;
    uint32_t gen;       /* fork snapshots: see mm.c */
    void *gpu;          /* gpu_nx.c: the GPU objects this program made (k_lock) */
} mm;

mm  *mm_new(void);
void mm_destroy(mm *m);
long mm_mmap(struct task *t, uintptr_t addr, size_t len, int prot, int flags, int fd, uint64_t off, int from_rtld);
long mm_munmap(mm *m, uintptr_t addr, size_t len);
long mm_mprotect(mm *m, uintptr_t addr, size_t len, int prot);
long mm_mremap(mm *m, uintptr_t old, size_t olen, size_t nlen, int flags);
long mm_madvise(mm *m, uintptr_t addr, size_t len, int advice);
uintptr_t mm_anon(mm *m, size_t len, int prot);   /* kernel use: stacks */
int  mm_add_image(mm *m, ao_image *img);
int  mm_insert_image(mm *m, ao_image *img, uintptr_t start, uintptr_t end);
ao_image *mm_image_at(mm *m, uint64_t addr);
int  mm_check(mm *m, uintptr_t addr, size_t len, int write);  /* 0 if accessible */
/* The mounts (fs.c's fs_where, synth.c's mountinfo): their ids. */
enum { K_MNT_ROOT = 21, K_MNT_PROC = 22, K_MNT_SYS = 23, K_MNT_DEV = 24, K_MNT_DEVPTS = 25, K_MNT_SD = 26 };
/* Address space for stub islands on each side of an image of span bytes
 * (image.c, mm.c), in whole units of align. */
size_t mm_island_slack(size_t span, size_t align);
/* The address space of img's stub islands, as VMAs (exec.c after mapping an
 * image in a reservation of its own). */
void mm_add_islands(mm *m, struct ao_image *img);
void mm_describe(mm *m, char *buf, size_t len);              /* /proc/self/maps */

/* Snapshot of writable memory, for fork without copy-on-write. NULL when
 * memory is short (nothing is left behind). mm_snapshot_free drops one that
 * no child ran with. */
typedef struct snapshot snapshot;
snapshot *mm_snapshot(mm *m, uintptr_t sp);
void mm_restore(mm *m, snapshot *s);
void mm_snapshot_free(mm *m, snapshot *s);

/* ---- credentials (cred.c, cred.h) ------------------------------------- */
#define K_NGROUPS 128
typedef struct kcred {
    uint32_t uid, euid, suid, fsuid;    /* real, effective, saved, file system */
    uint32_t gid, egid, sgid, fsgid;
    uint32_t ngroups;
    uint32_t groups[K_NGROUPS];         /* supplementary groups, sorted */
} kcred;
struct task;
/* getuid .. setgroups, capget and capset */
long sys_cred(struct task *t, uint64_t nr, const uint64_t a[6]);

/* ---- tasks and threads ------------------------------------------------ */
typedef struct task {
    int pid, ppid, pgid, sid;
    kcred cred;         /* who it runs as (cred.c); fork copies it */
    int state;          /* TASK_RUNNING, TASK_ZOMBIE, TASK_DEAD */
    int exit_status;    /* wait status */
    mm *mm;
    fdtable *fdt;
    vnode *cwd;
    uint32_t umask;
    lx_sigaction sigact[LX_NSIG + 1];
    uint64_t sigpending;
    struct task *parent;
    int nthreads;
    char comm[16];
    char exe[K_PATH_MAX];
    char *cmdline;      /* NUL-separated argv */
    size_t cmdline_len;
    uint64_t *auxv;     /* the auxv build_stack laid on its stack, copied
                         * (synth.c's /proc/<pid>/auxv; rustix reads it) */
    size_t auxv_len;
    /* fork without copy-on-write: the parent this child shares memory
     * with until it calls execve or exits */
    struct task *fork_parent;
    snapshot *fork_snap;
    uint32_t fork_hold;     /* the hold on the threads that share that memory (proc.c) */
    ao_regs fork_regs;
    uint64_t fork_stub;
    uint64_t fork_clear_tid;
    int fork_tid;
    int vfork;
    /* A thread a fork child started called exit_group (or a signal ended
     * it there): the thread the child runs on ends it with this status at
     * its next call (proc.c's k_exit_group). */
    int group_exiting;
    int group_status;
    /* TIOCNOTTY: it gave up its controlling terminal (synth.c's /dev/tty);
     * fork keeps this, setsid clears it. */
    int no_ctty;
    /* getrlimit/setrlimit: fork and execve keep them (sys.c). */
    lx_rlimit rlim[K_NRLIMITS];
    kcond_t wait_cv;    /* a child changed state */
    struct task *next;
    /* ksignal.c (k_lock). sigpending above is the process-directed set. */
    struct ksigq *sigq;     /* the siginfo of the process-directed signals */
    int nqueued;            /* siginfo queued for the process and its threads (RLIMIT_SIGPENDING) */
    int exit_signal;        /* what its parent gets when it ends: clone's CSIGNAL (fork: SIGCHLD) */
    int pdeath_signal;      /* PR_SET_PDEATHSIG: what it gets when its parent ends */
    int jc_stopped;         /* job control: stopped (by jc_sig) */
    int jc_sig;
    int jc_report;          /* a stop (1) or a continue (2) its parent has not been told of by wait */
    int init_killable;      /* pid 1: a forced signal with no handler made it killable (SIGNAL_UNKILLABLE gone) */
    uint64_t itreal_next, itreal_interval;   /* ITIMER_REAL: the deadline (monotonic ns; 0 off), the interval */
    struct ksigtimer *timers;   /* timer_create's */
    /* CPU time (ksignal.c): its ended threads', its reaped children's; and
     * ITIMER_VIRTUAL and ITIMER_PROF, on its CPU time (0 off) */
    uint64_t cpu_ns, cpu_children_ns;
    uint64_t itvirt_next, itvirt_interval, itprof_next, itprof_interval;
    uint64_t fork_cpu_at, fork_lent_at;   /* a fork child: its thread's CPU clock and cpu_lent at the fork */
    /* fork: the forking thread's own signal state (the thread runs the
     * child meanwhile), back when the child is done (proc.c's back_to_parent) */
    uint64_t fork_sigmask, fork_sig_pending;
    struct ksigq *fork_sig_queue;
    uint64_t fork_ss_sp, fork_ss_size;
    uint32_t fork_ss_flags;
    int fork_sud_mode;
    uint64_t fork_sud_selector, fork_sud_off, fork_sud_len;
    /* CLONE_PIDFD and CLONE_PARENT_SETTID of a fork: written to the parent's
     * memory once its own is back (a write before would be undone) */
    uint64_t fork_pidfd_at, fork_ptid_at;
    int fork_pidfd;
} task;

enum { TASK_RUNNING = 1, TASK_ZOMBIE = 2, TASK_DEAD = 3 };

extern task *k_tasks;
task *task_by_pid(int pid);
task *task_new(task *parent);
void  task_exit(task *t, int status);   /* the whole process */

/* The guest thread running on this host thread. */
ao_thread *k_current(void);
task *k_task(void);
/* A thread's name: its process's (task.comm) for the main thread, its own
 * (ao_thread.comm) for the others; k_set_thread_name sets the one it is
 * (PR_SET_NAME, /proc/PID/task/TID/comm). proc.c. */
const char *k_thread_name(const ao_thread *th);
void k_set_thread_name(ao_thread *th, const char *name, size_t len);

/* Starts a host thread that enters guest code with ctx->regs. */
int  k_thread_start(ao_thread *ctx, task *owner);
void k_thread_exit(ao_thread *ctx) __attribute__((noreturn));
/* Memory a process gives up (it ended, or called execve) while other
 * threads of it are live: those threads get it as their old_mm, end when
 * they next come to the loader instead of going back to that code
 * (k_thread_leave), and the last of them frees it. With no other thread it
 * goes at once. self: the thread giving it up (NULL: none). */
void k_retire_mm(mm *m, task *t, ao_thread *self);
void k_thread_leave(ao_thread *ctx) __attribute__((noreturn));
/* What k_retire_mm still keeps, freed (the quit, when no thread runs). */
void k_retired_free_all(void);
/* Is th the thread the fork child t runs on, its parent's (not one t
 * started)? Only that one can end t or run execve for it (proc.c). */
int  k_on_parents_thread(const ao_thread *th, const task *t);
/* execve in a fork child (exec.c), past its point of no return: the child's
 * own threads stop (the id is for the next step), then the new program gets
 * a host thread of its own and th goes back to the parent. */
uint32_t k_fork_child_stop(ao_thread *th);
void k_fork_child_detach(ao_thread *th, mm *nm, const ao_regs *regs, uint32_t stop);
/* Platform: a thread a fork's hold paused in its own code whose process left
 * that memory meanwhile: it stays paused for good, off k_live (the console;
 * the PC never pauses one). k_lock held. */
void kplat_abandon(ao_thread *th);
/* A fork child runs in its parent's memory on the forking thread, and the
 * parent's snapshot is copied back when it is done: every other thread in
 * that memory is held meanwhile (proc.c). A held thread waits here (k_lock
 * held) wherever it comes to the loader: ao_dispatch, kcond_wait, and
 * after any other wait without k_lock (the PC's console read). It ends
 * here on k_frozen; on SIGKILL too when between_calls (it holds nothing of
 * a call: ao_dispatch's start and end, the PC's signal) and another
 * thread of its process is left to end the process. */
void k_fork_park(ao_thread *th, int between_calls);
/* The PC: the same from the hold's signal, which stopped th in its own code
 * (kplat_host.c); k_lock not held. */
void k_fork_park_signal(ao_thread *th);
/* Platform: a held thread th running its own code (in_call clear) is
 * stopped, or asked to stop: 1 once it is still (the console pauses it:
 * fork_paused), 0 when it is not yet (the PC sends the signal; it parks in
 * the handler), -1 when no more threads can be paused at once (the fork
 * fails with EAGAIN). kplat_unhold lets a paused one go on. k_lock held. */
int  kplat_hold(ao_thread *th);
void kplat_unhold(ao_thread *th);
/* A context with its host stack; NULL when memory is short. One that never
 * started (k_thread_start failed) goes back with k_thread_free. */
ao_thread *k_thread_alloc(void);
void k_thread_free(ao_thread *ctx);

/* ---- signals (ksignal.c; pidfd.c) ------------------------------------- */
struct ksigq;
/* What a call that returned ERESTART_RESTARTBLOCK goes on with when no
 * handler runs (ao_thread.restart_kind, restart_deadline). */
enum { K_RESTART_NONE, K_RESTART_SLEEP, K_RESTART_FUTEX };
/* Sends sig to process target, or to its thread to (NULL: whichever of its
 * threads takes it, as Linux's complete_signal chooses), from th (NULL: the
 * kernel itself, the terminal's Ctrl-C, a timer), with info (NULL: SI_USER
 * from th's process, SI_TKILL with to, SI_KERNEL from the kernel). The
 * permission checks, the default actions and the queues of Linux's
 * send_signal. 0 or -errno. */
long k_send_signal(ao_thread *th, task *target, ao_thread *to, int sig, const lx_siginfo *info);
/* A signal the kernel raises for the calling thread's doing (SIGPIPE from a
 * write nobody will read), directed at that thread when it is target's. */
void k_raise(task *target, int sig);
/* A terminal's signal to t (k_signal_pgrp): from the kernel (SI_KERNEL),
 * which pid 1's rule tells from the other kernel signals. */
long k_signal_from_terminal(task *t, int sig);
long k_signal_pgrp(int pgrp, int sig);   /* proc.c: a terminal's signal to its group */
/* Does a signal end th's wait now (1)? One it would take: a handler to run,
 * or the end of its process. The wait returns ERESTARTSYS (or the code the
 * call has for it), and the delivery that follows decides between EINTR
 * and a restart, as Linux does. */
int  k_signal_interrupts(ao_thread *th);
/* At the end of every call (syscall: the call was nr; r its result) and of
 * an asynchronous entry (syscall 0): runs what the pending signals ask: a
 * handler's frame, a stop, the end of the process. 1: the call is to run
 * again at once (a restart with no handler run). */
int  k_signal_deliver(ao_thread *th, int syscall, long r);
/* The signal calls (rt_sigreturn, sigaltstack, the timers, ...): *handled
 * says whether nr was one. */
long k_sys_signal(ao_thread *th, uint64_t nr, const uint64_t a[6], int *handled);
const char *k_signal_syscall_name(uint64_t nr);   /* names for the log, or NULL */
void k_signal_init(void);
void k_signal_exec(ao_thread *th);          /* execve: handlers to SIG_DFL, the altstack and timers go */
void k_signal_task_exit(task *t);           /* the process ended: its children's PR_SET_PDEATHSIG, orphaned groups */
void k_signal_thread_free(ao_thread *th);   /* a thread is gone: its own pending signals with it */
void k_signal_thread_gone(ao_thread *th);   /* k_live_del: that, and its CPU time to its process */
void k_signal_reaped(task *parent, task *c);   /* wait reaped c: its CPU time to its parent's children */
void k_child_rusage(task *c, lx_rusage *ru);   /* wait4's and waitid's rusage of c: its CPU time and its children's */
void k_signal_fork(ao_thread *th, task *c);        /* fork: c is to run on th (its CPU time from here is c's) */
void k_signal_fork_end(ao_thread *th, task *c);    /* the fork child c gives th back: c gets what it used of it */
/* /proc's figures: a process's CPU time and its reaped children's, in
 * clock ticks (100 a second). */
void k_task_times(task *t, uint64_t *self_ticks, uint64_t *children_ticks);
/* A guest thread's CPU time so far, in ns (kplat_*.c): its platform
 * thread's. UINT64_MAX when the platform cannot tell. */
uint64_t kplat_thread_cpu_ns(ao_thread *th);
void k_signal_discard(task *t, int sig);    /* sig is ignored now: what is pending of it goes, queued too */
void k_signal_blocked(ao_thread *th, uint64_t newly);   /* th blocks newly now: another thread takes them */
void k_inject_entry(ao_thread *th);         /* ao_dispatch: a thread came in through an injected branch */
int  k_signal_sud(ao_thread *th);           /* ao_dispatch: Syscall User Dispatch turned the call into SIGSYS (1) */
void k_sig_wake(ao_thread *th);             /* wakes th from its wait (kcond, futex, poll) */
void k_jc_park(ao_thread *th);              /* parks th while its process is stopped */
void k_signal_child(task *c, int code, int status);   /* c changed state: SIGCHLD and its parent's waits */
/* brk (SIGTRAP), hlt, hvc, smc (SIGILL) at pc: its handler, or its default
 * action; pc 0: its address is not known (a trap that shares a stub), and
 * the process ends by sig. */
void k_signal_trap(ao_thread *th, uint64_t pc, int sig);
int  k_pgrp_orphaned(int pgrp);
/* ppoll, pselect6, epoll_pwait: the mask for the wait (sigsuspend's way);
 * the old one comes back as the call returns, or after the handler when it
 * returns keep (-ERESTARTNOHAND, -EINTR). 0 or -errno. */
long k_sig_wait_mask(ao_thread *th, uint64_t umask, size_t sz, long keep);
/* A terminal's job control (tty_tcp.c, pty.c). For a terminal whose
 * session is sid and foreground group fg, used by the caller now: 0 to go
 * on, or what the call returns (a background reader or writer of its
 * controlling terminal is stopped: -ERESTARTSYS; -EIO when it cannot be).
 * sig: LX_SIGTTIN (reads) or LX_SIGTTOU (writes with TOSTOP, and the calls
 * that change the terminal). */
long k_tty_job_check(int sid, int fg, int sig);
/* TIOCSPGRP's rules: pg must be a group of the caller's session, which must
 * be the terminal's. 0 or -errno. */
long k_tty_check_pgrp(int sid, int pg);
/* A terminal hung up: SIGHUP, then SIGCONT, to its foreground group. */
void k_tty_hangup(int fg);
/* The session whose controlling terminal the console is: pid 1's here
 * (ksignal.c's weak default; synth.c's controlling-terminal model, where it
 * has one, decides instead). */
int  k_console_sid(void);
/* proc.c: after a call of a thread started on a stack of its own, what is
 * below its sp goes back as it was (Go's runtime·clone keeps data there). */
void k_fresh_stack(ao_thread *th);
/* proc.c: the holds, for asynchronous delivery as for fork. */
long k_hold_mm(mm *m, ao_thread *except, uint32_t *idp, ao_thread *target);
void k_hold_release(uint32_t id);
void k_hold_release_one(ao_thread *th);
void k_fork_wake(void);
void k_jc_unhold(task *t);
int  k_futex_wake_counted(uint32_t *p, int n);
/* pidfd.c */
long k_sys_pidfd(ao_thread *th, uint64_t nr, const uint64_t a[6], int *handled);
int  k_pidfd_new(task *self, int pid, int flags);   /* a pidfd for process pid in self's table: fd or -errno */
int  k_pidfd_pid(task *self, int fd, int *nonblock);   /* waitid(P_PIDFD): its pid, or -errno */

/* ---- ktrace.c: the flight recorder, the live threads, host stacks ------- */
#define K_HOST_STACK (512u << 10)   /* a guest thread's stack for its system calls */
#define K_GUARD      (16u << 10)    /* below it: a pattern the dispatcher checks */
extern ao_thread *k_live;          /* every started guest thread (k_lock) */
extern volatile int k_frozen;       /* quit: a guest thread that comes back ends */
void k_live_add(ao_thread *t);
void k_live_del(ao_thread *t);
void k_host_stack_init(ao_thread *t);
void k_host_stack_check(ao_thread *t);
uint64_t kt_enter(ao_thread *t, uint64_t nr, const uint64_t *x);
void kt_leave(uint64_t seq, long r);
/* The recorder as text (oldest call first, then every live thread), with
 * k_lock held (or in a crash). Returns the length (at most cap - 1). */
size_t kt_text(char *buf, size_t cap);
/* The same in two steps: kt_copy with k_lock held (a memcpy), then the text
 * without it (the same thread: one copy is kept). */
void kt_copy(void);
size_t kt_copy_text(char *buf, size_t cap);
uint64_t kt_count(void);            /* calls recorded so far */
/* Logs every process still running and what each of its threads does. */
void k_report_stuck(void);
/* A wait inside a system call may end with a fatal signal or a gone task. */
int k_should_die(const task *t);
/* The signal that will end t at its next system call (k_check_fatal), or 0. */
int k_fatal_pending(const task *t);

/* exec */
long k_execve(ao_thread *th, const char *path, char *const argv[], char *const envp[]);
int  k_spawn_init(const char *path, char *const argv[], char *const envp[], fdtable *fdt);
extern int k_init_exit;     /* set when pid 1 is gone: its wait status */
extern int k_init_done;
extern kcond_t k_init_cv;
extern task *k_init_task;   /* pid 1, started again by the console when it exits */
int  k_kill_all(void);      /* SIGKILL to every process; how many were running */
int  k_running_tasks(void);

/* system calls */
long k_syscall(ao_thread *th, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
               uint64_t a5);
const char *k_syscall_name(uint64_t nr);

/* files */
fdtable *fdt_new(void);
fdtable *fdt_copy(fdtable *f);
void fdt_put(fdtable *f);
int  fd_install(task *t, kfile *f, int min, int cloexec);
kfile *fd_get(task *t, int fd);   /* a reference, or NULL */
long sys_close(task *t, int fd);
void fdt_close_cloexec(fdtable *f);

/* the console (platform) */
kfile *tty_open_console(void);
long tty_console_ioctl(kfile *f, unsigned long req, uint64_t arg);

/* The controlling terminal (synth.c's /dev/tty). The console is the one of
 * pid 1's session (k_console_sid: the shell the loader started, and what it
 * runs), or of the session whose leader took it with TIOCSCTTY (login's);
 * a pty is a session's once its leader made it so (pty.c). */
int  k_console_sid(void);
/* TIOCNOTTY on t's controlling terminal, whose foreground group is fg (0:
 * unknown): t has none from now on, and when it leads its session nobody
 * in the session has, fg getting SIGHUP and SIGCONT, as on Linux. */
void k_tty_give_up(task *t, int fg);
long k_signal_pgrp(int pgrp, int sig);   /* proc.c: the terminal's signals */
/* The console files' TIOCNOTTY (tty_tcp.c, kplat_host.c): 0, or -ENOTTY
 * when the console is not the caller's controlling terminal. */
long k_console_notty(int fg);
/* The console files' TIOCSCTTY: a session leader takes the console for its
 * session (login's child, after setsid); 0, or -EPERM. */
long k_console_sctty(void);
/* pty.c: /dev/tty for session sid: f becomes a new slave file of the pty
 * that is the session's terminal (1), there is none (0), or it hung up
 * (-ENXIO). pty_of_session: is there one? */
int  pty_open_ctty(kfile *f, int sid);
int  pty_of_session(int sid);

/* waiting for files (pipe.c): every poll, select and blocking socket call
 * sleeps on one condition, which any change of a waitable file wakes. */
void k_poll_init(void);
void k_poll_wake(void);
/* Sleeps (k_lock released) until k_poll_wake or timeout_ns (< 0: none);
 * returns -1 on timeout. */
int  k_poll_sleep(int64_t timeout_ns);

/* ---- network (sock.c) ------------------------------------------------- */
/* After vfs_init: the network model's first reading (netif.c: the platform's
 * kplat_net_read), and /etc/resolv.conf, /proc/net and /sys/class/net from
 * it. */
void net_init(void);

/* The platform's BSD sockets (kplat_host.c: the PC's own; kplat_nx.c:
 * bsd:u). They speak Linux's values (lx_abi.h): addresses, levels, option
 * names, flags and errno; results are a value or -LX_errno. A host socket
 * is always non-blocking: sock.c does the waiting, with k_lock released. */
int  hsock_socket(int family, int type, int proto);
void hsock_close(int h);
int  hsock_bind(int h, const void *addr, uint32_t len);
int  hsock_connect(int h, const void *addr, uint32_t len);
int  hsock_listen(int h, int backlog);
int  hsock_accept(int h, void *addr, uint32_t *len);     /* the new socket is non-blocking */
long hsock_sendto(int h, const void *buf, size_t len, int flags, const void *addr, uint32_t alen);
long hsock_recvfrom(int h, void *buf, size_t len, int flags, void *addr, uint32_t *alen);
int  hsock_setsockopt(int h, int level, int name, const void *val, uint32_t len);
int  hsock_getsockopt(int h, int level, int name, void *val, uint32_t *len);
int  hsock_name(int h, int peer, void *addr, uint32_t *len);
int  hsock_shutdown(int h, int how);
int  hsock_poll(int h);                 /* LX_POLL* ready now (no waiting) */
int  hsock_nread(int h);                /* bytes waiting to be read, or -errno */

/* The network watcher's wait: sleeps (without k_lock) until one of the n
 * sockets has one of its events, hsock_kick is called, or timeout_ms
 * passes; fills revents (LX_POLL*), returns how many are ready. */
typedef struct {
    int h;
    int events, revents;
} hsock_pollfd;
int  hsock_wait(hsock_pollfd *fds, int n, int timeout_ms);
void hsock_kick(void);
/* A host thread for the kernel's own services. */
void kplat_service_thread(void (*fn)(void *), void *arg);

/* guest memory access, checked */
int  copy_from_user(void *dst, uint64_t src, size_t len);
int  copy_to_user(uint64_t dst, const void *src, size_t len);
int  strncpy_from_user(char *dst, uint64_t src, size_t len);   /* length, or -EFAULT / -ENAMETOOLONG */

/* platform */
uint64_t k_now_ns(void);
uint64_t k_realtime_ns(void);
int  k_futex_wait(uint32_t *addr, uint32_t val, int64_t timeout_ns);   /* 0, -EAGAIN, -ETIMEDOUT */
int  k_futex_wake(uint32_t *addr, int n);
void k_yield(void);
