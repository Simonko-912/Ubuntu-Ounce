/* SPDX-License-Identifier: MIT
 *
 * The system call dispatcher, and the calls that need nothing else.
 */
#include "kernel.h"
#include "syscalls.h"
#include "shm.h"
#include "backend.h"
#include "hooks.h"
#include "ao_gpu_abi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

ao_lock_t k_lock;
int k_trace;
/* System calls made so far (fbdev.c: has anything been drawn this frame?). */
volatile uint64_t k_syscall_count;

static const char *g_hostname = "ubuntu";

/* ---- guest memory ------------------------------------------------------ */

int copy_from_user(void *dst, uint64_t src, size_t len)
{
    task *t = k_task();
    if (!t || !t->mm || mm_check(t->mm, src, len, 0))
        return -LX_EFAULT;
    memcpy(dst, (const void *)(uintptr_t)src, len);
    return 0;
}

int copy_to_user(uint64_t dst, const void *src, size_t len)
{
    task *t = k_task();
    if (!t || !t->mm || mm_check(t->mm, dst, len, 1))
        return -LX_EFAULT;
    memcpy((void *)(uintptr_t)dst, src, len);
    return 0;
}

int strncpy_from_user(char *dst, uint64_t src, size_t len)
{
    task *t = k_task();
    if (!src)
        return -LX_EFAULT;
    for (size_t i = 0; i < len; i++) {
        /* Check page by page; a string may end just before unmapped memory. */
        if ((i == 0 || ((src + i) & 0xfff) == 0) && mm_check(t->mm, src + i, 1, 0))
            return -LX_EFAULT;
        dst[i] = ((const char *)(uintptr_t)src)[i];
        if (!dst[i])
            return (int)i;
    }
    return -LX_ENAMETOOLONG;
}

/* argv / envp: an array of string pointers, copied into one allocation. */
static char **copy_strv(uint64_t uv, int *err)
{
    *err = 0;
    if (!uv) {
        char **v = calloc(1, sizeof(char *));
        return v;
    }
    size_t n = 0, cap = 16, bytes = 0;
    char **v = malloc(cap * sizeof(char *));
    for (;; n++) {
        uint64_t p;
        if (copy_from_user(&p, uv + n * 8, 8)) {
            *err = -LX_EFAULT;
            break;
        }
        if (n + 1 >= cap) {
            cap *= 2;
            v = realloc(v, cap * sizeof(char *));
        }
        if (!p) {
            v[n] = NULL;
            return v;
        }
        char buf[K_PATH_MAX * 8];
        int l = strncpy_from_user(buf, p, sizeof(buf));
        if (l < 0) {
            *err = l == -LX_ENAMETOOLONG ? -LX_E2BIG : l;
            break;
        }
        bytes += (size_t)l + 1;
        if (bytes > (2u << 20)) {
            *err = -LX_E2BIG;
            break;
        }
        v[n] = strdup(buf);
    }
    for (size_t i = 0; i < n; i++)
        free(v[i]);
    free(v);
    return NULL;
}

static void free_strv(char **v)
{
    for (size_t i = 0; v && v[i]; i++)
        free(v[i]);
    free(v);
}

/* ---- calls ------------------------------------------------------------- */

static long sys_execve(ao_thread *th, uint64_t upath, uint64_t uargv, uint64_t uenvp)
{
    char path[K_PATH_MAX];
    int r = strncpy_from_user(path, upath, sizeof(path));
    if (r < 0)
        return r;
    int err;
    char **argv = copy_strv(uargv, &err);
    if (!argv)
        return err;
    char **envp = copy_strv(uenvp, &err);
    if (!envp) {
        free_strv(argv);
        return err;
    }
    int was_fork_child = th->task->fork_parent != NULL;
    long rc = k_execve(th, path, argv, envp);
    free_strv(argv);
    free_strv(envp);
    if (rc == 0 && was_fork_child)
        return (long)th->regs.x[0];   /* this thread is the parent again (proc.c) */
    return rc;
}

static long sys_uname(uint64_t ubuf)
{
    lx_utsname u;
    memset(&u, 0, sizeof(u));
    strcpy(u.sysname, "Linux");
    snprintf(u.nodename, sizeof(u.nodename), "%s", g_hostname);
    strcpy(u.release, "6.12.0-ubuntu-ounce");
    strcpy(u.version, "#1 SMP PREEMPT ubuntu-ounce loader on Horizon");
    strcpy(u.machine, "aarch64");
    strcpy(u.domainname, "(none)");
    return copy_to_user(ubuf, &u, sizeof(u)) ? -LX_EFAULT : 0;
}

static long sys_clock_gettime(int clk, uint64_t uts)
{
    uint64_t ns;
    switch (clk) {
    case LX_CLOCK_REALTIME:
    case LX_CLOCK_REALTIME_COARSE:
        ns = k_realtime_ns();
        break;
    case LX_CLOCK_MONOTONIC:
    case LX_CLOCK_MONOTONIC_RAW:
    case LX_CLOCK_MONOTONIC_COARSE:
    case LX_CLOCK_BOOTTIME:
    case LX_CLOCK_PROCESS_CPUTIME_ID:
    case LX_CLOCK_THREAD_CPUTIME_ID:
        ns = k_now_ns();
        break;
    default:
        if (clk < 0)   /* per-process and per-thread CPU clocks */
            ns = k_now_ns();
        else
            return -LX_EINVAL;
    }
    lx_timespec ts = {(int64_t)(ns / 1000000000ULL), (int64_t)(ns % 1000000000ULL)};
    return copy_to_user(uts, &ts, sizeof(ts)) ? -LX_EFAULT : 0;
}

