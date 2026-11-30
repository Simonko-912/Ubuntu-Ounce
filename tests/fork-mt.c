/* SPDX-License-Identifier: MIT
 *
 * fork from a multithreaded process, as Linux does it: the child has a copy
 * of the parent's memory, and the parent's other threads go on in theirs.
 * The loader runs the child on the forking thread in the parent's own
 * memory (proc.c), so it must hold the parent's other threads meanwhile,
 * or they would run on in memory the child's end copies back over.
 *
 * No libc: raw system calls, built as a static PIE with nothing to relocate
 * (tests-new/fork-mt-test.sh builds it with the NDK's clang), so that the
 * same binary also runs under plain qemu-aarch64 (Linux itself).
 *
 *   fork-mt check   every case below; prints "ok NAME" or "FAIL NAME: why",
 *                   then "fork-mt: all ok" (exit 0) or the count (exit 1)
 *   fork-mt quit    a child that sleeps for 100 s while one sibling spins
 *                   in its own code and one makes calls: for the quit
 *                   (AO_QUIT_AFTER, AO_QUIT_FREEZE)
 *   fork-mt quit-calls   the same with a child that makes calls without end
 *   fork-mt stdin   a thread waits in read() on stdin while another forks
 *                   (feed it "hello\n" about a second in)
 *   fork-mt bigfork a fork whose copy cannot be had (see bigfork_case)
 *   fork-mt exec    a sibling calls execve while the main thread forks
 *                   (it runs /mnt/sd/fork-mt execd)
 *   fork-mt mapshared  a MAP_SHARED page that held siblings read: the child
 *                   writes it and calls execve (/mnt/sd/fork-mt execd); the
 *                   parent and the siblings see the write, and no sibling
 *                   sees its own writes undone
 */
typedef unsigned long u64;
typedef long i64;

enum {
    NR_pipe2 = 59, NR_close = 57, NR_read = 63, NR_write = 64, NR_exit = 93, NR_exit_group = 94,
    NR_nanosleep = 101, NR_sched_yield = 124, NR_getppid = 173, NR_munmap = 215, NR_clone = 220, NR_execve = 221,
    NR_mmap = 222, NR_wait4 = 260,
};

#define CLONE_THREAD_FLAGS 0x50f00UL   /* VM FS FILES SIGHAND THREAD SYSVSEM */
#define SIGCHLD 17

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

