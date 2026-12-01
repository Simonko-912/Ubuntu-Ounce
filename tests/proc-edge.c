/* SPDX-License-Identifier: MIT
 *
 * Processes, signals and terminals as Qt and KDE programs use them (the
 * plan's Qt items), checked the same way under plain qemu-aarch64 (Linux's
 * own answers) and under the loader (tests/proc-edge-test.sh). No libc:
 * raw system calls, built as a static PIE with nothing to relocate, so that
 * the answers are the kernel's or the loader's.
 *
 *   proc-edge check   every case below: "ok NAME" or "FAIL NAME: why", then
 *                     "proc-edge: all ok" (exit 0) or the count (exit 1)
 *   proc-edge churn   4200 short threads, one after another, while 16
 *                     others check that gettid() stays their own
 *   proc-edge fault   faults in its own code, with a thread pointer of its
 *                     own (the PC's crash report must still be printed)
 *   proc-edge nosys   calls an unimplemented system call (bpf) 600 times
 *   proc-edge execd N, proc-edge rlimit N: run by the cases themselves
 *
 * The cases:
 *   - Qt's fork handshake (forkfd): a fork child reads an eventfd that its
 *     parent writes once back from fork. The loader runs the child first,
 *     on the parent's thread, so the read must not wait for the parent;
 *   - an ignored SIGPIPE is dropped, and a caught signal ends at most one
 *     wait (no handler runs in the loader yet: left pending, either made
 *     every later poll fail at once, a busy loop);
 *   - a fork child that never calls execve and starts threads (Kate's
 *     daemon()): a worker's exit does not end it; its end, its execve and
 *     a worker's exit_group stop its other threads first, and the parent
 *     gets the status and its memory back untouched;
 *   - /dev/tty is the caller's controlling terminal: none after setsid
 *     (ENXIO), a pty after TIOCSCTTY, none again after TIOCNOTTY;
 *   - RLIMIT_STACK and RLIMIT_NOFILE: set, seen by prlimit64, kept across
 *     fork and execve, NOFILE enforced;
 *   - PR_SET_NAME names the calling thread, not the process, and
 *     /proc/self/task/TID/comm reads and renames that thread.
 */
typedef unsigned long u64;
typedef long i64;
typedef unsigned int u32;

enum {
    NR_eventfd2 = 19, NR_dup3 = 24, NR_fcntl = 25, NR_ioctl = 29, NR_openat = 56, NR_close = 57, NR_pipe2 = 59,
    NR_read = 63, NR_write = 64, NR_ppoll = 73, NR_exit = 93, NR_exit_group = 94, NR_futex = 98, NR_nanosleep = 101,
    NR_clock_gettime = 113, NR_kill = 129, NR_rt_sigaction = 134, NR_rt_sigpending = 136, NR_setsid = 157,
    NR_uname = 160, NR_getrlimit = 163, NR_setrlimit = 164, NR_prctl = 167, NR_getpid = 172, NR_gettid = 178,
    NR_clone = 220,
    NR_execve = 221, NR_mmap = 222, NR_wait4 = 260, NR_prlimit64 = 261, NR_bpf = 280,
};

#define CLONE_THREAD_FLAGS 0x50f00UL   /* VM FS FILES SIGHAND THREAD SYSVSEM */
#define CLONE_PARENT_SETTID 0x100000UL
#define CLONE_CHILD_CLEARTID 0x200000UL
#define SIGCHLD 17
#define SIGHUP 1
#define SIGUSR1 10
#define SIGPIPE 13
#define SIG_IGN 1
#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_NOCTTY 0400
#define O_NONBLOCK 04000
#define O_CLOEXEC 02000000
#define EFD_CLOEXEC 02000000
#define F_DUPFD 0
#define F_SETFL 4
#define TIOCSCTTY 0x540e
#define TIOCNOTTY 0x5422
#define TIOCGPTN 0x80045430
#define TIOCSPTLCK 0x40045431
#define PR_SET_NAME 15
#define PR_GET_NAME 16
#define RLIMIT_STACK 3
#define RLIMIT_NOFILE 7
#define FUTEX_WAIT 0
#define EBADF 9
#define EAGAIN 11
#define EINVAL 22
#define EMFILE 24
#define EPIPE 32
#define EINTR 4
#define ENXIO 6