/* Sleeps ns. A signal for the thread ends the sleep with
 * ERESTART_RESTARTBLOCK: EINTR with the time left in rem after a handler,
 * or (no handler ran) the same sleep again, to the same end (ksignal.c). */
static long sleep_ns(ao_thread *th, int64_t ns, uint64_t urem)
{
    int again = th->restart_kind == K_RESTART_SLEEP;
    th->restart_kind = K_RESTART_NONE;
    if (ns <= 0 && !again)
        return 0;
    static kcond_t never;
    static int init;
    if (!init) {
        kcond_init(&never);
        init = 1;
    }
    uint64_t end = again ? th->restart_deadline : k_now_ns() + (uint64_t)ns;
    while (k_now_ns() < end) {
        if (k_signal_interrupts(th)) {
            th->restart_kind = K_RESTART_SLEEP;
            th->restart_deadline = end;
            th->restart_rem = urem;
            return -LX_ERESTART_RESTARTBLOCK;
        }
        uint64_t left = end - k_now_ns();
        kcond_wait(&never, left > 100000000 ? 100000000 : (int64_t)left);
    }
    return 0;
}

static long sys_nanosleep(ao_thread *th, uint64_t ureq, uint64_t urem)
{
    lx_timespec ts;
    if (copy_from_user(&ts, ureq, sizeof(ts)))
        return -LX_EFAULT;
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
        return -LX_EINVAL;
    return sleep_ns(th, ts.tv_sec * 1000000000LL + ts.tv_nsec, urem);
}

static long sys_clock_nanosleep(ao_thread *th, int clk, int flags, uint64_t ureq, uint64_t urem)
{
    lx_timespec ts;
    if (copy_from_user(&ts, ureq, sizeof(ts)))
        return -LX_EFAULT;
    int64_t ns = ts.tv_sec * 1000000000LL + ts.tv_nsec;
    if (!(flags & LX_TIMER_ABSTIME))
        return sleep_ns(th, ns, urem);
    /* An absolute sleep has no time left to tell: it is made again with
     * the same end after a handler too (ERESTARTNOHAND). */
    ns -= (int64_t)(clk == LX_CLOCK_REALTIME ? k_realtime_ns() : k_now_ns());
    long r = sleep_ns(th, ns, 0);
    return r == -LX_ERESTART_RESTARTBLOCK ? -LX_ERESTARTNOHAND : r;
}

/* Resource limits (getrlimit, setrlimit, prlimit64), kept per process
 * (task.rlim): fork copies them, execve keeps them (proc.c), as on Linux.
 * Two are enforced: RLIMIT_NOFILE (fs.c's descriptors) and RLIMIT_STACK,
 * the main thread's stack (exec.c). glibc also makes every thread's stack
 * RLIMIT_STACK big, and the loader commits a stack whole: 'ulimit -s 1024'
 * before a Qt program saves 7 MiB a thread. The others are kept and given
 * back. Another process's: the caller's real ids must be all of its ids,
 * or the caller root (CAP_SYS_RESOURCE), as on Linux. */
static long sys_prlimit(task *self, int pid, int res, uint64_t unew, uint64_t uold)
{
    if (res < 0 || res >= K_NRLIMITS)
        return -LX_EINVAL;
    task *t = pid ? task_by_pid(pid) : self;
    if (!t || t->state != TASK_RUNNING)
        return -LX_ESRCH;
    const kcred *c = &self->cred, *tc = &t->cred;
    if (t != self && c->euid != 0 &&
        !(c->uid == tc->uid && c->uid == tc->euid && c->uid == tc->suid && c->gid == tc->gid &&
          c->gid == tc->egid && c->gid == tc->sgid))
        return -LX_EPERM;
    lx_rlimit old = t->rlim[res];
    if (unew) {
        lx_rlimit n;
        if (copy_from_user(&n, unew, sizeof(n)))
            return -LX_EFAULT;
        if (n.rlim_cur > n.rlim_max)
            return -LX_EINVAL;
        if (res == 7 /* RLIMIT_NOFILE */ && n.rlim_max > K_MAX_FDS)
            return -LX_EPERM;   /* above the most there can be (Linux's nr_open) */
        if (n.rlim_max > old.rlim_max && c->euid != 0)
            return -LX_EPERM;
        t->rlim[res] = n;
    }
    if (uold && copy_to_user(uold, &old, sizeof(old)))
        return -LX_EFAULT;
    return 0;
}

static long sys_sysinfo(uint64_t ubuf)
{
    lx_sysinfo s;
    memset(&s, 0, sizeof(s));
    size_t total, used;
    be_arena_stats(&total, &used);
    s.uptime = (int64_t)(k_now_ns() / 1000000000ULL);
    s.totalram = total;
    s.freeram = total - used;
    int n = 0;
    for (task *t = k_tasks; t; t = t->next)
        n += t->state == TASK_RUNNING;
    s.procs = (uint16_t)n;
    s.mem_unit = 1;
    return copy_to_user(ubuf, &s, sizeof(s)) ? -LX_EFAULT : 0;
}

static long sys_getrandom(uint64_t ubuf, size_t len)
{
    if (len > (32u << 20))
        len = 32u << 20;
    if (mm_check(k_task()->mm, ubuf, len, 1))
        return -LX_EFAULT;
    be_random((void *)(uintptr_t)ubuf, len);
    return (long)len;
}