/* A thread on its own stack: fn(arg), then exit. Returns its tid. */
i64 spawn(u64 flags, void *stack_top, int (*fn)(void *), void *arg);
__asm__(".text\n"
        ".global spawn\n"
        ".type spawn, %function\n"
        "spawn:\n"
        "    stp x2, x3, [x1, #-16]!\n"
        "    mov x2, #0\n"
        "    mov x3, #0\n"
        "    mov x4, #0\n"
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

static void msleep(i64 ms)
{
    i64 ts[2] = {ms / 1000, (ms % 1000) * 1000000};
    sc(NR_nanosleep, (i64)ts, 0, 0, 0, 0);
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

static int fails;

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

/* ---- shared state: one page, every thread's and the children's view -------- */

static volatile u64 *A;
enum {
    SPIN = 1,        /* the spinner's counter */
    SPIN_BACK = 2,   /* the spinner saw its own write undone */
    CHILD_ON = 4,    /* set by a child at its start (only Linux's copy, or the held loader's undone one) */
    CALLS = 6,       /* the caller's counter */
    PARENT_DONE = 8, /* the parent reaped the child */
    STOP = 9,        /* the threads end */
    MAP_LOST = 10,   /* a mapping made while the child ran was gone afterwards */
    MAPPER_SAW = 11, /* the mapper ran while the child ran */
    READ_N = 12,     /* the reader's read() result */
    READ_BAD = 13,   /* what it read was not there afterwards */
    READER_DONE = 14,
    TOGETHER = 20,   /* fork children running at once */
    MAX_TOGETHER = 21,
    UNDONE = 22,     /* a child's write that the parent must not see */
    FORKS_DONE = 24,
    FORK2_BAD = 25,
    STARTED = 30,    /* threads started */
    BUF = 64,        /* the reader's buffer (16 bytes) */
};

static int pfd[2];
static const char data16[17] = "HELLO-PIPE-DATA!";

/* Its own code only, no calls: Linux keeps it running in the parent while
 * a child runs; the loader must stop it (pause, or the PC's signal). */
static int spinner(void *arg)
{
    (void)arg;
    u64 mine = 0;
    int back = 0;
    __atomic_add_fetch(&A[STARTED], 1, __ATOMIC_SEQ_CST);
    while (!A[STOP]) {
        A[SPIN] = ++mine;
        /* Mostly reading: a copy-back is seen unless it lands between
         * the last read and the next write. */
        for (int i = 0; i < 1000; i++)
            if (A[SPIN] != mine)
                back = 1;
        if (back)
            A[SPIN_BACK] = 1;   /* again and again: a copy-back may still be under way */
    }
    return 0;
}

/* System calls in a loop: held in ao_dispatch. */
static int caller(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&A[STARTED], 1, __ATOMIC_SEQ_CST);
    while (!A[STOP]) {
        sc(NR_getppid, 0, 0, 0, 0, 0);
        A[CALLS]++;
    }
    return 0;
}

/* Waits in read() on a pipe that the child writes: held inside the call,
 * it must not copy the data into its buffer until the child is done. */
static int reader(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&A[STARTED], 1, __ATOMIC_SEQ_CST);
    i64 n = sc(NR_read, pfd[0], (i64)&A[BUF], 16, 0, 0);
    A[READ_N] = (u64)n;
    while (!A[PARENT_DONE])
        msleep(5);
    const char *b = (const char *)&A[BUF];
    for (int i = 0; i < 16; i++)
        if (n != 16 || b[i] != data16[i])
            A[READ_BAD] = 1;
    A[READER_DONE] = 1;
    return 0;
}

/* Maps memory if it ever runs while the child does: that mapping must
 * stay its own afterwards. What it finds is written once the child is
 * reaped (anything written while the child ran may be undone). */
static int mapper(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&A[STARTED], 1, __ATOMIC_SEQ_CST);
    while (!A[STOP]) {
        if (!A[CHILD_ON])
            continue;
        char *p = map(4096);
        if (p)
            p[0] = 'Z';
        while (!A[PARENT_DONE] && !A[STOP])
            ;
        A[MAPPER_SAW] = 1;
        /* write() checks the address: the mapping must still be there. */
        if (!p || sc(NR_write, pfd[1], (i64)p, 1, 0, 0) != 1) {
            A[MAP_LOST] = 1;
        } else {
            char c = 0;
            sc(NR_read, pfd[0], (i64)&c, 1, 0, 0);
            if (c != 'Z')
                A[MAP_LOST] = 1;
        }
        break;
    }
    while (!A[STOP])
        ;
    return 0;
}

/* Forks 20 children one after another; each must find itself the only
 * fork child running (it counts itself in the memory it sees). */
static int forker(void *arg)
{
    (void)arg;
    for (int i = 0; i < 20; i++) {
        i64 c = fork1();
        if (c == 0) {
            u64 n = __atomic_add_fetch(&A[TOGETHER], 1, __ATOMIC_SEQ_CST);
            msleep(5);
            sc(NR_exit_group, n == 1 ? 0 : 9, 0, 0, 0, 0);
        }
        if (c < 0 || wait_child(c) != 0)
            A[FORK2_BAD] = 1;
    }
    __atomic_add_fetch(&A[FORKS_DONE], 1, __ATOMIC_SEQ_CST);
    return 0;
}