static i64 sc(i64 n, i64 a, i64 b, i64 c, i64 d, i64 e)
{
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory", "cc");
    return x0;
}

/* (clang may call these for structure copies.) */
__attribute__((used)) void *memset(void *d, int c, u64 n)
{
    volatile char *p = d;
    while (n--)
        *p++ = (char)c;
    return d;
}

__attribute__((used)) void *memcpy(void *d, const void *s, u64 n)
{
    volatile char *p = d;
    const char *q = s;
    while (n--)
        *p++ = *q++;
    return d;
}

/* A thread on its own stack: fn(arg), then exit. Returns its tid. ctid
 * (when not 0) gets the tid (CLONE_PARENT_SETTID) and is cleared and woken
 * when the thread ends (CLONE_CHILD_CLEARTID): a join. */
i64 spawn(u64 flags, void *stack_top, int (*fn)(void *), void *arg, u32 *ctid);
__asm__(".text\n"
        ".global spawn\n"
        ".type spawn, %function\n"
        "spawn:\n"
        "    stp x2, x3, [x1, #-16]!\n"
        "    mov x2, x4\n"
        "    mov x3, #0\n"
        "    mov x8, #220\n"
        "    svc #0\n"
        "    cbz x0, 1f\n"
        "    ret\n"
        "1:  ldp x2, x0, [sp], #16\n"
        "    blr x2\n"
        "    mov x8, #93\n"
        "    svc #0\n"
        "    b .\n"
        ".size spawn, . - spawn\n");

static u64 slen(const char *s)
{
    u64 n = 0;
    while (s[n])
        n++;
    return n;
}

static void put(const char *s) { sc(NR_write, 1, (i64)s, (i64)slen(s), 0, 0); }