static long sys_prctl(int op, uint64_t a, uint64_t len)
{
    switch (op) {
    case 15: { /* PR_SET_NAME: the calling thread's name (proc.c) */
        char n[16];
        int r = strncpy_from_user(n, a, sizeof(n));
        if (r == -LX_ENAMETOOLONG)
            n[15] = 0;
        else if (r < 0)
            return r;
        k_set_thread_name(k_current(), n, strlen(n));
        return 0;
    }
    case 16: { /* PR_GET_NAME */
        char n[16] = {0};
        snprintf(n, sizeof(n), "%s", k_thread_name(k_current()));
        return copy_to_user(a, n, 16) ? -LX_EFAULT : 0;
    }
    case 0x53564d41: /* PR_SET_VMA */
    case 4: /* PR_SET_DUMPABLE */
    case 1: /* PR_SET_PDEATHSIG */
    case 38: /* PR_SET_NO_NEW_PRIVS */
    case 36: /* PR_SET_CHILD_SUBREAPER */
        return 0;
    case 3: /* PR_GET_DUMPABLE */
        return 1;
    /* What sudo, su, util-linux and systemd's tools ask about privileges:
     * there are no capability sets here (root is uid 0, cred.c), so every
     * capability is in the bounding set, none is ambient, and nothing locks. */
    case 2: { /* PR_GET_PDEATHSIG */
        int z = 0;
        return copy_to_user(a, &z, 4) ? -LX_EFAULT : 0;
    }
    case 7:  /* PR_GET_KEEPCAPS */
    case 21: /* PR_GET_SECCOMP */
    case 27: /* PR_GET_SECUREBITS */
    case 39: /* PR_GET_NO_NEW_PRIVS */
    case 42: /* PR_GET_THP_DISABLE */
        return 0;
    case 8:  /* PR_SET_KEEPCAPS */
    case 24: /* PR_CAPBSET_DROP */
    case 28: /* PR_SET_SECUREBITS */
    case 29: /* PR_SET_TIMERSLACK */
    case 41: /* PR_SET_THP_DISABLE */
        return 0;
    case 23: /* PR_CAPBSET_READ */
        return a <= 40 ? 1 : -LX_EINVAL;   /* CAP_LAST_CAP: 40 */
    case 30: /* PR_GET_TIMERSLACK */
        return 50000;
    case 37: { /* PR_GET_CHILD_SUBREAPER */
        int z = 0;
        return copy_to_user(a, &z, 4) ? -LX_EFAULT : 0;
    }
    case 47: /* PR_CAP_AMBIENT: IS_SET 1, RAISE 2, LOWER 3, CLEAR_ALL 4 */
        return a >= 1 && a <= 4 ? 0 : -LX_EINVAL;
    case 0x41555856: { /* PR_GET_AUXV: copy the process's auxv (exec.c keeps
                        * a copy for this) into the caller's buffer and give
                        * its length, as Linux ≥ 6.4 does: rustix reads it
                        * before /proc/self/auxv, and coreutils is built on
                        * rustix. */
        task *t = k_task();
        if (!t->auxv || !t->auxv_len)
            return -LX_ENOSYS;
        if (len && copy_to_user(a, t->auxv, t->auxv_len > len ? len : t->auxv_len))
            return -LX_EFAULT;
        return (long)t->auxv_len;
    }
    }
    return -LX_EINVAL;
}

static long sys_sched_getaffinity(int pid, size_t len, uint64_t umask)
{
    (void)pid;
    if (len < 8)
        return -LX_EINVAL;
    uint64_t mask = 0x3f; /* six cores */
    return copy_to_user(umask, &mask, 8) ? -LX_EFAULT : 8;
}

static long sys_times(uint64_t ubuf)
{
    if (ubuf) {
        int64_t z[4] = {0, 0, 0, 0};
        if (copy_to_user(ubuf, z, sizeof(z)))
            return -LX_EFAULT;
    }
    return (long)(k_now_ns() / 10000000ULL);
}

static long sys_setpgid(int pid, int pgid)
{
    task *t = pid ? task_by_pid(pid) : k_task();
    if (!t)
        return -LX_ESRCH;
    t->pgid = pgid ? pgid : t->pid;
    return 0;
}

/* Namespaces: none here yet (the isolation design's W1 stop-gap, until its
 * namespaces come). unshare, as clone (proc.c), refuses every CLONE_NEW*
 * flag with EPERM, as a kernel that does not let this user make them:
 * bubblewrap then says "Creating new namespace failed", and glycin loads
 * images without its sandbox (GTK's icons). The rest of unshare: a file
 * table of its own (CLONE_FILES); the others need nothing here. */
static long sys_unshare(task *T, uint64_t flags)
{
    const uint64_t known = LX_CLONE_THREAD | LX_CLONE_FS | LX_CLONE_SIGHAND | LX_CLONE_VM | LX_CLONE_FILES |
                           LX_CLONE_SYSVSEM | LX_CLONE_NEW_ANY;
    if (flags & ~known)
        return -LX_EINVAL;
    if ((flags & (LX_CLONE_THREAD | LX_CLONE_SIGHAND | LX_CLONE_VM)) && T->nthreads > 1)
        return -LX_EINVAL;
    if (flags & LX_CLONE_NEW_ANY)
        return -LX_EPERM;
    if ((flags & LX_CLONE_FILES) && T->fdt->refs > 1) {
        fdtable *f = fdt_copy(T->fdt);
        if (!f)
            return -LX_ENOMEM;
        fdt_put(T->fdt);
        T->fdt = f;
    }
    return 0;
}

/* setns: no file here names a namespace. */
static long sys_setns(task *T, int fd)
{
    kfile *f = fd_get(T, fd);
    if (!f)
        return -LX_EBADF;
    kfile_put(f);
    return -LX_EINVAL;
}

/* ---- the table ----------------------------------------------------------- */