static int run_thread(int (*fn)(void *))
{
    char *stack = map(256 << 10);
    if (!stack)
        return -1;
    return spawn(CLONE_THREAD_FLAGS, stack + (256 << 10), fn, 0) > 0 ? 0 : -1;
}

/* A child of fork in a multithreaded parent. */
static void child_main(void)
{
    A[CHILD_ON] = 1;
    A[UNDONE] = 0xdead;
    u64 s0 = A[SPIN], c0 = A[CALLS];
    msleep(300);
    /* The reader's data: on Linux the parent's reader gets it at once. */
    sc(NR_write, pfd[1], (i64)data16, 16, 0, 0);
    msleep(200);
    u64 s1 = A[SPIN], c1 = A[CALLS];
    /* A grandchild in the same memory, while the parent's threads stay held. */
    i64 g = fork1();
    if (g == 0) {
        A[UNDONE] = 0xbeef;
        char *p = map(8192);
        if (p)
            p[100] = 1;
        sc(NR_exit_group, A[SPIN] == s1 ? 0 : 5, 0, 0, 0, 0);
    }
    int gst = g > 0 ? wait_child(g) : -1;
    int code = 0;
    if (s0 != s1)
        code |= 1;   /* the spinner ran in the parent's memory */
    if (c0 != c1)
        code |= 2;   /* the caller ran */
    if (gst != 0)
        code |= 4;   /* the grandchild failed */
    if (A[UNDONE] != 0xdead)
        code |= 8;   /* the grandchild's write was not undone */
    char *own = map(4096);   /* the child's own mapping: gone when it is done */
    if (own)
        own[0] = 1;
    sc(NR_exit_group, code, 0, 0, 0, 0);
}