static void putnum(i64 v)
{
    char b[24];
    int i = 23;
    int neg = v < 0;
    u64 u = neg ? (u64)-v : (u64)v;
    b[i] = 0;
    do {
        b[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        b[--i] = '-';
    put(b + i);
}

/* "prefix" + decimal n into b (at least 32 bytes). */
static void fmt_num(char *b, const char *prefix, i64 n, const char *suffix)
{
    u64 k = 0;
    while (*prefix)
        b[k++] = *prefix++;
    char t[24];
    int i = 23;
    t[i] = 0;
    do {
        t[--i] = (char)('0' + n % 10);
        n /= 10;
    } while (n);
    while (t[i])
        b[k++] = t[i++];
    while (*suffix)
        b[k++] = *suffix++;
    b[k] = 0;
}

static int same(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}

static int has(const char *hay, u64 n, const char *needle)
{
    u64 l = slen(needle);
    for (u64 i = 0; i + l <= n; i++) {
        u64 k = 0;
        while (k < l && hay[i + k] == needle[k])
            k++;
        if (k == l)
            return 1;
    }
    return 0;
}

static void msleep(i64 ms)
{
    i64 ts[2] = {ms / 1000, (ms % 1000) * 1000000};
    sc(NR_nanosleep, (i64)ts, 0, 0, 0, 0);
}

static u64 now_ms(void)
{
    i64 ts[2] = {0, 0};
    sc(NR_clock_gettime, 1 /* CLOCK_MONOTONIC */, (i64)ts, 0, 0, 0);
    return (u64)ts[0] * 1000 + (u64)ts[1] / 1000000;
}

static void *map(u64 len)
{
    i64 p = sc(NR_mmap, 0, (i64)len, 3 /* RW */, 0x22 /* PRIVATE|ANONYMOUS */, -1);
    return p < 0 && p > -4096 ? (void *)0 : (void *)p;
}

static i64 fork1(void) { return sc(NR_clone, SIGCHLD, 0, 0, 0, 0); }

static int wait_child(i64 pid)
{
    int st = 0;
    if (sc(NR_wait4, pid, (i64)&st, 0, 0, 0) != pid)
        return -1;
    return st;
}

static i64 run_thread(int (*fn)(void *), void *arg, u32 *ctid)
{
    char *stack = map(128 << 10);
    if (!stack)
        return -1;
    u64 flags = CLONE_THREAD_FLAGS | (ctid ? CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID : 0);
    return spawn(flags, stack + (128 << 10), fn, arg, ctid);
}

/* Waits until the thread whose ctid this is has ended. */
static void join(volatile u32 *ctid)
{
    u32 v;
    while ((v = *ctid) != 0)
        sc(NR_futex, (i64)ctid, FUTEX_WAIT, v, 0, 0);
}

static i64 open_path(const char *p, int flags) { return sc(NR_openat, AT_FDCWD, (i64)p, flags, 0, 0); }

/* Reads a whole small file into b (NUL-terminated): its length, or <0. */
static i64 read_file(const char *p, char *b, u64 cap)
{
    i64 fd = open_path(p, O_RDONLY);
    if (fd < 0)
        return fd;
    i64 n = sc(NR_read, fd, (i64)b, (i64)cap - 1, 0, 0);
    sc(NR_close, fd, 0, 0, 0, 0);
    b[n > 0 ? n : 0] = 0;
    return n;
}

typedef struct {
    u64 handler, flags, restorer, mask;
} ksigaction;

static i64 set_handler(int sig, u64 handler)
{
    ksigaction a = {handler, 0, 0, 0};
    return sc(NR_rt_sigaction, sig, (i64)&a, 0, 8, 0);
}

static u64 sigpending(void)
{
    u64 s = 0;
    sc(NR_rt_sigpending, (i64)&s, 8, 0, 0, 0);
    return s;
}

/* ppoll with no descriptors: how long it took, and its result. */
static i64 nap(i64 ms, i64 *took)
{
    i64 ts[2] = {ms / 1000, (ms % 1000) * 1000000};
    u64 t0 = now_ms();
    i64 r = sc(NR_ppoll, 0, 0, (i64)ts, 0, 8);
    *took = (i64)(now_ms() - t0);
    return r;
}

static int fails;
/* Under the loader (uname's release says so), not plain qemu-aarch64:
 * there, execve of an aarch64 program needs a binfmt_misc entry the PC may
 * not have, and qemu ignores RLIMIT_STACK (it applies to qemu itself). */
static int g_loader;

static void skip(const char *name, const char *why)
{
    put("skip  ");
    put(name);
    put(" (");
    put(why);
    put(")\n");
}

static void report(const char *name, int ok, const char *why)
{
    if (ok) {
        put("ok    ");
        put(name);
        put("\n");
    } else {
        fails++;
        put("FAIL  ");
        put(name);
        put(": ");
        put(why);
        put("\n");
    }
}

/* ---- shared state: one page; a fork child's writes to it must never reach
 * the parent (Linux: the child's copy; the loader: copied back) ---------- */
static volatile u64 *A;
enum {
    UNDONE = 1,      /* a fork child's write */
    SPIN = 2,        /* a fork child's spinning worker */
    SLEEPER = 3,
    WORKER_UP = 4,
    GO = 5,
    NAMED = 6,       /* the naming case's worker */
    NAME_OK = 7,
    NAME_STOP = 8,
    WORKER_TID = 9,
    CHK_START = 10,  /* churn */
    CHK_BAD = 11,
    CHK_STOP = 12,
    CHK_N = 13,
    SPIN2 = 14,      /* the parent's own spinning thread (vfork case) */
    SPIN2_STOP = 15,
};

static const char *g_self;   /* argv[0]: this program's path, for execve */

static void exec_self(const char *mode, const char *arg)
{
    const char *argv[4] = {g_self, mode, arg, 0};
    sc(NR_execve, (i64)g_self, (i64)argv, 0, 0, 0);
}

/* ---- Qt's fork handshake ------------------------------------------------ */

static void case_eventfd(void)
{
    i64 efd = sc(NR_eventfd2, 0, EFD_CLOEXEC, 0, 0, 0);
    i64 pid = fork1();
    if (pid == 0) {
        u64 v = 0;
        i64 n = sc(NR_read, efd, (i64)&v, 8, 0, 0);
        sc(NR_exit_group, n == 8 && v ? 0 : 1, 0, 0, 0, 0);
    }
    u64 v = 42;
    i64 w = sc(NR_write, efd, (i64)&v, 8, 0, 0);
    int st = wait_child(pid);
    sc(NR_close, efd, 0, 0, 0, 0);
    report("a fork child reading its parent's eventfd goes on (Qt's forkfd)", efd >= 0 && pid > 0 && w == 8 && st == 0,
           "the child's read failed");
}

/* ---- signals that no handler runs for --------------------------------------- */

static volatile int g_handled;
static void on_usr1(int sig) { (void)sig; g_handled = 1; }

static void case_signals(void)
{
    int p[2];
    set_handler(SIGPIPE, SIG_IGN);
    sc(NR_pipe2, (i64)p, 0, 0, 0, 0);
    sc(NR_close, p[0], 0, 0, 0, 0);
    i64 w = sc(NR_write, p[1], (i64)"x", 1, 0, 0);
    sc(NR_close, p[1], 0, 0, 0, 0);
    u64 pend = sigpending();
    i64 took;
    i64 r = nap(100, &took);
    report("an ignored SIGPIPE is dropped: no wait ends for it", w == -EPIPE && !(pend & (1UL << (SIGPIPE - 1))) &&
           r == 0 && took >= 80, w != -EPIPE ? "the write did not fail with EPIPE" : r ? "ppoll failed" : "SIGPIPE pending");
    set_handler(SIGPIPE, 0);

    set_handler(SIGUSR1, (u64)on_usr1);
    sc(NR_kill, sc(NR_getpid, 0, 0, 0, 0, 0), SIGUSR1, 0, 0, 0);
    i64 took1, took2;
    i64 r1 = nap(50, &took1);   /* Linux: the handler ran already; the loader: EINTR, once */
    i64 r2 = nap(100, &took2);
    pend = sigpending();
    report("a caught signal ends at most one wait", (r1 == 0 || r1 == -EINTR) && r2 == 0 && took2 >= 80 &&
           !(pend & (1UL << (SIGUSR1 - 1))), r2 == -EINTR ? "the next wait failed too (a busy loop)" : "it stayed pending");
    set_handler(SIGUSR1, 0);
}

/* ---- a fork child with threads of its own ------------------------------------ */

static int quick_worker(void *arg)
{
    (void)arg;
    msleep(50);
    return 0;   /* spawn's exit: SYS_exit of this thread only */
}

/* Kate: daemon() (fork, the parent waits), then threads; a worker's exit
 * must not end the child. */
static void case_fork_child_thread_exit(void)
{
    int p[2];
    sc(NR_pipe2, (i64)p, 0, 0, 0, 0);
    i64 pid = fork1();
    if (pid == 0) {
        sc(NR_close, p[0], 0, 0, 0, 0);
        u32 *ctid = map(4096);
        i64 t = ctid ? run_thread(quick_worker, 0, ctid) : -1;
        if (t > 0)
            join(ctid);
        msleep(20);
        sc(NR_write, p[1], (i64)"alive", 5, 0, 0);
        sc(NR_exit_group, t > 0 ? 7 : 1, 0, 0, 0, 0);
    }
    sc(NR_close, p[1], 0, 0, 0, 0);
    char b[16] = {0};
    i64 n = sc(NR_read, p[0], (i64)b, 15, 0, 0);
    sc(NR_close, p[0], 0, 0, 0, 0);
    int st = wait_child(pid);
    report("a worker's exit does not end a fork child (Kate's daemon())", n == 5 && same(b, "alive") && st == 7 << 8,
           n != 5 ? "the child ended with its worker" : "wrong exit status");
}

static int spinner(void *arg)
{
    (void)arg;
    A[WORKER_UP] = 1;
    for (u64 i = 1;; i++)
        A[SPIN] = i;
    return 0;
}

static int sleeper(void *arg)
{
    (void)arg;
    A[SLEEPER] = 1;
    u32 w = 0;
    for (;;)
        sc(NR_futex, (i64)&w, FUTEX_WAIT, 0, 0, 0);
    return 0;
}

/* The child ends (exit_group) while one worker computes and one waits:
 * neither may run on in the parent's memory. */
static void case_fork_child_end_with_threads(void)
{
    A[UNDONE] = A[SPIN] = A[SLEEPER] = A[WORKER_UP] = 0;
    i64 pid = fork1();
    if (pid == 0) {
        A[UNDONE] = 0xdead;
        if (run_thread(spinner, 0, 0) < 0 || run_thread(sleeper, 0, 0) < 0)
            sc(NR_exit_group, 1, 0, 0, 0, 0);
        while (!A[WORKER_UP] || !A[SLEEPER])
            msleep(5);
        msleep(50);
        sc(NR_exit_group, 5, 0, 0, 0, 0);
    }
    int st = wait_child(pid);
    u64 s0 = A[SPIN];
    msleep(100);
    report("a fork child's exit with threads running: its status, nothing left behind",
           st == 5 << 8 && A[UNDONE] == 0 && s0 == 0 && A[SPIN] == 0,
           st != 5 << 8 ? "wrong exit status" : A[UNDONE] ? "the child's write reached the parent" :
                                                            "its worker ran on in the parent's memory");
}

static int group_exiter(void *arg)
{
    (void)arg;
    msleep(50);
    sc(NR_exit_group, 9, 0, 0, 0, 0);
    return 0;
}

/* A worker of the child calls exit_group while its main thread sleeps. */
static void case_fork_child_worker_exit_group(void)
{
    i64 pid = fork1();
    if (pid == 0) {
        if (run_thread(group_exiter, 0, 0) < 0)
            sc(NR_exit_group, 1, 0, 0, 0, 0);
        msleep(5000);
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    u64 t0 = now_ms();
    int st = wait_child(pid);
    u64 took = now_ms() - t0;
    report("a fork child's worker calls exit_group: the child ends with its status", st == 9 << 8 && took < 3000,
           st != 9 << 8 ? "wrong exit status" : "the child's main thread went on sleeping");
}

/* The child's main thread runs execve while a worker computes. */
static void case_fork_child_exec_with_threads(void)
{
    if (!g_loader) {
        skip("a fork child's execve with a worker running", "plain qemu runs no aarch64 execve");
        return;
    }
    A[SPIN] = A[WORKER_UP] = 0;
    i64 pid = fork1();
    if (pid == 0) {
        if (run_thread(spinner, 0, 0) < 0)
            sc(NR_exit_group, 1, 0, 0, 0, 0);
        while (!A[WORKER_UP])
            msleep(5);
        exec_self("execd", "3");
        sc(NR_exit_group, 1, 0, 0, 0, 0);
    }
    int st = wait_child(pid);
    u64 s0 = A[SPIN];
    msleep(100);
    report("a fork child's execve with a worker running: the program runs, the worker is gone",
           st == 3 << 8 && s0 == 0 && A[SPIN] == 0, st != 3 << 8 ? "the new program did not run" :
                                                               "its worker ran on in the parent's memory");
}

/* vfork (posix_spawn) from a process with another thread: the child shares
 * the parent's memory for real, and its end must leave the parent's other
 * threads alone. */
static int spinner2(void *arg)
{
    (void)arg;
    for (u64 i = 1; !A[SPIN2_STOP]; i++)
        A[SPIN2] = i;
    return 0;
}

static void case_vfork_with_threads(void)
{
    A[SPIN2] = A[SPIN2_STOP] = 0;
    u32 *ctid = map(4096);
    if (!ctid || run_thread(spinner2, 0, ctid) < 0) {
        report("vfork beside a running thread", 0, "no thread");
        return;
    }
    while (!A[SPIN2])
        msleep(1);
    i64 pid = sc(NR_clone, 0x4100 /* CLONE_VM | CLONE_VFORK */ | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0)
        sc(NR_exit_group, 4, 0, 0, 0, 0);
    int st = wait_child(pid);
    u64 s0 = A[SPIN2];
    msleep(50);
    int runs = A[SPIN2] != s0;
    A[SPIN2_STOP] = 1;
    if (runs)
        join(ctid);   /* (a thread that is gone would never clear it) */
    report("vfork beside a running thread: the child's end leaves that thread alone", st == 4 << 8 && runs,
           st != 4 << 8 ? "wrong exit status" : "the parent's other thread stopped");
}

/* ---- the controlling terminal ------------------------------------------------- */

static void case_dev_tty(void)
{
    i64 pid = fork1();
    if (pid == 0) {
        sc(NR_setsid, 0, 0, 0, 0, 0);
        i64 r = open_path("/dev/tty", O_RDWR);
        sc(NR_exit_group, r == -ENXIO ? 0 : 1, 0, 0, 0, 0);
    }
    report("no /dev/tty after setsid (ENXIO)", wait_child(pid) == 0, "it opened");

    i64 m = open_path("/dev/ptmx", O_RDWR | O_NOCTTY);
    int unlock = 0, n = -1;
    if (m < 0 || sc(NR_ioctl, m, TIOCSPTLCK, (i64)&unlock, 0, 0) || sc(NR_ioctl, m, TIOCGPTN, (i64)&n, 0, 0)) {
        report("/dev/tty is the session's pty", 0, "no pty");
        return;
    }
    char path[32];
    fmt_num(path, "/dev/pts/", n, "");
    pid = fork1();
    if (pid == 0) {
        set_handler(SIGHUP, SIG_IGN);   /* TIOCNOTTY by the session leader sends it */
        sc(NR_setsid, 0, 0, 0, 0, 0);
        i64 s = open_path(path, O_RDWR);
        if (s < 0 || sc(NR_ioctl, s, TIOCSCTTY, 0, 0, 0))
            sc(NR_exit_group, 2, 0, 0, 0, 0);
        i64 t = open_path("/dev/tty", O_RDWR);
        if (t < 0)
            sc(NR_exit_group, 3, 0, 0, 0, 0);
        sc(NR_write, t, (i64)"via-dev-tty\n", 12, 0, 0);
        if (sc(NR_ioctl, t, TIOCNOTTY, 0, 0, 0))
            sc(NR_exit_group, 4, 0, 0, 0, 0);
        i64 t2 = open_path("/dev/tty", O_RDWR);
        sc(NR_exit_group, t2 == -ENXIO ? 0 : 5, 0, 0, 0, 0);
    }
    int st = wait_child(pid);
    sc(NR_fcntl, m, F_SETFL, O_RDWR | O_NONBLOCK, 0, 0);
    char b[128];
    i64 got = sc(NR_read, m, (i64)b, sizeof(b), 0, 0);
    sc(NR_close, m, 0, 0, 0, 0);
    report("/dev/tty is the session's pty (TIOCSCTTY)", st != 2 << 8 && st != 3 << 8 && got > 0 && has(b, (u64)got, "via-dev-tty"),
           st == 3 << 8 ? "/dev/tty did not open" : "what was written to it did not reach the pty");
    report("TIOCNOTTY gives the terminal up: /dev/tty is ENXIO again", st == 0,
           st == 4 << 8 ? "TIOCNOTTY failed" : "/dev/tty still opened");
}

/* ---- resource limits ---------------------------------------------------------- */

typedef struct {
    u64 cur, max;
} rlim;

static void case_rlimits(void)
{
    rlim old, r, got, nf;
    sc(NR_getrlimit, RLIMIT_STACK, (i64)&old, 0, 0, 0);
    sc(NR_getrlimit, RLIMIT_NOFILE, (i64)&nf, 0, 0, 0);
    if (g_loader) {
        r.cur = 1 << 20;
        r.max = old.max;
        i64 set = sc(NR_setrlimit, RLIMIT_STACK, (i64)&r, 0, 0, 0);
        sc(NR_getrlimit, RLIMIT_STACK, (i64)&got, 0, 0, 0);
        rlim p1 = {0, 0}, p2 = {0, 0};
        sc(NR_prlimit64, 0, RLIMIT_STACK, 0, (i64)&p1, 0);
        sc(NR_prlimit64, sc(NR_getpid, 0, 0, 0, 0, 0), RLIMIT_STACK, 0, (i64)&p2, 0);
        report("setrlimit(RLIMIT_STACK) is kept (getrlimit, prlimit64)", set == 0 && got.cur == r.cur &&
               p1.cur == r.cur && p2.cur == r.cur && got.max == old.max, "it was not");
    } else {
        skip("setrlimit(RLIMIT_STACK) is kept", "plain qemu ignores RLIMIT_STACK");
    }
    r.cur = 32;
    r.max = nf.max;
    i64 set = sc(NR_setrlimit, RLIMIT_NOFILE, (i64)&r, 0, 0, 0);
    i64 pid = fork1();
    if (pid == 0) {
        rlim c, n;
        sc(NR_getrlimit, RLIMIT_STACK, (i64)&c, 0, 0, 0);
        sc(NR_getrlimit, RLIMIT_NOFILE, (i64)&n, 0, 0, 0);
        sc(NR_exit_group, (!g_loader || c.cur == 1 << 20) && n.cur == 32 ? 0 : 1, 0, 0, 0, 0);
    }
    report("a fork child has its parent's limits", set == 0 && wait_child(pid) == 0, "it had others");
    if (g_loader) {
        pid = fork1();
        if (pid == 0) {
            exec_self("rlimit", "x");
            sc(NR_exit_group, 2, 0, 0, 0, 0);
        }
        report("execve keeps the limits", wait_child(pid) == 0, "the new program had others");
    } else {
        skip("execve keeps the limits", "plain qemu runs no aarch64 execve");
    }
    sc(NR_setrlimit, RLIMIT_STACK, (i64)&old, 0, 0, 0);

    i64 d = sc(NR_dup3, 0, 40, 0, 0, 0);
    i64 f = sc(NR_fcntl, 0, F_DUPFD, 40, 0, 0);
    i64 fds[64];
    int nopen = 0;
    i64 last = 0;
    while (nopen < 64) {
        last = open_path("/dev/null", O_RDONLY);
        if (last < 0)
            break;
        fds[nopen++] = last;
    }
    int top_ok = 1;
    for (int i = 0; i < nopen; i++) {
        if (fds[i] >= 32)
            top_ok = 0;
        sc(NR_close, fds[i], 0, 0, 0, 0);
    }
    sc(NR_setrlimit, RLIMIT_NOFILE, (i64)&nf, 0, 0, 0);
    report("RLIMIT_NOFILE is enforced (EMFILE, EBADF, EINVAL)", set == 0 && d == -EBADF && f == -EINVAL &&
           last == -EMFILE && top_ok && nopen > 0, "a descriptor above the limit was given");
}

/* ---- thread names ------------------------------------------------------------- */

static int namer(void *arg)
{
    (void)arg;
    A[WORKER_TID] = (u64)sc(NR_gettid, 0, 0, 0, 0, 0);
    sc(NR_prctl, PR_SET_NAME, (i64)"pe-worker", 0, 0, 0);
    char b[64], path[64];
    fmt_num(path, "/proc/self/task/", (i64)A[WORKER_TID], "/comm");
    read_file(path, b, sizeof(b));
    char n[17] = {0};
    sc(NR_prctl, PR_GET_NAME, (i64)n, 0, 0, 0);
    A[NAME_OK] = same(b, "pe-worker\n") && same(n, "pe-worker");
    A[NAMED] = 1;
    while (!A[NAME_STOP])
        msleep(5);
    sc(NR_prctl, PR_GET_NAME, (i64)n, 0, 0, 0);
    A[NAME_OK] |= same(n, "renamed") ? 2 : 0;
    A[NAMED] = 2;
    return 0;
}

static void case_names(void)
{
    sc(NR_prctl, PR_SET_NAME, (i64)"pe-main", 0, 0, 0);
    u32 *ctid = map(4096);
    A[NAMED] = A[NAME_OK] = A[NAME_STOP] = 0;
    if (!ctid || run_thread(namer, 0, ctid) < 0) {
        report("PR_SET_NAME names the thread", 0, "no thread");
        return;
    }
    while (!A[NAMED])
        msleep(5);
    char b[64], path[64], n[17] = {0};
    read_file("/proc/self/comm", b, sizeof(b));
    sc(NR_prctl, PR_GET_NAME, (i64)n, 0, 0, 0);
    report("PR_SET_NAME in a thread names that thread, not the process",
           (A[NAME_OK] & 1) && same(b, "pe-main\n") && same(n, "pe-main"),
           !(A[NAME_OK] & 1) ? "the thread does not see its name" : "the process was renamed");
    fmt_num(path, "/proc/self/task/", (i64)A[WORKER_TID], "/comm");
    read_file(path, b, sizeof(b));
    i64 fd = open_path(path, O_WRONLY);
    i64 w = fd >= 0 ? sc(NR_write, fd, (i64)"renamed", 7, 0, 0) : fd;
    if (fd >= 0)
        sc(NR_close, fd, 0, 0, 0, 0);
    A[NAME_STOP] = 1;
    join(ctid);
    report("/proc/self/task/TID/comm reads and renames that thread", same(b, "pe-worker\n") && w == 7 && (A[NAME_OK] & 2),
           !same(b, "pe-worker\n") ? "it read another name" : "the rename did not reach the thread");
}

static void check(void)
{
    case_eventfd();
    case_signals();
    case_fork_child_thread_exit();
    case_fork_child_end_with_threads();
    case_fork_child_worker_exit_group();
    case_fork_child_exec_with_threads();
    case_vfork_with_threads();
    case_dev_tty();
    case_rlimits();
    case_names();
    if (fails) {
        put("proc-edge: ");
        putnum(fails);
        put(" problem(s)\n");
        sc(NR_exit_group, 1, 0, 0, 0, 0);
    }
    put("proc-edge: all ok\n");
    sc(NR_exit_group, 0, 0, 0, 0, 0);
}

/* ---- many short threads: each new host thread must find its own context
 * (the PC's table of contexts by host thread id) --------------------------- */

static int checker(void *arg)
{
    (void)arg;
    i64 me = sc(NR_gettid, 0, 0, 0, 0, 0);
    __atomic_add_fetch(&A[CHK_START], 1, __ATOMIC_SEQ_CST);
    while (!A[CHK_STOP]) {
        if (sc(NR_gettid, 0, 0, 0, 0, 0) != me)
            __atomic_add_fetch(&A[CHK_BAD], 1, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&A[CHK_N], 1, __ATOMIC_SEQ_CST);
        msleep(2);
    }
    return 0;
}

static int nothing(void *arg)
{
    (void)arg;
    return 0;
}

static void churn(void)
{
    for (int i = 0; i < 16; i++)
        if (run_thread(checker, 0, 0) < 0) {
            put("proc-edge: no thread\n");
            sc(NR_exit_group, 2, 0, 0, 0, 0);
        }
    while (A[CHK_START] < 16)
        msleep(1);
    u32 *ctid = map(4096);
    char *stack = map(64 << 10);
    for (int i = 0; i < 4200 && !A[CHK_BAD]; i++) {
        if (spawn(CLONE_THREAD_FLAGS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID, stack + (64 << 10), nothing, 0,
                  ctid) < 0)
            break;
        join(ctid);
    }
    A[CHK_STOP] = 1;
    msleep(20);
    put("proc-edge: churn: ");
    putnum((i64)A[CHK_BAD]);
    put(" wrong thread id(s) in ");
    putnum((i64)A[CHK_N]);
    put(" checks\n");
    sc(NR_exit_group, A[CHK_BAD] ? 1 : 0, 0, 0, 0, 0);
}

/* ---- a fault, with a thread pointer of its own (glibc's would be its TCB) */

static u64 g_tcb[64];

static void fault(void)
{
    for (int i = 0; i < 64; i++)
        g_tcb[i] = 0x1111111111111111UL * (u64)(i & 15);
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(&g_tcb[0]) : "memory");
    *(volatile int *)16 = 1;
    for (;;)
        ;
}

__attribute__((used)) void cmain(u64 *sp)
{
    i64 argc = (i64)sp[0];
    char **argv = (char **)(sp + 1);
    g_self = argv[0];
    A = map(4096);
    if (!A) {
        put("proc-edge: no memory\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    const char *mode = argc > 1 ? argv[1] : "check";
    static char uts[6 * 65];
    sc(NR_uname, (i64)uts, 0, 0, 0, 0);
    g_loader = has(uts + 2 * 65, 65, "ubuntu-ounce");
    if (same(mode, "execd"))
        sc(NR_exit_group, argc > 2 ? argv[2][0] - '0' : 0, 0, 0, 0, 0);
    if (same(mode, "rlimit")) {
        rlim c, n;
        sc(NR_getrlimit, RLIMIT_STACK, (i64)&c, 0, 0, 0);
        sc(NR_getrlimit, RLIMIT_NOFILE, (i64)&n, 0, 0, 0);
        sc(NR_exit_group, c.cur == 1 << 20 && n.cur == 32 ? 0 : 1, 0, 0, 0, 0);
    }
    if (same(mode, "churn"))
        churn();
    if (same(mode, "fault"))
        fault();
    if (same(mode, "nosys")) {
        for (int i = 0; i < 600; i++)
            sc(NR_bpf, 0, 0, 0, 0, 0);
        put("proc-edge: nosys done\n");
        sc(NR_exit_group, 0, 0, 0, 0, 0);
    }
    check();
}

__asm__(".text\n"
        ".global _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "    mov x0, sp\n"
        "    and sp, x0, #~15\n"
        "    bl cmain\n"
        "    b .\n");