#define A0 a[0]
#define A1 a[1]
#define A2 a[2]
#define A3 a[3]
#define A4 a[4]
#define A5 a[5]

long k_syscall(ao_thread *th, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
               uint64_t a5)
{
    uint64_t a[6] = {a0, a1, a2, a3, a4, a5};
    task *T = th->task;
    /* Signals, timers, pidfds (ksignal.c, pidfd.c) first: the cases of
     * rt_sigpending, sigaltstack, rt_sigsuspend and the itimers below are
     * not reached. */
    int handled;
    long sr = k_sys_signal(th, nr, a, &handled);
    if (handled)
        return sr;
    switch (nr) {
    /* files */
    case NR_openat: return sys_openat(T, (int)A0, A1, (int)A2, (uint32_t)A3);
    case NR_close: return sys_close(T, (int)A0);
    case NR_read: return sys_read(T, (int)A0, A1, A2);
    case NR_write: return sys_write(T, (int)A0, A1, A2);
    case NR_pread64: return sys_pread(T, (int)A0, A1, A2, (int64_t)A3);
    case NR_pwrite64: return sys_pwrite(T, (int)A0, A1, A2, (int64_t)A3);
    case NR_readv: return sys_rwv(T, (int)A0, A1, (int)A2, 0, -1);
    case NR_writev: return sys_rwv(T, (int)A0, A1, (int)A2, 1, -1);
    case NR_preadv: return sys_rwv(T, (int)A0, A1, (int)A2, 0, (int64_t)A3);
    case NR_pwritev: return sys_rwv(T, (int)A0, A1, (int)A2, 1, (int64_t)A3);
    case NR_lseek: return sys_lseek(T, (int)A0, (int64_t)A1, (int)A2);
    case NR_fstat: return sys_fstat(T, (int)A0, A1);
    case NR_newfstatat: return sys_newfstatat(T, (int)A0, A1, A2, (int)A3);
    case NR_statx: return sys_statx(T, (int)A0, A1, (int)A2, (uint32_t)A3, A4);
    case NR_readlinkat: return sys_readlinkat(T, (int)A0, A1, A2, (int)A3);
    case NR_faccessat: return sys_faccessat(T, (int)A0, A1, (int)A2, 0);
    case NR_faccessat2: return sys_faccessat(T, (int)A0, A1, (int)A2, (int)A3);
    case NR_getdents64: return sys_getdents64(T, (int)A0, A1, A2);
    case NR_getcwd: return sys_getcwd(T, A0, A1);
    case NR_chdir: return sys_chdir(T, A0);
    case NR_fchdir: return sys_fchdir(T, (int)A0);
    case NR_mkdirat: return sys_mkdirat(T, (int)A0, A1, (uint32_t)A2);
    case NR_mknodat: return sys_mknodat(T, (int)A0, A1, (uint32_t)A2, A3);
    case NR_unlinkat: return sys_unlinkat(T, (int)A0, A1, (int)A2);
    case NR_symlinkat: return sys_symlinkat(T, A0, (int)A1, A2);
    case NR_linkat: return sys_linkat(T, (int)A0, A1, (int)A2, A3, (int)A4);
    case NR_renameat2: return sys_renameat2(T, (int)A0, A1, (int)A2, A3, (unsigned)A4);
    case NR_renameat: return sys_renameat2(T, (int)A0, A1, (int)A2, A3, 0);   /* glibc's rename() */
    case NR_fchmodat: return sys_fchmodat(T, (int)A0, A1, (uint32_t)A2, 0);
    case NR_fchownat: return sys_fchownat(T, (int)A0, A1, (uint32_t)A2, (uint32_t)A3, (int)A4);
    case NR_fchmod: return sys_fchmod(T, (int)A0, (uint32_t)A1);
    case NR_fchown: return sys_fchown(T, (int)A0, (uint32_t)A1, (uint32_t)A2);
    case NR_utimensat: return sys_utimensat(T, (int)A0, A1, A2, (int)A3);
    case NR_ftruncate: return sys_ftruncate(T, (int)A0, (int64_t)A1);
    case NR_truncate: return sys_truncate(T, A0, (int64_t)A1);
    case NR_fallocate: return sys_fallocate(T, (int)A0, (int)A1, (int64_t)A2, (int64_t)A3);
    case NR_statfs:
    case NR_fstatfs: {
        int handled = 0;
        long r = persist_statfs(T, nr, a, &handled);
        return handled ? r : sys_statfs(T, nr, a);
    }
    case 452: /* fchmodat2 */ return sys_fchmodat(T, (int)A0, A1, (uint32_t)A2, (int)A3);
    case 267: /* syncfs */ persist_sync(1); return 0;
    case NR_dup: return sys_dup(T, (int)A0);
    case NR_dup3: return sys_dup3(T, (int)A0, (int)A1, (int)A2);
    case NR_fcntl: return sys_fcntl(T, (int)A0, (int)A1, A2);
    case NR_ioctl: return sys_ioctl(T, (int)A0, (unsigned long)A1, A2);
    case NR_flock: return 0;
    case NR_close_range: return sys_close_range(T, (unsigned)A0, (unsigned)A1, (unsigned)A2);
    case NR_pipe2: return sys_pipe2(T, A0, (int)A1);
    case NR_ppoll: return sys_ppoll(th, A0, (unsigned)A1, A2, 0);
    case NR_pselect6: return sys_pselect6(th, (int)A0, A1, A2, A3, A4);
    case NR_sync: persist_sync(1); return 0;
    case NR_fsync: case NR_fdatasync: shm_fsync(T, (int)A0); persist_sync(0); return 0;
    case NR_fadvise64: return 0;
    case NR_umask: { long o = T->umask; T->umask = (uint32_t)A0 & 0777; return o; }

    /* memory */
    case NR_mmap: {
        ao_image *from = th->task->mm ? mm_image_at(th->task->mm, th->regs.pc) : NULL;
        int rtld = from && from == th->task->mm->interp;
        return mm_mmap(T, A0, A1, (int)A2, (int)A3, (int)A4, A5, rtld);
    }
    case NR_munmap: return mm_munmap(T->mm, A0, A1);
    case NR_mprotect: return mm_mprotect(T->mm, A0, A1, (int)A2);
    case NR_mremap: return mm_mremap(T->mm, A0, A1, A2, (int)A3);
    case NR_madvise: return mm_madvise(T->mm, A0, A1, (int)A2);
    /* shared memory (shm.c, ipc.c) */
    case NR_memfd_create: return sys_memfd_create(T, A0, (unsigned)A1);
    case 194: /* shmget */ return sys_shmget(T, (int32_t)A0, A1, (int)A2);
    case 195: /* shmctl */ return sys_shmctl(T, (int)A0, (int)A1, A2);
    case 196: /* shmat */ return sys_shmat(T, (int)A0, A1, (int)A2);
    case 197: /* shmdt */ return sys_shmdt(T, A0);
    case NR_brk: return (long)T->mm->brk;   /* never grows: malloc uses mmap */
    case NR_mlock: case NR_munlock: case NR_mlockall: case NR_munlockall: return 0;
    case NR_msync: return mm_msync(T->mm, A0, A1, (int)A2);
    case NR_mincore: return mm_mincore(T->mm, A0, A1, A2);

    /* processes */
    case NR_exit: return sys_exit(th, (int)A0);
    case NR_exit_group: return sys_exit_group(th, (int)A0);
    case NR_clone: return sys_clone(th, A0, A1, A2, A3, A4);
    case NR_clone3: return -LX_ENOSYS;   /* glibc falls back to clone */
    case 97: /* unshare */ return sys_unshare(T, A0);   /* (namespaces: none, above) */
    case 268: /* setns */ return sys_setns(T, (int)A0);
    case NR_execve: return sys_execve(th, A0, A1, A2);
    case NR_wait4: return sys_wait4(th, (int)A0, A1, (int)A2, A3);
    case NR_waitid: return sys_waitid(th, (int)A0, (int)A1, A2, (int)A3, A4);
    case NR_kill: return sys_kill(th, (int)A0, (int)A1);
    case NR_tgkill: return sys_tgkill(th, (int)A0, (int)A1, (int)A2);
    case NR_tkill: return sys_tkill(th, (int)A0, (int)A1);
    case NR_getpid: return T->pid;
    case NR_getppid: return T->ppid;
    case NR_gettid: return th->tid;
    case NR_set_tid_address: th->clear_tid = A0; return th->tid;
    case NR_set_robust_list: th->robust_list = A0; return 0;
    case NR_get_robust_list: return -LX_ENOSYS;
    case NR_rseq: return -LX_ENOSYS;
    case NR_futex: return sys_futex(th, A0, (int)A1, (uint32_t)A2, A3, A4, (uint32_t)A5);
    case NR_rt_sigaction: return sys_rt_sigaction(th, (int)A0, A1, A2, A3);
    case NR_rt_sigprocmask: return sys_rt_sigprocmask(th, (int)A0, A1, A2, A3);
    case NR_rt_sigpending: return copy_to_user(A0, &T->sigpending, 8) ? -LX_EFAULT : 0;
    case NR_sigaltstack: return 0;
    case NR_rt_sigsuspend:
        /* No handler runs yet: wait until a child changes state or a
         * signal arrives, then report the interruption. (Interim, as in
         * every wait: a caught signal it reports counts as handled.) */
        if (!k_signal_interrupts(th) && !(T->sigpending & ~th->sigmask))
            kcond_wait(&T->wait_cv, 1000000000LL);
        return -LX_EINTR;
    case NR_setpgid: return sys_setpgid((int)A0, (int)A1);
    case NR_getpgid: { task *t = A0 ? task_by_pid((int)A0) : T; return t ? t->pgid : -LX_ESRCH; }
    case NR_getsid: { task *t = A0 ? task_by_pid((int)A0) : T; return t ? t->sid : -LX_ESRCH; }
    case NR_setsid: T->sid = T->pgid = T->pid; T->no_ctty = 0; return T->pid;   /* (a new session has no terminal: synth.c) */
    /* users and groups (cred.c) */
    case NR_getuid: case NR_geteuid: case NR_getgid: case NR_getegid: case NR_getresuid: case NR_getresgid:
    case NR_setuid: case NR_setgid: case NR_setreuid: case NR_setregid: case NR_setresuid: case NR_setresgid:
    case NR_setfsuid: case NR_setfsgid: case NR_getgroups: case NR_setgroups: case NR_capget: case NR_capset:
        return sys_cred(T, nr, a);
    case NR_personality: return 0;
    case NR_prctl: return sys_prctl((int)A0, A1, A2);
    case NR_getpriority: return 20;
    case NR_setpriority: return 0;
    case NR_sched_getaffinity: return sys_sched_getaffinity((int)A0, A1, A2);
    case NR_sched_setaffinity: return 0;
    case NR_sched_yield:   /* (no guest memory without k_lock: proc.c's holds need not wait for it) */
        th->unlocked_safe = 1;
        ao_unlock(&k_lock);
        k_yield();
        ao_lock(&k_lock);
        th->unlocked_safe = 0;
        return 0;
    case NR_sched_getscheduler: return 0;
    case NR_sched_getparam: { uint32_t z = 0; return copy_to_user(A1, &z, 4) ? -LX_EFAULT : 0; }
    case NR_sched_setscheduler: case NR_sched_setparam: return 0;
    case NR_sched_get_priority_max: case NR_sched_get_priority_min: return 0;
    case NR_getcpu: { uint32_t z = 0; if (A0) copy_to_user(A0, &z, 4); if (A1) copy_to_user(A1, &z, 4); return 0; }
    case NR_membarrier: return A0 == 0 ? 0 : 0;

    /* time */
    case NR_clock_gettime: return sys_clock_gettime((int)A0, A1);
    case NR_clock_getres: {
        lx_timespec ts = {0, 1};
        return A1 && copy_to_user(A1, &ts, sizeof(ts)) ? -LX_EFAULT : 0;
    }
    case NR_gettimeofday: {
        uint64_t ns = k_realtime_ns();
        lx_timeval tv = {(int64_t)(ns / 1000000000ULL), (int64_t)(ns / 1000ULL % 1000000ULL)};
        return A0 && copy_to_user(A0, &tv, sizeof(tv)) ? -LX_EFAULT : 0;
    }
    case NR_nanosleep: return sys_nanosleep(th, A0, A1);
    case NR_clock_nanosleep: return sys_clock_nanosleep(th, (int)A0, (int)A1, A2, A3);
    case NR_times: return sys_times(A0);
    case NR_getitimer: case NR_setitimer: return 0;

    /* system */
    case NR_uname: return sys_uname(A0);
    case NR_sethostname: return 0;
    case NR_getrlimit: return sys_prlimit(T, 0, (int)A0, 0, A1);
    case NR_setrlimit: return sys_prlimit(T, 0, (int)A0, A1, 0);
    case NR_prlimit64: return sys_prlimit(T, (int)A0, (int)A1, A2, A3);
    case NR_getrusage: {
        lx_rusage ru;
        memset(&ru, 0, sizeof(ru));
        return copy_to_user(A1, &ru, sizeof(ru)) ? -LX_EFAULT : 0;
    }
    case NR_sysinfo: return sys_sysinfo(A0);
    case NR_getrandom: return sys_getrandom(A0, A1);

    /* sockets (sock.c) and eventfd (pipe.c) */
    case NR_socket: return sys_socket(T, (int)A0, (int)A1, (int)A2);
    case NR_socketpair: return sys_socketpair(T, (int)A0, (int)A1, (int)A2, A3);
    case NR_bind: return sys_bind(T, (int)A0, A1, (uint32_t)A2);
    case NR_listen: return sys_listen(T, (int)A0, (int)A1);
    case NR_accept: return sys_accept4(th, (int)A0, A1, A2, 0);
    case NR_accept4: return sys_accept4(th, (int)A0, A1, A2, (int)A3);
    case NR_connect: return sys_connect(th, (int)A0, A1, (uint32_t)A2);
    case NR_getsockname: return sys_getsockname(T, (int)A0, A1, A2, 0);
    case NR_getpeername: return sys_getsockname(T, (int)A0, A1, A2, 1);
    case NR_sendto: return sys_sendto(th, (int)A0, A1, A2, (int)A3, A4, (uint32_t)A5);
    case NR_recvfrom: return sys_recvfrom(th, (int)A0, A1, A2, (int)A3, A4, A5);
    case NR_setsockopt: return sys_setsockopt(T, (int)A0, (int)A1, (int)A2, A3, (uint32_t)A4);
    case NR_getsockopt: return sys_getsockopt(T, (int)A0, (int)A1, (int)A2, A3, A4);
    case NR_shutdown: return sys_shutdown(T, (int)A0, (int)A1);
    case NR_sendmsg: return sys_sendmsg(th, (int)A0, A1, (int)A2);
    case NR_recvmsg: return sys_recvmsg(th, (int)A0, A1, (int)A2);
    case NR_sendmmsg: return sys_sendmmsg(th, (int)A0, A1, (unsigned)A2, (int)A3);
    case NR_recvmmsg: return sys_recvmmsg(th, (int)A0, A1, (unsigned)A2, (int)A3, A4);
    case NR_eventfd2: return sys_eventfd2(T, (unsigned)A0, (int)A1);
    case NR_timerfd_create: return sys_timerfd_create(T, (int)A0, (int)A1);
    case NR_timerfd_settime: return sys_timerfd_settime(T, (int)A0, (int)A1, A2, A3);
    case NR_timerfd_gettime: return sys_timerfd_gettime(T, (int)A0, A1);
    case NR_epoll_create1: return sys_epoll_create1(T, (int)A0);
    case NR_epoll_ctl: return sys_epoll_ctl(T, (int)A0, (int)A1, (int)A2, A3);
    case NR_epoll_pwait: return sys_epoll_pwait(th, (int)A0, A1, (int)A2, (int)A3);
    case NR_epoll_pwait2: return sys_epoll_pwait2(th, (int)A0, A1, (int)A2, A3);

    /* ubuntu-ounce's own: the guest Vulkan driver asks for the GPU (gpu_nx.c;
     * -ENOSYS without it, as on Linux) */
    case AO_NR_HOSTCALL: return ao_hostcall(th, A0, A1, A2, A3);
    }
    /* Extended attributes (setxattr .. fremovexattr): none here. */
    if (nr >= 5 && nr <= 16)
        return -LX_EOPNOTSUPP;
    return -LX_ENOSYS;
}