static void check(void)
{
    if (sc(NR_pipe2, (i64)pfd, 0, 0, 0, 0) < 0) {
        put("fork-mt: no pipe\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    if (run_thread(spinner) || run_thread(caller) || run_thread(reader) || run_thread(mapper)) {
        put("fork-mt: no thread\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    while (A[STARTED] < 4 || A[SPIN] < 1000 || A[CALLS] < 10)
        msleep(10);
    msleep(50);   /* (the reader is in its read() by now) */

    i64 pid = fork1();
    if (pid == 0)
        child_main();
    int st = wait_child(pid);
    A[PARENT_DONE] = 1;
    int code = st >= 0 && (st & 0x7f) == 0 ? (st >> 8) & 0xff : 0x100;
    report("fork in a multithreaded process: the child ends normally", code != 0x100, "it did not exit");
    report("the child sees no sibling running its own code", code == 0x100 || !(code & 1),
           "the child saw it run in the shared memory");
    report("the child sees no sibling making calls", code == 0x100 || !(code & 2),
           "the child saw it run in the shared memory");
    report("a grandchild forks and ends meanwhile", code == 0x100 || !(code & 4), "it failed");
    report("the grandchild's writes are undone for the child", code == 0x100 || !(code & 8), "they stayed");
    report("the child's writes are undone for the parent", A[UNDONE] == 0 && A[CHILD_ON] == 0,
           "the parent sees them");
    u64 s = A[SPIN];
    msleep(100);
    report("the spinner goes on after the child", A[SPIN] != s, "it stopped");
    for (int i = 0; i < 200 && !A[READER_DONE]; i++)
        msleep(10);
    report("the reader gets the child's data, and keeps it", A[READER_DONE] && !A[READ_BAD],
           A[READER_DONE] ? "its buffer lost what read() returned" : "read() never returned");
    report("the spinner's writes are never undone", !A[SPIN_BACK], "the copy-back undid them");
    report("no sibling runs in the child's copy (it would map memory there)", !A[MAPPER_SAW],
           "the mapper ran while the child ran");
    report("a mapping made meanwhile survives the child", !A[MAP_LOST], "it was freed under its thread");

    /* Two threads fork at once (the spinner and the caller still run):
     * their children run one after the other (the loader), or each in its
     * own copy (Linux): one at a time either way, as the children see it. */
    A[FORKS_DONE] = 0;
    if (run_thread(forker))
        A[FORK2_BAD] = 1;
    forker(0);
    for (int i = 0; i < 500 && A[FORKS_DONE] < 2; i++)
        msleep(10);
    report("two threads forking at once: one child at a time", A[FORKS_DONE] == 2 && !A[FORK2_BAD] && A[TOGETHER] == 0,
           A[FORKS_DONE] == 2 ? "children ran together, or failed" : "a forker never finished");

    A[STOP] = 1;
    msleep(50);
    if (fails) {
        put("fork-mt: ");
        putnum(fails);
        put(" problem(s)\n");
        sc(NR_exit_group, 1, 0, 0, 0, 0);
    }
    put("fork-mt: all ok\n");
    sc(NR_exit_group, 0, 0, 0, 0, 0);
}

static u64 now_ms(void)
{
    i64 ts[2] = {0, 0};
    sc(113 /* clock_gettime */, 1 /* CLOCK_MONOTONIC */, (i64)ts, 0, 0, 0);
    return (u64)ts[0] * 1000 + (u64)ts[1] / 1000000;
}

/* Waits in read() on stdin (the test feeds "hello\n" a second in). */
static int stdin_reader(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&A[STARTED], 1, __ATOMIC_SEQ_CST);
    i64 n = sc(NR_read, 0, (i64)&A[BUF], 16, 0, 0);
    while (!A[PARENT_DONE])
        msleep(5);
    const char *b = (const char *)&A[BUF];
    const char *want = "hello\n";
    for (int i = 0; i < 6; i++)
        if (n != 6 || b[i] != want[i])
            A[READ_BAD] = 1;
    A[READER_DONE] = 1;
    return 0;
}

/* A thread waits for input on the terminal while another forks: the fork
 * must not wait for the input, and the input must not be lost. */
static void stdin_case(void)
{
    if (run_thread(stdin_reader)) {
        put("fork-mt: no thread\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    while (A[STARTED] < 1)
        msleep(10);
    msleep(100);
    u64 t0 = now_ms();
    i64 pid = fork1();
    if (pid == 0) {
        u64 waited = now_ms() - t0;
        msleep(2000);   /* the input comes meanwhile */
        sc(NR_exit_group, waited < 500 ? 0 : 1, 0, 0, 0, 0);
    }
    int st = wait_child(pid);
    A[PARENT_DONE] = 1;
    for (int i = 0; i < 300 && !A[READER_DONE]; i++)
        msleep(10);
    report("a fork does not wait for a thread reading the terminal", st == 0, "it waited for the input");
    report("input that came while the child ran is kept", A[READER_DONE] && !A[READ_BAD],
           A[READER_DONE] ? "the reader's buffer lost it" : "read() never returned");
    put(fails ? "fork-mt: problem(s)\n" : "fork-mt: all ok\n");
    sc(NR_exit_group, fails ? 1 : 0, 0, 0, 0, 0);
}

/* M1: a fork whose copy of the writable memory does not fit (the test
 * limits the address space just above what the process has, so that 512
 * MiB more cannot be had) fails with ENOMEM, and leaves nothing behind: a
 * smaller fork works afterwards, and the quit finds no process left but
 * this one. It waits for a line on stdin before it forks (the test
 * measures the process meanwhile), and sleeps at the end (for the quit). */
static void bigfork_case(void)
{
    u64 len = 512UL << 20;
    char *p = map(len);
    if (!p) {
        put("fork-mt: no 512 MiB to begin with\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    p[0] = 1;
    p[len - 1] = 2;
    put("fork-mt: ready\n");
    char c;
    sc(NR_read, 0, (i64)&c, 1, 0, 0);
    i64 pid = fork1();
    if (pid == 0)
        sc(NR_exit_group, 0, 0, 0, 0, 0);
    if (pid > 0) {
        wait_child(pid);
        put("fork-mt: the big fork worked (the limit was not low enough)\n");
    } else if (pid == -12) {
        put("fork-mt: the big fork failed with ENOMEM\n");
    } else {
        put("fork-mt: the big fork failed: ");
        putnum(pid);
        put("\n");
    }
    sc(NR_munmap, (i64)p, (i64)len, 0, 0, 0);
    pid = fork1();
    if (pid == 0)
        sc(NR_exit_group, 7, 0, 0, 0, 0);
    int st = pid > 0 ? wait_child(pid) : -1;
    put(st == 7 << 8 ? "fork-mt: a small fork after it works\n" : "fork-mt: a small fork after it failed\n");
    msleep(100000);
    sc(NR_exit_group, 0, 0, 0, 0, 0);
}

/* A sibling calls execve while the main thread forks without end: on
 * Linux the exec ends the main thread at once; under the loader the exec
 * must wait (the sibling is held) while a fork child runs on the main
 * thread in the memory the exec gives up. The new program runs, and prints
 * "fork-mt: exec'd". */
static int execer(void *arg)
{
    (void)arg;
    msleep(200);
    static const char path[] = "/mnt/sd/fork-mt";
    static const char a0[] = "fork-mt", a1[] = "execd";
    const char *argv[3];
    argv[0] = a0;
    argv[1] = a1;
    argv[2] = 0;
    sc(NR_execve, (i64)path, (i64)argv, 0, 0, 0);
    put("fork-mt: execve failed\n");
    sc(NR_exit_group, 3, 0, 0, 0, 0);
    return 0;
}

static void exec_case(void)
{
    if (run_thread(execer)) {
        put("fork-mt: no thread\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    for (;;) {
        i64 c = fork1();
        if (c == 0)
            sc(NR_exit_group, 0, 0, 0, 0, 0);
        if (c > 0)
            wait_child(c);
    }
}

/* A shared page in a multithreaded parent: fork snapshots leave shared
 * memory out, so what the child writes there before execve stays, for the
 * parent and for its siblings, which read it while they are held (the
 * loader) or run (Linux). */
static volatile u64 *S;

static int sreader(void *arg)
{
    (void)arg;
    __atomic_add_fetch(&A[STARTED], 1, __ATOMIC_SEQ_CST);
    while (!A[STOP]) {
        if (S[0] == 0x5eed)
            A[MAPPER_SAW] = 1;   /* (reused: the sibling saw the child's write) */
    }
    return 0;
}

/* Under the loader (its uname's release), whose fork child calls execve
 * here; plain qemu-aarch64 could not run the program again. */
static int under_loader(void)
{
    static char u[6 * 65];
    sc(160 /* uname */, (i64)u, 0, 0, 0, 0);
    const char *r = u + 2 * 65;
    for (int i = 0; r[i] && r[i + 1] && r[i + 2] && r[i + 3] && r[i + 4]; i++)
        if (r[i] == 'o' && r[i + 1] == 'u' && r[i + 2] == 'n' && r[i + 3] == 'c' && r[i + 4] == 'e')
            return 1;
    return 0;
}

static void mapshared_case(void)
{
    i64 p = 0;
    {
        register i64 x8 __asm__("x8") = NR_mmap;
        register i64 x0 __asm__("x0") = 0;
        register i64 x1 __asm__("x1") = 4096;
        register i64 x2 __asm__("x2") = 3;      /* RW */
        register i64 x3 __asm__("x3") = 0x21;   /* SHARED|ANONYMOUS */
        register i64 x4 __asm__("x4") = -1;
        register i64 x5 __asm__("x5") = 0;
        __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
        p = x0;
    }
    if (p < 0 && p > -4096) {
        put("fork-mt: no shared memory\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    S = (volatile u64 *)p;
    if (run_thread(spinner) || run_thread(sreader)) {
        put("fork-mt: no thread\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    while (A[STARTED] < 2 || A[SPIN] < 1000)
        msleep(10);
    i64 pid = fork1();
    if (pid == 0) {
        S[0] = 0x5eed;
        S[1] = 42;
        A[UNDONE] = 0xdead;   /* private: undone for the parent */
        static const char path[] = "/mnt/sd/fork-mt";
        static const char a0[] = "fork-mt", a1[] = "execd";
        const char *argv[3];   /* (filled in at run time: nothing here is relocated) */
        argv[0] = a0;
        argv[1] = a1;
        argv[2] = 0;
        if (under_loader()) {
            sc(NR_execve, (i64)path, (i64)argv, 0, 0, 0);
            sc(NR_exit_group, 7, 0, 0, 0, 0);
        }
        sc(NR_exit_group, 0, 0, 0, 0, 0);
    }
    int st = wait_child(pid);
    report("a fork child writes a shared page and calls execve", st == 0, "it did not exit 0");
    report("the parent sees the child's write to shared memory", S[0] == 0x5eed && S[1] == 42, "it was undone");
    report("the child's write to private memory is undone for the parent", A[UNDONE] == 0, "it stayed");
    for (int i = 0; i < 200 && !A[MAPPER_SAW]; i++)
        msleep(10);
    report("a held sibling reads the child's write to shared memory", A[MAPPER_SAW] != 0, "it never saw it");
    report("the spinner's writes are never undone", !A[SPIN_BACK], "the copy-back undid them");
    A[STOP] = 1;
    msleep(50);
    if (fails) {
        put("fork-mt: ");
        putnum(fails);
        put(" problem(s)\n");
        sc(NR_exit_group, 1, 0, 0, 0, 0);
    }
    put("fork-mt: all ok\n");
    sc(NR_exit_group, 0, 0, 0, 0, 0);
}

/* For the quit: a child that sleeps (or, calls: one that makes system
 * calls without end, so that SIGKILL finds it as it enters one), a sibling
 * that spins, one that calls. */
static void quit_case(int calls)
{
    if (run_thread(spinner) || run_thread(caller)) {
        put("fork-mt: no thread\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    while (A[STARTED] < 2 || A[SPIN] < 1000)
        msleep(10);
    i64 pid = fork1();
    if (pid == 0) {
        put(calls ? "fork-mt: child calling\n" : "fork-mt: child sleeping\n");
        if (calls)
            for (;;)
                sc(NR_getppid, 0, 0, 0, 0, 0);
        msleep(100000);
        sc(NR_exit_group, 0, 0, 0, 0, 0);
    }
    wait_child(pid);
    put("fork-mt: child done\n");
    sc(NR_exit_group, 0, 0, 0, 0, 0);
}

__attribute__((used)) void cmain(u64 *sp)
{
    i64 argc = (i64)sp[0];
    char **argv = (char **)(sp + 1);
    A = map(4096);
    if (!A) {
        put("fork-mt: no memory\n");
        sc(NR_exit_group, 2, 0, 0, 0, 0);
    }
    const char *mode = argc > 1 ? argv[1] : "check";
    if (mode[0] == 'q')
        quit_case(mode[4] == '-');   /* quit, quit-calls */
    if (mode[0] == 's')
        stdin_case();
    if (mode[0] == 'b')
        bigfork_case();
    if (mode[0] == 'e' && mode[4] == 'd') {   /* execd: the program execer ran */
        put("fork-mt: exec'd\n");
        sc(NR_exit_group, 0, 0, 0, 0, 0);
    }
    if (mode[0] == 'e')
        exec_case();
    if (mode[0] == 'm')
        mapshared_case();
    check();
}

__asm__(".text\n"
        ".global _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "    mov x0, sp\n"
        "    and sp, x0, #~15\n"
        "    bl cmain\n"
        "    mov x0, #3\n"
        "    mov x8, #94\n"
        "    svc #0\n"
        ".size _start, . - _start\n");