const char *k_syscall_name(uint64_t nr)
{
    const char *sn = k_signal_syscall_name(nr);
    if (sn)
        return sn;
    switch (nr) {
#define N(x) case NR_##x: return #x;
    N(openat) N(close) N(read) N(write) N(pread64) N(pwrite64) N(readv) N(writev) N(lseek) N(fstat)
    N(newfstatat) N(statx) N(readlinkat) N(faccessat) N(faccessat2) N(getdents64) N(getcwd) N(chdir)
    N(mkdirat) N(unlinkat) N(symlinkat) N(renameat2) N(dup) N(dup3) N(fcntl) N(ioctl) N(pipe2) N(ppoll)
    N(pselect6) N(mmap) N(munmap) N(mprotect) N(mremap) N(madvise) N(brk) N(exit) N(exit_group) N(clone)
    N(clone3) N(execve) N(wait4) N(kill) N(tgkill) N(getpid) N(getppid) N(gettid) N(set_tid_address)
    N(set_robust_list) N(rseq) N(futex) N(rt_sigaction) N(rt_sigprocmask) N(sigaltstack) N(setpgid)
    N(getpgid) N(setsid) N(getuid) N(geteuid) N(getgid) N(getegid) N(prctl) N(sched_getaffinity)
    N(clock_gettime) N(gettimeofday) N(nanosleep) N(clock_nanosleep) N(uname) N(prlimit64) N(getrlimit)
    N(sysinfo) N(getrandom) N(umask) N(utimensat) N(fchmodat) N(fchownat) N(close_range) N(socket)
    N(getrusage) N(times) N(statfs) N(fstatfs) N(ftruncate) N(fchdir) N(linkat) N(mknodat)
    N(socketpair) N(bind) N(listen) N(accept) N(accept4) N(connect) N(getsockname) N(getpeername) N(sendto)
    N(recvfrom) N(setsockopt) N(getsockopt) N(shutdown) N(sendmsg) N(recvmsg) N(sendmmsg) N(recvmmsg)
    N(eventfd2) N(timerfd_create) N(timerfd_settime) N(timerfd_gettime) N(epoll_create1) N(epoll_ctl) N(epoll_pwait) N(renameat)
    N(fallocate) N(msync) N(mincore) N(memfd_create)
#undef N
    /* shared memory and namespaces (above) */
    case 194: return "shmget";
    case 195: return "shmctl";
    case 196: return "shmat";
    case 197: return "shmdt";
    case 97: return "unshare";
    case 268: return "setns";
    }
    /* Ones without a handler here, by number, for the log and the flight
     * recorder. */
    switch (nr) {
    case 26: return "inotify_init1";
    case 27: return "inotify_add_watch";
    case 28: return "inotify_rm_watch";
    case 71: return "sendfile";
    case 74: return "signalfd4";
    case 75: return "vmsplice";
    case 76: return "splice";
    case 77: return "tee";
    case 95: return "waitid";
    case 107: return "timer_create";
    case 108: return "timer_gettime";
    case 109: return "timer_getoverrun";
    case 110: return "timer_settime";
    case 111: return "timer_delete";
    case 137: return "rt_sigtimedwait";
    case 139: return "rt_sigreturn";
    case 194: return "shmget";
    case 195: return "shmctl";
    case 196: return "shmat";
    case 197: return "shmdt";
    case 279: return "memfd_create";
    case 280: return "bpf";
    case 281: return "execveat";
    case 282: return "userfaultfd";
    case 284: return "mlock2";
    case 285: return "copy_file_range";
    case 286: return "preadv2";
    case 287: return "pwritev2";
    case 424: return "pidfd_send_signal";
    case 425: return "io_uring_setup";
    case 426: return "io_uring_enter";
    case 427: return "io_uring_register";
    case 434: return "pidfd_open";
    case 437: return "openat2";
    case 438: return "pidfd_getfd";
    case 441: return "epoll_pwait2";
    case 444: return "landlock_create_ruleset";
    case 445: return "landlock_add_rule";
    case 446: return "landlock_restrict_self";
    case 449: return "futex_waitv";
    case 451: return "cachestat";
    case 452: return "fchmodat2";
    case 457: return "statmount";
    case 458: return "listmount";
    case 462: return "mseal";
    case AO_NR_HOSTCALL: return "ao_hostcall";
    }
    return "?";
}

/* ---- the way in ------------------------------------------------------------ */

static void report_trap(ao_thread *th, uint64_t pc)
{
    task *t = th->task;
    ao_image *img = t && t->mm ? mm_image_at(t->mm, pc) : NULL;
    const ao_site *s = img ? ao_image_site_at(img, pc) : NULL;
    uint32_t insn = s ? s->insn : 0;
    /* A trap that shares a stub (image.c) names the stub, not itself: the
     * image and the signal are known, the trap's address is not. */
    ao_image *shared = NULL;
    for (int i = 0; !s && t && t->mm && i < t->mm->nimages && !shared; i++)
        if (ao_image_shared_trap(t->mm->images[i], pc, &insn))
            shared = t->mm->images[i];
    int sig = (insn & 0xffe0001fu) == 0xd4200000u ? LX_SIGTRAP : LX_SIGILL;
    if (shared)
        klog("pid %d (%s): a trap instruction (%s) in %s, one of its %u that share a stub, so which one is not "
             "known: %s", t->pid, t->comm, sig == LX_SIGTRAP ? "brk" : "hlt, hvc or smc", shared->name,
             shared->n_shared, sig == LX_SIGTRAP ? "SIGTRAP" : "SIGILL");
    else if (t && t->sigact[sig].handler <= LX_SIG_IGN)   /* (no handler: the process ends) */
        klog("pid %d (%s): trap instruction %#010x at %s+%#llx: %s", t ? t->pid : 0, t ? t->comm : "?", insn,
             img ? img->name : "?", (unsigned long long)(img ? pc - img->base : pc),
             sig == LX_SIGTRAP ? "SIGTRAP" : "SIGILL");
    /* Its handler, or its default action (ksignal.c). One that shares a
     * stub ends the process whatever its handler: its own address is not
     * known, so no frame could return to it. */
    k_signal_trap(th, shared ? 0 : pc, sig);
}

/* in_kernel is set before k_lock is taken and cleared only after it is let
 * go: the quit (nx/main.c) pauses only threads with it clear, so it never
 * pauses one that holds k_lock or waits for it. in_call is cleared with
 * k_lock still held: from then on a fork's hold (proc.c) stops it in its
 * own code instead. */
static void leave_kernel(ao_thread *th)
{
    th->in_call = 0;
    ao_unlock(&k_lock);
    __atomic_store_n(&th->in_kernel, 0, __ATOMIC_SEQ_CST);
}

void ao_dispatch(ao_thread *th)
{
    __atomic_store_n(&th->in_kernel, 1, __ATOMIC_SEQ_CST);
    ao_lock(&k_lock);
    /* A thread that came in through an injected branch (asynchronous
     * signal delivery, ksignal.c: pc & 2): its instruction goes back and
     * the threads held for it go on, before anything else. */
    int async = (th->regs.pc & 3) == 2;
    if (async)
        k_inject_entry(th);
    if (k_frozen)
        k_thread_exit(th);   /* the programs were given up on: see k_frozen */
    th->resume_kind = AO_RESUME_STUB;
    th->resume_stub = th->stub_ret;
    /* A fork child runs in this thread's memory on another thread: nothing
     * below may run (not even ending the process) until it is done. */
    k_fork_park(th, 1);
    th->in_call = 1;
    if (th->task->state != TASK_RUNNING || th->old_mm)
        k_thread_leave(th);   /* its process ended, or exec'd, while it ran (a trap of it too) */
    if (th->regs.pc & 1) {
        report_trap(th, th->regs.pc & ~1ULL);
        leave_kernel(th);
        return;
    }
    if (k_should_die(th->task)) {
        task *was = th->task;
        k_check_fatal(th);   /* ends it; a fork child gives the thread back to its parent */
        if (th->task != was) {
            leave_kernel(th);
            return;
        }
    }
    if (async) {
        /* No call: what its signals ask, then back to its instruction. */
        k_signal_deliver(th, 0, 0);
        goto out;
    }
    th->restart_kind = K_RESTART_NONE;
redo:;
    uint64_t nr = th->regs.x[8];
    uint64_t *x = th->regs.x;
    th->orig_x0 = x[0];
    th->sig_redo = 0;
    /* Syscall User Dispatch: the call is not made, the thread gets SIGSYS. */
    if (th->sud_mode && k_signal_sud(th)) {
        k_signal_deliver(th, 0, 0);
        goto out;
    }
    k_syscall_count++;
    th->last_nr = (uint32_t)nr;
    th->last_ns = k_now_ns();
    uint64_t seq = kt_enter(th, nr, x);
    if (k_trace > 1)   /* before the call: the last line before a crash names it */
        klog("[%d] %s#%llu(%#llx, %#llx, %#llx, %#llx) ...", th->tid, k_syscall_name(nr), (unsigned long long)nr,
             (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[3]);
    long r = k_syscall(th, nr, x[0], x[1], x[2], x[3], x[4], x[5]);
    kt_leave(seq, r);
    k_host_stack_check(th);
    if (k_trace)
        klog("[%d] %s#%llu(%#llx, %#llx, %#llx, %#llx) = %ld", th->tid, k_syscall_name(nr), (unsigned long long)nr,
             (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[3], r);
    if (r == -LX_ENOSYS && nr != NR_rseq && nr != NR_clone3 && nr < NR_max) {
        /* Once: a flag, not a count (a count wrapped, and libpulse's
         * retries were logged again every 256 calls). */
        static uint8_t told[NR_max];
        if (!told[nr]) {
            told[nr] = 1;
            klog("system call %llu (%s) is not implemented (reported once)", (unsigned long long)nr,
                 k_syscall_name(nr));
        }
    }
    th->regs.x[0] = (uint64_t)r;
    /* Held by a fork that began while it was in its call: it waits before
     * it goes back to its code, or its process ends (k_check_fatal). */
    k_fork_park(th, 1);
    task *was = th->task;
    if (th->task)
        k_check_fatal(th);
    /* Signals: a handler's frame, a stop, the end of the process; or the
     * call again (a restart with no handler run, or rt_sigreturn back onto
     * an svc). rt_sigreturn's own result is no call's to restart, and the
     * call of a fork child that just ended is not its parent's: the thread
     * is the parent's again (k_check_fatal, or the delivery that ends the
     * child), returning from its fork. */
    if (th->task && k_signal_deliver(th, nr != NR_rt_sigreturn && th->task == was, r) && th->task == was)
        goto redo;
    if (th->sig_redo && th->task) {
        th->sig_redo = 0;
        k_check_fatal(th);
        if (th->task == was)
            goto redo;
    }
    if (th->fresh_sp)
        k_fresh_stack(th);   /* (a thread on a new stack: proc.c) */
out:
    k_fork_park(th, 1);
    if (k_frozen)
        k_thread_exit(th);
    /* Another thread ended the process (exit_group, a signal) or ran
     * execve while this one waited in its call: its code is not to be
     * gone back to. */
    if (th->old_mm || (th->task && th->task->state != TASK_RUNNING))
        k_thread_leave(th);
    leave_kernel(th);
}
