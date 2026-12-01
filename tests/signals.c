/* SPDX-License-Identifier: MIT
 *
 * signals: Linux's signals, child-exit notification (waitid, pidfds) and
 * the rest of loader/src/ksignal.c, as ubuntu-ounce must give them, checked
 * against Linux itself (plain qemu-aarch64) and then the loader
 * (tests/signals-test.sh).
 *
 * No libc: raw system calls, a static PIE with nothing to relocate (the
 * same build as tests/fork-mt.c), so the one binary runs under plain
 * qemu-aarch64 (Linux's answers) and under the PC loader (-d DIR mounts it
 * at /mnt/sd).
 *
 *   signals NAME        one case; prints "ok NAME" or "FAIL NAME: why"
 *   signals all         every case
 *   signals list        the names
 *   signals list-linux  the ones plain qemu-aarch64 can run: not those that
 *                       execve this program (qemu cannot run the aarch64
 *                       program a Linux execve starts), nor Syscall User
 *                       Dispatch (qemu hands that prctl to the PC's own
 *                       kernel), nor altstack (qemu reports SS_ONSTACK under
 *                       SS_AUTODISARM, where Linux reports neither), nor
 *                       SA_NOCLDWAIT (qemu does not give it to the PC's kernel,
 *                       so its children are not reaped at once), nor the
 *                       queue's limit (qemu keeps one of each signal itself),
 *                       nor clones whose exit signal is not SIGCHLD (qemu
 *                       refuses them)
 *   signals brk-exit    (hlt-exit, sud-exit) a trap, or a call that Syscall
 *                       User Dispatch blocks, with no handler: the program
 *                       must end by its signal, as pid 1 too
 *
 * Every case cleans up after itself (dispositions back to SIG_DFL, nothing
 * left pending), so that one failing case does not spoil the next. Waits
 * are bounded by the thread that makes system calls: a case never hangs.
 */
/* Every symbol is hidden: no GOT entry (a static PIE that nothing relocates). */
#pragma GCC visibility push(hidden)
typedef unsigned long u64;
typedef long i64;
typedef unsigned int u32;
typedef int i32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef short i16;

enum {
    NR_signalfd4 = 74, NR_pipe2 = 59, NR_close = 57, NR_read = 63, NR_write = 64, NR_ppoll = 73,
    NR_exit = 93, NR_exit_group = 94, NR_futex = 98, NR_nanosleep = 101, NR_getitimer = 102, NR_setitimer = 103,
    NR_timer_create = 107, NR_timer_gettime = 108, NR_timer_settime = 110, NR_timer_delete = 111,
    NR_clock_gettime = 113, NR_sched_yield = 124, NR_kill = 129, NR_tkill = 130, NR_tgkill = 131,
    NR_sigaltstack = 132, NR_rt_sigsuspend = 133, NR_rt_sigaction = 134, NR_rt_sigprocmask = 135,
    NR_rt_sigpending = 136, NR_rt_sigtimedwait = 137, NR_rt_sigqueueinfo = 138, NR_rt_sigreturn = 139,
    NR_getpid = 172, NR_getuid = 174, NR_gettid = 178, NR_munmap = 215, NR_clone = 220, NR_execve = 221,
    NR_mmap = 222, NR_wait4 = 260, NR_waitid = 95, NR_setpgid = 154, NR_rt_tgsigqueueinfo = 240,
    NR_pidfd_open = 434, NR_pidfd_send_signal = 424, NR_epoll_create1 = 20, NR_epoll_ctl = 21, NR_epoll_pwait = 22,
    NR_prctl = 167, NR_setsid = 157, NR_fcntl = 25, NR_timer_getoverrun = 109, NR_getppid = 173,
};

#define SIGINT 2
#define SIGKILL 9
#define SIGUSR1 10
#define SIGUSR2 12
#define SIGPIPE 13
#define SIGALRM 14
#define SIGCHLD 17
#define SIGCONT 18
#define SIGSTOP 19
#define SIGRT 40
#define SIGSYS 31

#define SA_NOCLDSTOP 1UL
#define SA_SIGINFO 4UL
#define SA_RESTORER 0x04000000UL
#define SA_ONSTACK 0x08000000UL
#define SA_RESTART 0x10000000UL
#define SA_NODEFER 0x40000000UL
#define SA_RESETHAND 0x80000000UL
#define SS_ONSTACK 1
#define SS_DISABLE 2
#define SS_AUTODISARM (1U << 31)

#define EINTR 4
#define EAGAIN 11
#define ENOSYS 38

#define CLONE_THREAD_FLAGS 0x50f00UL   /* VM FS FILES SIGHAND THREAD SYSVSEM */
#define BIT(s) (1UL << ((s) - 1))

/* ---- the basics ------------------------------------------------------------------- */

static i64 sc(i64 n, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f)
{
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    register i64 x4 __asm__("x4") = e;
    register i64 x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
    return x0;
}
#define S0(n) sc(n, 0, 0, 0, 0, 0, 0)
#define S1(n, a) sc(n, (i64)(a), 0, 0, 0, 0, 0)
#define S2(n, a, b) sc(n, (i64)(a), (i64)(b), 0, 0, 0, 0)
#define S3(n, a, b, c) sc(n, (i64)(a), (i64)(b), (i64)(c), 0, 0, 0)
#define S4(n, a, b, c, d) sc(n, (i64)(a), (i64)(b), (i64)(c), (i64)(d), 0, 0)
#define S6(n, a, b, c, d, e, f) sc(n, (i64)(a), (i64)(b), (i64)(c), (i64)(d), (i64)(e), (i64)(f))

void *memset(void *d, int c, u64 n)
{
    u8 *p = d;
    while (n--)
        *p++ = (u8)c;
    return d;
}
void *memcpy(void *d, const void *s, u64 n)
{
    u8 *p = d;
    const u8 *q = s;
    while (n--)
        *p++ = *q++;
    return d;
}

static u64 slen(const char *s)
{
    u64 n = 0;
    while (s[n])
        n++;
    return n;
}
static int seq(const char *a, const char *b)
{
    while (*a && *a == *b)
        a++, b++;
    return *a == *b;
}
static void out(const char *s) { S3(NR_write, 1, s, slen(s)); }
static void outn(i64 v)
{
    char b[24];
    int i = 23, neg = v < 0;
    u64 u = neg ? (u64)-v : (u64)v;
    b[i] = 0;
    do
        b[--i] = (char)('0' + u % 10);
    while (u /= 10);
    if (neg)
        b[--i] = '-';
    out(b + i);
}
static void outx(u64 v)
{
    char b[20];
    int i = 19;
    b[i] = 0;
    do
        b[--i] = "0123456789abcdef"[v & 15];
    while (v >>= 4);
    b[--i] = 'x';
    b[--i] = '0';
    out(b + i);
}

static int g_fail;
static const char *g_name;
/* The first failure of a case is the one reported. */
static char g_why[256];
static int g_bad;
static void why(const char *s)
{
    if (g_bad++)
        return;
    u64 n = slen(s);
    if (n > 200)
        n = 200;
    memcpy(g_why, s, n);
    g_why[n] = 0;
}
static void why2(const char *s, i64 v)
{
    if (g_bad)
        return;
    char b[256];
    u64 n = slen(s);
    if (n > 200)
        n = 200;
    memcpy(b, s, n);
    char d[24];
    int i = 23, neg = v < 0;
    u64 u = neg ? (u64)-v : (u64)v;
    d[i] = 0;
    do
        d[--i] = (char)('0' + u % 10);
    while (u /= 10);
    if (neg)
        d[--i] = '-';
    b[n++] = ' ';
    for (char *p = d + i; *p; p++)
        b[n++] = *p;
    b[n] = 0;
    why(b);
}
#define CHECK(c, msg)       \
    do {                    \
        if (!(c))           \
            why(msg);       \
    } while (0)
#define CHECKV(c, msg, v)   \
    do {                    \
        if (!(c))           \
            why2(msg, (i64)(v)); \
    } while (0)

static u64 now_ns(void)
{
    i64 ts[2];
    S2(NR_clock_gettime, 1, ts);
    return (u64)ts[0] * 1000000000ULL + (u64)ts[1];
}
static void sleep_ms(i64 ms)
{
    i64 ts[2] = {ms / 1000, (ms % 1000) * 1000000};
    /* again after an interruption: the caller wants the whole time */
    u64 end = now_ns() + (u64)ms * 1000000ULL;
    while (S2(NR_nanosleep, ts, 0) == -EINTR) {
        u64 n = now_ns();
        if (n >= end)
            break;
        ts[0] = (i64)((end - n) / 1000000000ULL);
        ts[1] = (i64)((end - n) % 1000000000ULL);
    }
}

/* ---- signals ----------------------------------------------------------------------- */

struct ksa {
    u64 handler, flags, restorer, mask;
};
typedef struct {
    i32 signo, err, code, pad;
    union {
        struct { i32 pid; u32 uid; i32 status; i32 pad2; i64 utime, stime; } c;
        struct { i32 tid; i32 overrun; u64 value; } t;
        u64 addr;
        u8 raw[112];
    } u;
} ksiginfo;

/* The handler returns through this unless a case says otherwise. */
void my_restorer(void);
__asm__(".text\n.global my_restorer\n.type my_restorer,%function\n.balign 16\nmy_restorer:\n"
        "    mov x8, #139\n    svc #0\n.size my_restorer, . - my_restorer\n");

static i64 set_sa(int sig, void *h, u64 flags, u64 mask)
{
    struct ksa a;
    a.handler = (u64)h;
    a.flags = flags | SA_RESTORER;
    a.restorer = (u64)(void *)my_restorer;
    a.mask = mask;
    return S4(NR_rt_sigaction, sig, &a, 0, 8);
}
/* glibc's way: no SA_RESTORER; the kernel's trampoline (the vDSO) returns. */
static i64 set_sa_norestorer(int sig, void *h, u64 flags, u64 mask)
{
    struct ksa a;
    a.handler = (u64)h;
    a.flags = flags & ~SA_RESTORER;
    a.restorer = 0;
    a.mask = mask;
    return S4(NR_rt_sigaction, sig, &a, 0, 8);
}
static void set_dfl(int sig)
{
    struct ksa a = {1, 0, 0, 0};   /* SIG_IGN drops what is pending */
    S4(NR_rt_sigaction, sig, &a, 0, 8);
    a.handler = 0;
    S4(NR_rt_sigaction, sig, &a, 0, 8);
}
static u64 get_mask(void)
{
    u64 m = 0;
    S4(NR_rt_sigprocmask, 0, 0, &m, 8);
    return m;
}
static void set_mask(u64 m) { S4(NR_rt_sigprocmask, 2, &m, 0, 8); }
static u64 pending(void)
{
    u64 m = 0;
    S2(NR_rt_sigpending, &m, 8);
    return m;
}
static i64 getpid_(void) { return S0(NR_getpid); }
static i64 gettid_(void) { return S0(NR_gettid); }
static i64 tgkill_(i64 tid, int sig) { return S3(NR_tgkill, getpid_(), tid, sig); }
static i64 kill_(i64 pid, int sig) { return S2(NR_kill, pid, sig); }

/* ---- threads ------------------------------------------------------------------------ */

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
        "1:  ldp x1, x0, [sp], #16\n"
        "    blr x1\n"
        "    mov x8, #93\n"
        "    svc #0\n"
        ".size spawn, . - spawn\n");

#define NSTACKS 8
static u8 g_stacks[NSTACKS][256 << 10] __attribute__((aligned(16)));
static int g_stack_next;
static volatile int g_tid_box[NSTACKS];

static i64 thread(int (*fn)(void *), void *arg)
{
    int i = g_stack_next++ % NSTACKS;
    return spawn(CLONE_THREAD_FLAGS, g_stacks[i] + sizeof(g_stacks[i]), fn, arg);
}

/* Waits (making calls: this is the thread the deadline belongs to) until
 * *p is nonzero or ms pass. 1 if it became nonzero. */
static int wait_for(volatile int *p, i64 ms)
{
    u64 end = now_ns() + (u64)ms * 1000000ULL;
    while (!*p) {
        if (now_ns() >= end)
            return 0;
        sleep_ms(5);
    }
    return 1;
}

/* ---- what a handler sees at entry -------------------------------------------------- */

/* h_entry: the first instructions of a handler, in assembly, so that the
 * registers the kernel set are seen before any C code: x0-x2, sp, x29, x30. */
struct capture {
    u64 x0, x1, x2, sp, x29, x30;
} cap;
void h_entry(void);
void h_c(int sig, ksiginfo *si, void *uc);
__asm__(".text\n.global h_entry\n.type h_entry,%function\nh_entry:\n"
        "    adrp x16, cap\n    add x16, x16, :lo12:cap\n"
        "    stp x0, x1, [x16, #0]\n    str x2, [x16, #16]\n"
        "    mov x17, sp\n    stp x17, x29, [x16, #24]\n    str x30, [x16, #40]\n"
        "    b h_c\n.size h_entry, . - h_entry\n");

static volatile int g_hits;
static volatile int g_sig;
static ksiginfo g_si;
static u8 g_frame[4800];     /* the whole frame as the handler found it */
static u64 g_mask_in;        /* the mask while the handler ran */
static u64 g_sp_in;
static volatile u64 g_set_x0 = 0;      /* nonzero: the handler sets the saved x0 to this */
static volatile u64 g_set_pc = 0;      /* nonzero: the handler sets the saved pc to this */
static volatile int g_raise_in = 0;    /* the handler sends its own signal again (once) */

void h_c(int sig, ksiginfo *si, void *uc)
{
    g_hits++;
    g_sig = sig;
    g_si = *si;
    memcpy(g_frame, si, sizeof(g_frame));
    g_mask_in = get_mask();
    u64 *mc = (u64 *)((u8 *)uc + 184);
    if (g_set_x0)
        mc[0] = g_set_x0;
    if (g_set_pc)
        mc[32] = g_set_pc;   /* regs[31] then sp at [31], pc at [32] */
    if (g_raise_in) {
        g_raise_in = 0;
        tgkill_(gettid_(), sig);
    }
}

/* kill_regs(pid, sig, out): every register set to a pattern, kill, then
 * every register stored to out (x0..x30 at out[0..30], q0..q31 after). The
 * label kill_regs_ret is the instruction after the svc. Patterns: x n is
 * 0x5a5a000000000000 + n (x8 is the call number), q n is the byte 0x40 + n
 * in all 16. */
u64 kill_regs(i64 pid, i64 sig, u64 *out);
extern u8 kill_regs_ret[];
__asm__(".text\n.global kill_regs\n.global kill_regs_ret\n.type kill_regs,%function\n.balign 16\nkill_regs:\n"
        "    stp x29, x30, [sp, #-176]!\n"
        "    mov x29, sp\n"
        "    stp x19, x20, [sp, #16]\n    stp x21, x22, [sp, #32]\n    stp x23, x24, [sp, #48]\n"
        "    stp x25, x26, [sp, #64]\n    stp x27, x28, [sp, #80]\n"
        "    stp d8, d9, [sp, #96]\n    stp d10, d11, [sp, #112]\n    stp d12, d13, [sp, #128]\n    stp d14, d15, [sp, #144]\n"
        "    str x2, [sp, #160]\n"
        "    movz x2, #0x5a5a, lsl #48\n"
        "    add x3, x2, #3\n    add x4, x2, #4\n    add x5, x2, #5\n    add x6, x2, #6\n    add x7, x2, #7\n"
        "    add x9, x2, #9\n    add x10, x2, #10\n    add x11, x2, #11\n    add x12, x2, #12\n    add x13, x2, #13\n"
        "    add x14, x2, #14\n    add x15, x2, #15\n    add x16, x2, #16\n    add x17, x2, #17\n    add x18, x2, #18\n"
        "    add x19, x2, #19\n    add x20, x2, #20\n    add x21, x2, #21\n    add x22, x2, #22\n    add x23, x2, #23\n"
        "    add x24, x2, #24\n    add x25, x2, #25\n    add x26, x2, #26\n    add x27, x2, #27\n    add x28, x2, #28\n"
        "    add x2, x2, #2\n"
        "    movi v0.16b, #0x40\n movi v1.16b, #0x41\n movi v2.16b, #0x42\n movi v3.16b, #0x43\n"
        "    movi v4.16b, #0x44\n movi v5.16b, #0x45\n movi v6.16b, #0x46\n movi v7.16b, #0x47\n"
        "    movi v8.16b, #0x48\n movi v9.16b, #0x49\n movi v10.16b, #0x4a\n movi v11.16b, #0x4b\n"
        "    movi v12.16b, #0x4c\n movi v13.16b, #0x4d\n movi v14.16b, #0x4e\n movi v15.16b, #0x4f\n"
        "    movi v16.16b, #0x50\n movi v17.16b, #0x51\n movi v18.16b, #0x52\n movi v19.16b, #0x53\n"
        "    movi v20.16b, #0x54\n movi v21.16b, #0x55\n movi v22.16b, #0x56\n movi v23.16b, #0x57\n"
        "    movi v24.16b, #0x58\n movi v25.16b, #0x59\n movi v26.16b, #0x5a\n movi v27.16b, #0x5b\n"
        "    movi v28.16b, #0x5c\n movi v29.16b, #0x5d\n movi v30.16b, #0x5e\n movi v31.16b, #0x5f\n"
        "    mov x8, #129\n"
        "    svc #0\n"
        "kill_regs_ret:\n"
        "    sub sp, sp, #768\n"
        "    stp x0, x1, [sp, #0]\n    stp x2, x3, [sp, #16]\n    stp x4, x5, [sp, #32]\n    stp x6, x7, [sp, #48]\n"
        "    stp x8, x9, [sp, #64]\n    stp x10, x11, [sp, #80]\n    stp x12, x13, [sp, #96]\n    stp x14, x15, [sp, #112]\n"
        "    stp x16, x17, [sp, #128]\n    stp x18, x19, [sp, #144]\n    stp x20, x21, [sp, #160]\n    stp x22, x23, [sp, #176]\n"
        "    stp x24, x25, [sp, #192]\n    stp x26, x27, [sp, #208]\n    stp x28, x29, [sp, #224]\n    str x30, [sp, #240]\n"
        "    add x9, sp, #256\n"
        "    stp q0, q1, [x9, #0]\n stp q2, q3, [x9, #32]\n stp q4, q5, [x9, #64]\n stp q6, q7, [x9, #96]\n"
        "    stp q8, q9, [x9, #128]\n stp q10, q11, [x9, #160]\n stp q12, q13, [x9, #192]\n stp q14, q15, [x9, #224]\n"
        "    stp q16, q17, [x9, #256]\n stp q18, q19, [x9, #288]\n stp q20, q21, [x9, #320]\n stp q22, q23, [x9, #352]\n"
        "    stp q24, q25, [x9, #384]\n stp q26, q27, [x9, #416]\n stp q28, q29, [x9, #448]\n stp q30, q31, [x9, #480]\n"
        "    ldr x9, [sp, #768 + 160]\n"
        "    mov x10, #0\n"
        "1:  ldr x11, [sp, x10]\n    str x11, [x9, x10]\n    add x10, x10, #8\n    cmp x10, #768\n    b.lo 1b\n"
        "    ldr x0, [sp, #0]\n"
        "    add sp, sp, #768\n"
        "    ldp x19, x20, [sp, #16]\n    ldp x21, x22, [sp, #32]\n    ldp x23, x24, [sp, #48]\n"
        "    ldp x25, x26, [sp, #64]\n    ldp x27, x28, [sp, #80]\n"
        "    ldp d8, d9, [sp, #96]\n    ldp d10, d11, [sp, #112]\n    ldp d12, d13, [sp, #128]\n    ldp d14, d15, [sp, #144]\n"
        "    ldp x29, x30, [sp], #176\n"
        "    ret\n"
        ".size kill_regs, . - kill_regs\n");

/* Checks a register dump (out[0..30] x, then q) against the patterns:
 * every x register but those in skip (a bit mask), every q register. */
static void check_regs(const u64 *o, u64 skip, const char *what)
{
    for (int n = 2; n <= 28; n++) {
        if (n == 8 || (skip >> n & 1))
            continue;
        if (o[n] != 0x5a5a000000000000UL + (u64)n) {
            char b[96];
            const char *w = what;
            u64 k = 0;
            while (*w && k < 60)
                b[k++] = *w++;
            const char *t = ": x register changed:";
            while (*t)
                b[k++] = *t++;
            b[k] = 0;
            why2(b, n);
            return;
        }
    }
    const u8 *q = (const u8 *)(o + 32);
    for (int n = 0; n < 32; n++)
        for (int i = 0; i < 16; i++)
            if (q[n * 16 + i] != 0x40 + n) {
                char b[96];
                const char *w = what;
                u64 k = 0;
                while (*w && k < 60)
                    b[k++] = *w++;
                const char *t = ": q register changed:";
                while (*t)
                    b[k++] = *t++;
                b[k] = 0;
                why2(b, n);
                return;
            }
}

/* ---- the cases ------------------------------------------------------------------- */

static void reset_capture(void)
{
    g_hits = 0;
    g_sig = 0;
    memset(&g_si, 0, sizeof(g_si));
    memset(&cap, 0, sizeof(cap));
    g_set_x0 = 0;
    g_set_pc = 0;
    g_raise_in = 0;
}

/* A signal to oneself runs its handler before kill returns; the frame is
 * Linux's rt_sigframe exactly. */
static void case_frame(void)
{
    reset_capture();
    u64 mask0 = BIT(SIGUSR2);
    set_mask(mask0);
    set_sa(SIGUSR1, (void *)h_entry, SA_SIGINFO, BIT(SIGALRM));
    static u64 o[96];
    u64 r = kill_regs(getpid_(), SIGUSR1, o);
    CHECK(g_hits == 1, "the handler did not run before kill returned");
    if (g_hits == 1) {
        CHECKV(r == 0, "kill returned", r);
        CHECK(g_sig == SIGUSR1 && cap.x0 == SIGUSR1, "x0 at the handler is not the signal");
        CHECKV(g_si.signo == SIGUSR1, "si_signo", g_si.signo);
        CHECKV(g_si.code == 0, "si_code (SI_USER 0)", g_si.code);
        CHECKV(g_si.u.c.pid == getpid_(), "si_pid", g_si.u.c.pid);
        CHECKV(g_si.u.c.uid == (u32)S0(NR_getuid), "si_uid", g_si.u.c.uid);
        u8 *f = g_frame;
        u64 info = cap.x1, uc = cap.x2;
        CHECK(info == cap.sp, "x1 (siginfo) is not the frame's start (sp)");
        CHECK(uc == info + 128, "x2 (ucontext) is not siginfo + 128");
        CHECK((cap.sp & 15) == 0, "sp at the handler is not 16-byte aligned");
        CHECK(cap.x30 == (u64)(void *)my_restorer, "x30 at the handler is not sa_restorer");
        CHECKV(cap.x29 == info + 4688, "x29 is not the frame record after a 4688-byte frame; off by",
               (i64)(cap.x29 - (info + 4688)));
        u64 *ucw = (u64 *)(f + 128);
        CHECK(ucw[0] == 0 && ucw[1] == 0, "uc_flags or uc_link not 0");
        CHECKV(*(i32 *)(f + 128 + 24) == SS_DISABLE, "uc_stack.ss_flags (no altstack: SS_DISABLE)",
               *(i32 *)(f + 128 + 24));
        CHECKV(*(u64 *)(f + 128 + 40) == mask0, "uc_sigmask is not the mask before delivery",
               (i64)*(u64 *)(f + 128 + 40));
        u64 *regs = (u64 *)(f + 128 + 184);
        CHECKV(regs[0] == 0 || regs[0] == r, "saved x0 (the call's result)", regs[0]);
        CHECKV(regs[8] == 129, "saved x8", regs[8]);
        for (int n = 3; n <= 28; n++)
            if (n != 8 && regs[n] != 0x5a5a000000000000UL + (u64)n) {
                why2("saved x register differs:", n);
                break;
            }
        CHECK(regs[32] == (u64)kill_regs_ret, "saved pc is not the instruction after the svc");
        u64 fr_fp = *(u64 *)(f + 4688), fr_lr = *(u64 *)(f + 4688 + 8);
        CHECK(fr_fp == regs[29], "frame record fp is not the interrupted x29");
        CHECK(fr_lr == regs[30], "frame record lr is not the interrupted x30");
        CHECK(regs[31] == info + 4688 + 16, "saved sp is not just above the frame record");
        CHECKV((regs[33] & ~0xf0000000UL) == 0, "saved pstate has more than NZCV", (i64)regs[33]);
        u32 *fp = (u32 *)(f + 592);
        CHECKV(fp[0] == 0x46508001, "fpsimd_context magic", fp[0]);
        CHECKV(fp[1] == 528, "fpsimd_context size", fp[1]);
        const u8 *vq = (const u8 *)(f + 592 + 16);
        for (int n = 0; n < 32; n++)
            if (vq[n * 16] != 0x40 + n || vq[n * 16 + 15] != 0x40 + n) {
                why2("fpsimd vreg not saved:", n);
                break;
            }
        u32 *end = (u32 *)(f + 592 + 528);
        CHECKV(end[0] == 0 && end[1] == 0, "no end marker after fpsimd_context; magic", end[0]);
        CHECKV(g_mask_in == (mask0 | BIT(SIGUSR1) | BIT(SIGALRM)), "mask in the handler",
               (i64)g_mask_in);
        CHECKV(get_mask() == mask0, "mask after the handler", (i64)get_mask());
        check_regs(o, 0, "after sigreturn");
        CHECKV(o[0] == 0, "x0 after", o[0]);
    }
    set_dfl(SIGUSR1);
    set_mask(0);
}

/* kill from a leaf function: x30 at its svc is its own return address, so
 * code that a handler's pc edit resumes at can return to its caller. */
i64 kill_leaf(i64 pid, i64 sig);
__asm__(".text\n.global kill_leaf\n.type kill_leaf,%function\n.balign 16\nkill_leaf:\n"
        "    mov x8, #129\n    svc #0\n    ret\n.size kill_leaf, . - kill_leaf\n");

/* sigreturn takes what the handler left in the frame: x0, and the pc. */
volatile int g_landed __attribute__((used));
void landing(void);
__asm__(".text\n.global landing\nlanding:\n    adrp x9, g_landed\n    mov w10, #1\n    str w10, [x9, :lo12:g_landed]\n"
        "    mov x0, #77\n    ret\n");
static void case_sigreturn_edit(void)
{
    reset_capture();
    set_sa(SIGUSR1, (void *)h_entry, SA_SIGINFO, 0);
    static u64 o[96];
    g_set_x0 = 4242;
    u64 r = kill_regs(getpid_(), SIGUSR1, o);
    CHECK(g_hits == 1, "the handler did not run");
    CHECKV(r == 4242, "x0 set in the frame did not come back; kill returned", r);
    check_regs(o, 0, "after sigreturn with x0 edited");
    /* pc edited: resume at landing (a function: returns 77 to kill's caller) */
    g_set_x0 = 0;
    g_landed = 0;
    g_set_pc = (u64)(void *)landing;
    i64 r2 = kill_leaf(getpid_(), SIGUSR1);
    CHECK(g_landed == 1, "pc set in the frame: did not resume there");
    CHECKV(r2 == 77, "pc set in the frame: result", r2);
    set_dfl(SIGUSR1);
}

/* SA_NODEFER: the handler can be interrupted by its own signal; without it
 * the second one waits for sigreturn. SA_RESETHAND: back to SIG_DFL. */
static volatile int g_depth, g_maxdepth;
static void h_nest(int sig)
{
    g_depth++;
    if (g_depth > g_maxdepth)
        g_maxdepth = g_depth;
    g_hits++;
    if (g_hits == 1)
        tgkill_(gettid_(), sig);
    g_depth--;
}
static void case_nodefer(void)
{
    g_hits = g_depth = g_maxdepth = 0;
    set_sa(SIGUSR1, (void *)h_nest, 0, 0);
    tgkill_(gettid_(), SIGUSR1);
    CHECKV(g_hits == 2, "without SA_NODEFER: handler runs", g_hits);
    CHECKV(g_maxdepth == 1, "without SA_NODEFER the second ran nested; depth", g_maxdepth);
    g_hits = g_depth = g_maxdepth = 0;
    set_sa(SIGUSR1, (void *)h_nest, SA_NODEFER, 0);
    tgkill_(gettid_(), SIGUSR1);
    CHECKV(g_hits == 2, "SA_NODEFER: handler runs", g_hits);
    CHECKV(g_maxdepth == 2, "SA_NODEFER: the second did not run nested; depth", g_maxdepth);
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_nest, SA_RESETHAND, 0);
    g_hits = 5;   /* no re-raise */
    tgkill_(gettid_(), SIGUSR1);
    struct ksa old;
    memset(&old, 0, sizeof(old));
    S4(NR_rt_sigaction, SIGUSR1, 0, &old, 8);
    CHECKV(g_hits == 6, "SA_RESETHAND: handler runs", g_hits);
    CHECKV(old.handler == 0, "SA_RESETHAND: disposition after", (i64)old.handler);
    set_dfl(SIGUSR1);
}

/* A blocked signal stays pending and runs when unblocked (in the
 * sigprocmask that unblocks it); a standard signal is kept once, a
 * real-time one each time, in order, with its value. */
static volatile int g_rt_n;
static volatile u64 g_rt_vals[8];
static void h_rt(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)uc;
    if (g_rt_n < 8)
        g_rt_vals[g_rt_n] = si->u.t.value;
    g_rt_n++;
}
static void case_queue(void)
{
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_nest, 0, 0);
    g_hits = 10;
    set_mask(BIT(SIGUSR1) | BIT(SIGRT));
    kill_(getpid_(), SIGUSR1);
    kill_(getpid_(), SIGUSR1);
    kill_(getpid_(), SIGUSR1);
    CHECKV(g_hits == 10, "a blocked signal ran", g_hits);
    CHECKV(pending() == BIT(SIGUSR1), "rt_sigpending", (i64)pending());
    g_rt_n = 0;
    set_sa(SIGRT, (void *)h_rt, SA_SIGINFO, 0);
    for (int i = 0; i < 3; i++) {
        ksiginfo si;
        memset(&si, 0, sizeof(si));
        si.signo = SIGRT;
        si.code = -1;   /* SI_QUEUE */
        si.u.c.pid = (i32)getpid_();
        si.u.c.uid = (u32)S0(NR_getuid);
        si.u.t.value = 100 + (u64)i;
        i64 r = S3(NR_rt_sigqueueinfo, getpid_(), SIGRT, &si);
        CHECKV(r == 0, "rt_sigqueueinfo", r);
    }
    set_mask(0);
    CHECKV(g_hits == 11, "a standard signal sent 3 times while blocked ran this many times (want 1):", g_hits - 10);
    CHECKV(g_rt_n == 3, "a real-time signal queued 3 times ran", g_rt_n);
    if (g_rt_n == 3)
        CHECK(g_rt_vals[0] == 100 && g_rt_vals[1] == 101 && g_rt_vals[2] == 102,
              "real-time values out of order or lost");
    set_dfl(SIGUSR1);
    set_dfl(SIGRT);
}

/* sigaltstack and SA_ONSTACK. */
static u8 g_alt[64 << 10] __attribute__((aligned(16)));
static volatile u64 g_alt_sp;
static volatile i32 g_alt_flags_in;
static void h_alt(int sig)
{
    (void)sig;
    u64 sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    g_alt_sp = sp;
    struct { u64 sp; i32 flags; i32 pad; u64 size; } cur;
    memset(&cur, 0, sizeof(cur));
    S2(NR_sigaltstack, 0, &cur);
    g_alt_flags_in = cur.flags;
    g_hits++;
}
static void case_altstack(void)
{
    g_hits = 0;
    struct { u64 sp; i32 flags; i32 pad; u64 size; } ss, old;
    /* (filled in at run time: a constant initializer holding an address
     * would be a relocated template, and nothing relocates this program) */
    memset(&ss, 0, sizeof(ss));
    ss.sp = (u64)g_alt;
    __asm__ volatile("" : "+m"(ss));
    ss.size = sizeof(g_alt);
    i64 r = S2(NR_sigaltstack, &ss, 0);
    CHECKV(r == 0, "sigaltstack", r);
    memset(&old, 0, sizeof(old));
    S2(NR_sigaltstack, 0, &old);
    CHECK(old.sp == (u64)g_alt && old.size == sizeof(g_alt) && old.flags == 0, "sigaltstack does not read back");
    set_sa(SIGUSR1, (void *)h_alt, SA_ONSTACK, 0);
    tgkill_(gettid_(), SIGUSR1);
    CHECK(g_hits == 1, "the handler did not run");
    CHECK(g_alt_sp >= (u64)g_alt && g_alt_sp < (u64)g_alt + sizeof(g_alt), "SA_ONSTACK: the handler is not on the altstack");
    CHECKV(g_alt_flags_in == SS_ONSTACK, "sigaltstack in the handler: ss_flags", g_alt_flags_in);
    /* without SA_ONSTACK: the thread's own stack */
    set_sa(SIGUSR1, (void *)h_alt, 0, 0);
    tgkill_(gettid_(), SIGUSR1);
    CHECK(!(g_alt_sp >= (u64)g_alt && g_alt_sp < (u64)g_alt + sizeof(g_alt)), "without SA_ONSTACK: on the altstack");
    /* SS_AUTODISARM: disabled while the handler runs */
    ss.flags = (i32)SS_AUTODISARM;
    S2(NR_sigaltstack, &ss, 0);
    set_sa(SIGUSR1, (void *)h_alt, SA_ONSTACK, 0);
    tgkill_(gettid_(), SIGUSR1);
    CHECKV(g_alt_flags_in == SS_DISABLE, "SS_AUTODISARM: ss_flags in the handler", g_alt_flags_in);
    ss.flags = SS_DISABLE;
    S2(NR_sigaltstack, &ss, 0);
    set_dfl(SIGUSR1);
}

/* A thread that never makes a system call (a pure loop) gets its signal:
 * its handler runs on it, with the loop's pc in the frame, and every
 * register (x16 and x17 too) is the same after the handler returns. */
u64 spin_regs(volatile int *flag, u64 *out);
extern u8 spin_loop[], spin_loop_end[];
__asm__(".text\n.global spin_regs\n.global spin_loop\n.global spin_loop_end\n.type spin_regs,%function\n.balign 16\nspin_regs:\n"
        "    stp x29, x30, [sp, #-176]!\n"
        "    mov x29, sp\n"
        "    stp x19, x20, [sp, #16]\n    stp x21, x22, [sp, #32]\n    stp x23, x24, [sp, #48]\n"
        "    stp x25, x26, [sp, #64]\n    stp x27, x28, [sp, #80]\n"
        "    stp d8, d9, [sp, #96]\n    stp d10, d11, [sp, #112]\n    stp d12, d13, [sp, #128]\n    stp d14, d15, [sp, #144]\n"
        "    str x1, [sp, #160]\n"
        "    movz x2, #0x5a5a, lsl #48\n"
        "    add x3, x2, #3\n    add x4, x2, #4\n    add x5, x2, #5\n    add x6, x2, #6\n    add x7, x2, #7\n"
        "    add x8, x2, #8\n    add x9, x2, #9\n    add x10, x2, #10\n    add x11, x2, #11\n    add x12, x2, #12\n"
        "    add x13, x2, #13\n    add x14, x2, #14\n    add x15, x2, #15\n    add x16, x2, #16\n    add x17, x2, #17\n"
        "    add x18, x2, #18\n    add x19, x2, #19\n    add x20, x2, #20\n    add x21, x2, #21\n    add x22, x2, #22\n"
        "    add x23, x2, #23\n    add x24, x2, #24\n    add x25, x2, #25\n    add x26, x2, #26\n    add x27, x2, #27\n"
        "    add x28, x2, #28\n    add x2, x2, #2\n"
        "    movi v0.16b, #0x40\n movi v1.16b, #0x41\n movi v2.16b, #0x42\n movi v3.16b, #0x43\n"
        "    movi v4.16b, #0x44\n movi v5.16b, #0x45\n movi v6.16b, #0x46\n movi v7.16b, #0x47\n"
        "    movi v8.16b, #0x48\n movi v9.16b, #0x49\n movi v10.16b, #0x4a\n movi v11.16b, #0x4b\n"
        "    movi v12.16b, #0x4c\n movi v13.16b, #0x4d\n movi v14.16b, #0x4e\n movi v15.16b, #0x4f\n"
        "    movi v16.16b, #0x50\n movi v17.16b, #0x51\n movi v18.16b, #0x52\n movi v19.16b, #0x53\n"
        "    movi v20.16b, #0x54\n movi v21.16b, #0x55\n movi v22.16b, #0x56\n movi v23.16b, #0x57\n"
        "    movi v24.16b, #0x58\n movi v25.16b, #0x59\n movi v26.16b, #0x5a\n movi v27.16b, #0x5b\n"
        "    movi v28.16b, #0x5c\n movi v29.16b, #0x5d\n movi v30.16b, #0x5e\n movi v31.16b, #0x5f\n"
        "spin_loop:\n"
        "    ldr w1, [x0]\n"
        "    cbz w1, spin_loop\n"
        "spin_loop_end:\n"
        "    sub sp, sp, #768\n"
        "    stp x0, x1, [sp, #0]\n    stp x2, x3, [sp, #16]\n    stp x4, x5, [sp, #32]\n    stp x6, x7, [sp, #48]\n"
        "    stp x8, x9, [sp, #64]\n    stp x10, x11, [sp, #80]\n    stp x12, x13, [sp, #96]\n    stp x14, x15, [sp, #112]\n"
        "    stp x16, x17, [sp, #128]\n    stp x18, x19, [sp, #144]\n    stp x20, x21, [sp, #160]\n    stp x22, x23, [sp, #176]\n"
        "    stp x24, x25, [sp, #192]\n    stp x26, x27, [sp, #208]\n    stp x28, x29, [sp, #224]\n    str x30, [sp, #240]\n"
        "    add x9, sp, #256\n"
        "    stp q0, q1, [x9, #0]\n stp q2, q3, [x9, #32]\n stp q4, q5, [x9, #64]\n stp q6, q7, [x9, #96]\n"
        "    stp q8, q9, [x9, #128]\n stp q10, q11, [x9, #160]\n stp q12, q13, [x9, #192]\n stp q14, q15, [x9, #224]\n"
        "    stp q16, q17, [x9, #256]\n stp q18, q19, [x9, #288]\n stp q20, q21, [x9, #320]\n stp q22, q23, [x9, #352]\n"
        "    stp q24, q25, [x9, #384]\n stp q26, q27, [x9, #416]\n stp q28, q29, [x9, #448]\n stp q30, q31, [x9, #480]\n"
        "    ldr x9, [sp, #768 + 160]\n"
        "    mov x10, #0\n"
        "1:  ldr x11, [sp, x10]\n    str x11, [x9, x10]\n    add x10, x10, #8\n    cmp x10, #768\n    b.lo 1b\n"
        "    add sp, sp, #768\n"
        "    ldp x19, x20, [sp, #16]\n    ldp x21, x22, [sp, #32]\n    ldp x23, x24, [sp, #48]\n"
        "    ldp x25, x26, [sp, #64]\n    ldp x27, x28, [sp, #80]\n"
        "    ldp d8, d9, [sp, #96]\n    ldp d10, d11, [sp, #112]\n    ldp d12, d13, [sp, #128]\n    ldp d14, d15, [sp, #144]\n"
        "    ldp x29, x30, [sp], #176\n"
        "    mov x0, #0\n"
        "    ret\n"
        ".size spin_regs, . - spin_regs\n");

static volatile int g_spin_flag, g_spin_done, g_spin_tid;
static u64 g_spin_out[96];
static volatile u64 g_async_pc, g_async_regs16, g_async_tid;
static void h_async(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)si;
    u64 *mc = (u64 *)((u8 *)uc + 184);
    g_async_pc = mc[32];
    g_async_regs16 = mc[16];
    g_async_tid = (u64)gettid_();
    g_hits++;
    g_spin_flag = 1;
}
static int spinner(void *a)
{
    (void)a;
    g_spin_tid = (int)gettid_();
    spin_regs(&g_spin_flag, g_spin_out);
    g_spin_done = 1;
    return 0;
}
static void case_async(void)
{
    g_hits = 0;
    g_spin_flag = g_spin_done = g_spin_tid = 0;
    g_async_pc = 0;
    set_sa(SIGUSR2, (void *)h_async, SA_SIGINFO, 0);
    thread(spinner, 0);
    wait_for(&g_spin_tid, 2000);
    sleep_ms(100);   /* let it spin */
    tgkill_(g_spin_tid, SIGUSR2);
    int got = wait_for(&g_spin_done, 3000);
    if (!got) {
        why("a thread in a loop without system calls did not get its signal within 3 s");
        g_spin_flag = 1;   /* let it go */
        wait_for(&g_spin_done, 2000);
    } else {
        CHECKV(g_hits == 1, "handler runs", g_hits);
        CHECK(g_async_tid == (u64)g_spin_tid, "the handler did not run on the target thread");
        CHECK(g_async_pc >= (u64)spin_loop && g_async_pc < (u64)spin_loop_end, "saved pc is not in the loop");
        CHECK(g_async_regs16 == 0x5a5a000000000010UL, "saved x16 is not the loop's");
        check_regs(g_spin_out, 1UL << 1, "after an asynchronous handler");
    }
    set_dfl(SIGUSR2);
}

/* tgkill names a thread: the handler runs there. */
static volatile int g_tk_tid, g_tk_go;
static volatile i64 g_tk_seen;
static void h_tk(int sig)
{
    (void)sig;
    g_tk_seen = gettid_();
}
static int tk_waiter(void *a)
{
    (void)a;
    g_tk_tid = (int)gettid_();
    while (!g_tk_go)
        sleep_ms(5);
    return 0;
}
static void case_tgkill(void)
{
    g_tk_tid = g_tk_go = 0;
    g_tk_seen = 0;
    set_sa(SIGUSR1, (void *)h_tk, 0, 0);
    thread(tk_waiter, 0);
    wait_for(&g_tk_tid, 2000);
    tgkill_(g_tk_tid, SIGUSR1);
    for (int i = 0; i < 200 && !g_tk_seen; i++)
        sleep_ms(5);
    CHECK(g_tk_seen != 0, "the handler did not run");
    CHECKV(g_tk_seen == g_tk_tid, "the handler ran on another thread than the one named; tid", g_tk_seen);
    g_tk_go = 1;
    sleep_ms(50);
    set_dfl(SIGUSR1);
}

/* A read blocked on a pipe: SA_RESTART carries on, without it EINTR. */
static int g_pfd[2];
static volatile int g_rd_tid, g_rd_done;
static volatile i64 g_rd_ret;
static int reader(void *a)
{
    (void)a;
    char b[8];
    g_rd_tid = (int)gettid_();
    g_rd_ret = S3(NR_read, g_pfd[0], b, sizeof(b));
    g_rd_done = 1;
    return 0;
}
static void h_count(int sig)
{
    (void)sig;
    g_hits++;
}
static void restart_case(u64 flags, const char *what)
{
    (void)what;
    g_hits = 0;
    g_rd_tid = g_rd_done = 0;
    g_rd_ret = 12345;
    S2(NR_pipe2, g_pfd, 0);
    set_sa(SIGUSR1, (void *)h_count, flags, 0);
    thread(reader, 0);
    wait_for(&g_rd_tid, 2000);
    sleep_ms(150);   /* it is in read */
    tgkill_(g_rd_tid, SIGUSR1);
    sleep_ms(200);
    S3(NR_write, g_pfd[1], "x", 1);
    wait_for(&g_rd_done, 2000);
    if (flags & SA_RESTART) {
        CHECKV(g_hits == 1, "SA_RESTART read: handler runs", g_hits);
        CHECKV(g_rd_ret == 1, "SA_RESTART: the read did not carry on; it returned", g_rd_ret);
    } else {
        CHECKV(g_hits == 1, "read without SA_RESTART: handler runs", g_hits);
        CHECKV(g_rd_ret == -EINTR, "without SA_RESTART: the read returned", g_rd_ret);
    }
    S1(NR_close, g_pfd[0]);
    S1(NR_close, g_pfd[1]);
    set_dfl(SIGUSR1);
}
static void case_restart(void) { restart_case(SA_RESTART, "restart"); }
static void case_eintr(void) { restart_case(0, "eintr"); }

/* poll is never restarted: EINTR whatever SA_RESTART says. */
static volatile int g_pl_tid, g_pl_done;
static volatile i64 g_pl_ret;
static int poller(void *a)
{
    (void)a;
    struct { i32 fd; i16 ev, rev; } p = {g_pfd[0], 1, 0};
    g_pl_tid = (int)gettid_();
    g_pl_ret = S4(NR_ppoll, &p, 1, 0, 0);
    g_pl_done = 1;
    return 0;
}
static void case_poll_eintr(void)
{
    g_hits = 0;
    g_pl_tid = g_pl_done = 0;
    S2(NR_pipe2, g_pfd, 0);
    set_sa(SIGUSR1, (void *)h_count, SA_RESTART, 0);
    thread(poller, 0);
    wait_for(&g_pl_tid, 2000);
    sleep_ms(150);
    tgkill_(g_pl_tid, SIGUSR1);
    if (!wait_for(&g_pl_done, 1000)) {
        why("ppoll was not interrupted (want EINTR, SA_RESTART or not)");
        S3(NR_write, g_pfd[1], "x", 1);
        wait_for(&g_pl_done, 2000);
    } else {
        CHECKV(g_hits == 1, "handler runs", g_hits);
        CHECKV(g_pl_ret == -EINTR, "ppoll returned", g_pl_ret);
    }
    S1(NR_close, g_pfd[0]);
    S1(NR_close, g_pfd[1]);
    set_dfl(SIGUSR1);
}

/* nanosleep: EINTR and the time left. */
static volatile int g_ns_tid, g_ns_done;
static volatile i64 g_ns_ret, g_ns_rem_s, g_ns_rem_ns;
static int sleeper(void *a)
{
    (void)a;
    i64 req[2] = {2, 0}, rem[2] = {-1, -1};
    g_ns_tid = (int)gettid_();
    g_ns_ret = S2(NR_nanosleep, req, rem);
    g_ns_rem_s = rem[0];
    g_ns_rem_ns = rem[1];
    g_ns_done = 1;
    return 0;
}
static void case_nanosleep(void)
{
    g_hits = 0;
    g_ns_tid = g_ns_done = 0;
    set_sa(SIGUSR1, (void *)h_count, SA_RESTART, 0);
    thread(sleeper, 0);
    wait_for(&g_ns_tid, 2000);
    sleep_ms(200);
    tgkill_(g_ns_tid, SIGUSR1);
    wait_for(&g_ns_done, 3000);
    CHECKV(g_hits == 1, "handler runs", g_hits);
    CHECKV(g_ns_ret == -EINTR, "nanosleep returned", g_ns_ret);
    i64 left_ms = g_ns_rem_s * 1000 + g_ns_rem_ns / 1000000;
    CHECKV(left_ms > 1000 && left_ms < 1950, "the time left (ms) is not about 1800", left_ms);
    set_dfl(SIGUSR1);
}

/* futex: FUTEX_WAIT without a timeout restarts under SA_RESTART. */
static volatile u32 g_fx;
static volatile int g_fx_tid, g_fx_done;
static volatile i64 g_fx_ret;
static int fwaiter(void *a)
{
    (void)a;
    g_fx_tid = (int)gettid_();
    g_fx_ret = S4(NR_futex, &g_fx, 128 /* WAIT_PRIVATE */, 0, 0);
    g_fx_done = 1;
    return 0;
}
static void futex_case(u64 flags)
{
    g_hits = 0;
    g_fx = 0;
    g_fx_tid = g_fx_done = 0;
    g_fx_ret = 12345;
    set_sa(SIGUSR1, (void *)h_count, flags, 0);
    thread(fwaiter, 0);
    wait_for(&g_fx_tid, 2000);
    sleep_ms(150);
    tgkill_(g_fx_tid, SIGUSR1);
    sleep_ms(200);
    int early = g_fx_done;
    g_fx = 1;
    S3(NR_futex, &g_fx, 129 /* WAKE_PRIVATE */, 1);
    wait_for(&g_fx_done, 2000);
    CHECKV(g_hits == 1, "handler runs", g_hits);
    if (flags & SA_RESTART) {
        CHECK(!early, "SA_RESTART futex wait ended at the signal");
        CHECKV(g_fx_ret == 0, "SA_RESTART futex wait returned", g_fx_ret);
    } else {
        CHECKV(g_fx_ret == -EINTR, "futex wait without SA_RESTART returned", g_fx_ret);
    }
    set_dfl(SIGUSR1);
}
static void case_futex_restart(void) { futex_case(SA_RESTART); }
static void case_futex_eintr(void) { futex_case(0); }

/* rt_sigsuspend: waits with a mask of its own, returns EINTR after the
 * handler, and the old mask is back. */
static volatile int g_kicker_ms;
static volatile i64 g_kick_tid;
static volatile int g_kick_sig;
static int kicker(void *a)
{
    (void)a;
    sleep_ms(g_kicker_ms);
    tgkill_(g_kick_tid, g_kick_sig);
    return 0;
}
static void case_sigsuspend(void)
{
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_count, 0, 0);
    set_mask(BIT(SIGUSR1) | BIT(SIGUSR2));
    g_kicker_ms = 150;
    g_kick_tid = gettid_();
    g_kick_sig = SIGUSR1;
    thread(kicker, 0);
    u64 empty = BIT(SIGUSR2);
    u64 t0 = now_ns();
    i64 r = S2(NR_rt_sigsuspend, &empty, 8);
    u64 dt = (now_ns() - t0) / 1000000;
    CHECKV(r == -EINTR, "rt_sigsuspend returned", r);
    CHECKV(g_hits == 1, "handler runs", g_hits);
    CHECKV(dt >= 100 && dt < 1000, "rt_sigsuspend waited (ms)", (i64)dt);
    CHECKV(get_mask() == (BIT(SIGUSR1) | BIT(SIGUSR2)), "mask after", (i64)get_mask());
    set_mask(0);
    set_dfl(SIGUSR1);
}

/* rt_sigtimedwait takes a blocked signal without its handler; times out. */
static void case_sigtimedwait(void)
{
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_count, 0, 0);
    set_mask(BIT(SIGUSR1));
    g_kicker_ms = 100;
    g_kick_tid = gettid_();
    g_kick_sig = SIGUSR1;
    thread(kicker, 0);
    u64 set = BIT(SIGUSR1);
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    i64 ts[2] = {2, 0};
    i64 r = S4(NR_rt_sigtimedwait, &set, &si, ts, 8);
    CHECKV(r == SIGUSR1, "rt_sigtimedwait returned", r);
    CHECKV(si.signo == SIGUSR1 && si.code == -6, "siginfo (SI_TKILL -6) code", si.code);
    CHECKV(g_hits == 0, "the handler ran too", g_hits);
    i64 ts2[2] = {0, 100000000};
    r = S4(NR_rt_sigtimedwait, &set, &si, ts2, 8);
    CHECKV(r == -EAGAIN, "rt_sigtimedwait with nothing to take returned", r);
    set_mask(0);
    set_dfl(SIGUSR1);
}

/* signalfd: a blocked signal read as a 128-byte record. */
static void case_signalfd(void)
{
    set_mask(BIT(SIGUSR1));
    u64 m = BIT(SIGUSR1);
    i64 fd = S4(NR_signalfd4, -1, &m, 8, 0x800 /* SFD_NONBLOCK */);
    CHECKV(fd >= 0, "signalfd4", fd);
    if (fd >= 0) {
        u8 b[128];
        i64 r = S3(NR_read, fd, b, sizeof(b));
        CHECKV(r == -EAGAIN, "empty signalfd read", r);
        kill_(getpid_(), SIGUSR1);
        r = S3(NR_read, fd, b, sizeof(b));
        CHECKV(r == 128, "signalfd read", r);
        if (r == 128) {
            CHECKV(*(u32 *)b == SIGUSR1, "ssi_signo", *(u32 *)b);
            CHECKV(*(i32 *)(b + 8) == 0, "ssi_code", *(i32 *)(b + 8));
            CHECKV(*(u32 *)(b + 12) == (u32)getpid_(), "ssi_pid", *(u32 *)(b + 12));
        }
        CHECKV(pending() == 0, "still pending after the read", (i64)pending());
        S1(NR_close, fd);
    }
    set_mask(0);
}

/* setitimer(ITIMER_REAL): SIGALRM. glibc's alarm() is this. */
static void case_itimer(void)
{
    g_hits = 0;
    set_sa(SIGALRM, (void *)h_count, 0, 0);
    i64 it[4] = {0, 0, 0, 150000};   /* interval 0, value 150 ms (timeval) */
    i64 r = S3(NR_setitimer, 0, it, 0);
    CHECKV(r == 0, "setitimer", r);
    i64 cur[4] = {-1, -1, -1, -1};
    S2(NR_getitimer, 0, cur);
    CHECK(cur[2] == 0 && cur[3] > 0 && cur[3] <= 150000, "getitimer does not show the time left");
    u64 t0 = now_ns();
    while (!g_hits && now_ns() - t0 < 1500000000ULL)
        sleep_ms(10);
    CHECK(g_hits == 1, "no SIGALRM within 1.5 s of a 150 ms timer");
    set_dfl(SIGALRM);
}

/* timer_create with SIGEV_SIGNAL: si_code SI_TIMER and the value. */
static volatile u64 g_tm_value;
static volatile i32 g_tm_code;
static void h_tm(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)uc;
    g_tm_value = si->u.t.value;
    g_tm_code = si->code;
    g_hits++;
}
static void case_timer_create(void)
{
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_tm, SA_SIGINFO, 0);
    struct { u64 value; i32 signo, notify; i32 tid; i32 pad[11]; } sev;
    memset(&sev, 0, sizeof(sev));
    sev.value = 0xabcdef;
    sev.signo = SIGUSR1;
    sev.notify = 0;   /* SIGEV_SIGNAL */
    i32 id = -1;
    i64 r = S3(NR_timer_create, 1 /* MONOTONIC */, &sev, &id);
    CHECKV(r == 0, "timer_create", r);
    if (r == 0) {
        i64 its[4] = {0, 0, 0, 100000000};
        r = S4(NR_timer_settime, id, 0, its, 0);
        CHECKV(r == 0, "timer_settime", r);
        u64 t0 = now_ns();
        while (!g_hits && now_ns() - t0 < 1500000000ULL)
            sleep_ms(10);
        CHECK(g_hits == 1, "no signal from a 100 ms timer within 1.5 s");
        CHECKV(g_tm_code == -2, "si_code (SI_TIMER -2)", g_tm_code);
        CHECK(g_tm_value == 0xabcdef, "si_value");
        S1(NR_timer_delete, id);
    }
    set_dfl(SIGUSR1);
}

/* SIGPIPE: the handler runs and the write fails with EPIPE. */
static void case_sigpipe(void)
{
    g_hits = 0;
    set_sa(SIGPIPE, (void *)h_count, 0, 0);
    int p[2];
    S2(NR_pipe2, p, 0);
    S1(NR_close, p[0]);
    i64 r = S3(NR_write, p[1], "x", 1);
    CHECKV(r == -32, "write to a pipe nobody reads", r);
    CHECKV(g_hits == 1, "SIGPIPE handler runs", g_hits);
    S1(NR_close, p[1]);
    set_dfl(SIGPIPE);
}

/* ---- processes ----------------------------------------------------------- */

static const char *g_self;
static char **g_envp;

static i64 fork_(void) { return S6(NR_clone, SIGCHLD, 0, 0, 0, 0, 0); }

/* SIGCHLD: the handler gets who ended and how. */
static volatile i32 g_ch_pid, g_ch_code, g_ch_status;
static void h_chld(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)uc;
    g_ch_pid = si->u.c.pid;
    g_ch_code = si->code;
    g_ch_status = si->u.c.status;
    g_hits++;
}
static void case_sigchld(void)
{
    g_hits = 0;
    g_ch_pid = 0;
    set_sa(SIGCHLD, (void *)h_chld, SA_SIGINFO | SA_RESTART, 0);
    i64 pid = fork_();
    if (pid == 0)
        S1(NR_exit_group, 7);
    u64 t0 = now_ns();
    while (!g_hits && now_ns() - t0 < 2000000000ULL)
        sleep_ms(10);
    CHECK(g_hits == 1, "no SIGCHLD handler run within 2 s of the child's exit");
    if (g_hits) {
        CHECKV(g_ch_pid == pid, "si_pid", g_ch_pid);
        CHECKV(g_ch_code == 1, "si_code (CLD_EXITED 1)", g_ch_code);
        CHECKV(g_ch_status == 7, "si_status", g_ch_status);
    }
    i32 st = 0;
    S4(NR_wait4, pid, &st, 0, 0);
    set_dfl(SIGCHLD);
}

/* A fork child's own mask is its own: the parent's is as it was. */
static void case_fork_mask(void)
{
    set_mask(BIT(SIGUSR1));
    i64 pid = fork_();
    if (pid == 0) {
        set_mask(BIT(SIGUSR2) | BIT(SIGALRM));
        S1(NR_exit_group, 0);
    }
    i32 st = 0;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(get_mask() == BIT(SIGUSR1), "the parent's mask after its fork child changed its own", (i64)get_mask());
    set_mask(0);
}

/* A handler in a fork child runs in the child; what it wrote is the
 * child's, not the parent's. */
static volatile int g_fh;
static void h_forkchild(int sig)
{
    (void)sig;
    g_fh = 99;
}
static void case_fork_handler(void)
{
    g_fh = 1;
    set_sa(SIGUSR1, (void *)h_forkchild, 0, 0);
    i64 pid = fork_();
    if (pid == 0) {
        kill_(getpid_(), SIGUSR1);
        S1(NR_exit_group, g_fh == 99 ? 0 : 1);
    }
    i32 st = -1;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(st == 0, "the child's handler did not run in the child; status", st);
    CHECKV(g_fh == 1, "the parent sees the child's write; g_fh", g_fh);
    set_dfl(SIGUSR1);
}

/* execve: handlers become SIG_DFL, ignored stays ignored, the mask stays,
 * a pending blocked signal stays pending. The child reports in its exit
 * status: bit 0 handler kept, bit 1 ignore lost, bit 2 mask lost, bit 3
 * pending lost. */
static int exec_report(void)
{
    struct ksa a;
    int bad = 0;
    memset(&a, 0, sizeof(a));
    S4(NR_rt_sigaction, SIGUSR1, 0, &a, 8);
    if (a.handler != 0)
        bad |= 1;
    S4(NR_rt_sigaction, SIGINT, 0, &a, 8);
    if (a.handler != 1)
        bad |= 2;
    if (get_mask() != BIT(SIGUSR2))
        bad |= 4;
    if (!(pending() & BIT(SIGUSR2)))
        bad |= 8;
    return bad;
}
static void case_exec_reset(void)
{
    set_sa(SIGUSR1, (void *)h_count, 0, 0);
    struct ksa ign = {1, 0, 0, 0};
    S4(NR_rt_sigaction, SIGINT, &ign, 0, 8);
    set_mask(BIT(SIGUSR2));
    i64 pid = fork_();
    if (pid == 0) {
        kill_(getpid_(), SIGUSR2);
        char *argv[] = {(char *)g_self, (char *)"exec-report", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    i32 st = -1;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(st == 0, "after execve (bit 0 handler kept, 1 ignore lost, 2 mask lost, 3 pending lost; 100 exec failed):",
           (st >> 8) & 0xff);
    set_mask(0);
    set_dfl(SIGUSR1);
    set_dfl(SIGINT);
}

/* Stop and continue (job control): wait4 reports both; SIGCHLD too. */
static void case_stop_cont(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"spin-forever", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    sleep_ms(300);
    kill_(pid, SIGSTOP);
    i32 st = 0;
    i64 r = 0;
    u64 t0 = now_ns();
    while ((r = S4(NR_wait4, pid, &st, 1 /* WNOHANG */ | 2 /* WUNTRACED */, 0)) == 0 && now_ns() - t0 < 2000000000ULL)
        sleep_ms(10);
    CHECKV(r == pid && (st & 0xff) == 0x7f && ((st >> 8) & 0xff) == SIGSTOP, "SIGSTOP: wait4(WUNTRACED) status",
           r == pid ? st : -1);
    kill_(pid, SIGCONT);
    st = 0;
    t0 = now_ns();
    while ((r = S4(NR_wait4, pid, &st, 1 | 8 /* WCONTINUED */, 0)) == 0 && now_ns() - t0 < 2000000000ULL)
        sleep_ms(10);
    CHECKV(r == pid && st == 0xffff, "SIGCONT: wait4(WCONTINUED) status", r == pid ? st : -1);
    kill_(pid, SIGKILL);
    t0 = now_ns();
    while ((r = S4(NR_wait4, pid, &st, 1, 0)) == 0 && now_ns() - t0 < 2000000000ULL)
        sleep_ms(10);
}

/* SIGKILL ends a process that never makes a system call. */
static void case_kill_spin(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"spin-forever", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    sleep_ms(300);
    kill_(pid, SIGKILL);
    i32 st = 0;
    i64 r = 0;
    u64 t0 = now_ns();
    while ((r = S4(NR_wait4, pid, &st, 1, 0)) == 0 && now_ns() - t0 < 3000000000ULL)
        sleep_ms(10);
    CHECKV(r == pid && (st & 0x7f) == SIGKILL, "SIGKILL to a process in a loop without calls: wait4 within 3 s",
           r == pid ? st : -1);
}

/* A handler set without SA_RESTORER (glibc's way) returns through the
 * kernel's own trampoline. */
static void case_no_restorer(void)
{
    g_hits = 0;
    set_sa_norestorer(SIGUSR1, (void *)h_count, 0, 0);
    struct ksa old;
    memset(&old, 0, sizeof(old));
    S4(NR_rt_sigaction, SIGUSR1, 0, &old, 8);
    tgkill_(gettid_(), SIGUSR1);
    CHECKV(g_hits == 1, "handler without SA_RESTORER: runs (and returns)", g_hits);
    set_dfl(SIGUSR1);
}

/* /proc/self/status shows the masks. */
static void case_proc_status(void)
{
    set_mask(BIT(SIGUSR2));
    set_sa(SIGUSR1, (void *)h_count, 0, 0);
    i64 fd = sc(56 /* openat */, -100, (i64) "/proc/self/status", 0, 0, 0, 0);
    char b[4096];
    i64 n = fd >= 0 ? S3(NR_read, fd, b, sizeof(b) - 1) : -1;
    if (fd >= 0)
        S1(NR_close, fd);
    if (n < 0)
        n = 0;
    b[n] = 0;
    /* SigBlk: 0000000000000800 ; SigCgt: has bit 9 (SIGUSR1) */
    int blk = 0, cgt = 0;
    for (i64 i = 0; i + 7 < n; i++) {
        if (b[i] == 'S' && b[i + 1] == 'i' && b[i + 2] == 'g' && b[i + 3] == 'B' && b[i + 4] == 'l' && b[i + 5] == 'k')
            blk = 1;
        if (b[i] == 'S' && b[i + 1] == 'i' && b[i + 2] == 'g' && b[i + 3] == 'C' && b[i + 4] == 'g' && b[i + 5] == 't')
            cgt = 1;
    }
    CHECK(blk && cgt, "/proc/self/status has no SigBlk or SigCgt line");
    set_mask(0);
    set_dfl(SIGUSR1);
}


/* ---- batch 2: asynchronous delivery in harder places, job control, more calls ------- */

/* An asynchronous handler with SA_ONSTACK runs on the spinning thread's own
 * altstack, and every register is back after it. */
static u8 g_alt2[64 << 10] __attribute__((aligned(16)));
static volatile u64 g_alt2_sp;
static void h_async_alt(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)si;
    (void)uc;
    u64 sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    g_alt2_sp = sp;
    g_hits++;
    g_spin_flag = 1;
}
static int spinner_alt(void *a)
{
    (void)a;
    struct { u64 sp; i32 flags; i32 pad; u64 size; } ss;
    memset(&ss, 0, sizeof(ss));
    ss.sp = (u64)g_alt2;
    __asm__ volatile("" : "+m"(ss));
    ss.size = sizeof(g_alt2);
    S2(NR_sigaltstack, &ss, 0);
    g_spin_tid = (int)gettid_();
    spin_regs(&g_spin_flag, g_spin_out);
    g_spin_done = 1;
    return 0;
}
static void case_async_altstack(void)
{
    g_hits = 0;
    g_spin_flag = g_spin_done = g_spin_tid = 0;
    g_alt2_sp = 0;
    set_sa(SIGUSR2, (void *)h_async_alt, SA_SIGINFO | SA_ONSTACK, 0);
    thread(spinner_alt, 0);
    wait_for(&g_spin_tid, 2000);
    sleep_ms(100);
    tgkill_(g_spin_tid, SIGUSR2);
    if (!wait_for(&g_spin_done, 3000)) {
        why("the spinning thread did not get its signal within 3 s");
        g_spin_flag = 1;
        wait_for(&g_spin_done, 2000);
    } else {
        CHECKV(g_hits == 1, "handler runs", g_hits);
        CHECK(g_alt2_sp >= (u64)g_alt2 && g_alt2_sp < (u64)g_alt2 + sizeof(g_alt2), "not on the thread's altstack");
        check_regs(g_spin_out, 1UL << 1, "after an asynchronous handler on the altstack");
    }
    set_dfl(SIGUSR2);
}

/* Two signals for a thread in a loop: both handlers run (one nested in or
 * after the other), and the loop's registers are intact. */
static volatile int g_two_a, g_two_b;
static void h_two_a(int sig) { (void)sig; g_two_a++; if (g_two_a && g_two_b) g_spin_flag = 1; }
static void h_two_b(int sig) { (void)sig; g_two_b++; if (g_two_a && g_two_b) g_spin_flag = 1; }
static void case_async_two(void)
{
    g_two_a = g_two_b = 0;
    g_spin_flag = g_spin_done = g_spin_tid = 0;
    set_sa(SIGUSR1, (void *)h_two_a, 0, 0);
    set_sa(SIGUSR2, (void *)h_two_b, 0, 0);
    thread(spinner, 0);
    wait_for(&g_spin_tid, 2000);
    sleep_ms(100);
    tgkill_(g_spin_tid, SIGUSR1);
    tgkill_(g_spin_tid, SIGUSR2);
    if (!wait_for(&g_spin_done, 3000)) {
        why("two signals to a spinning thread: not both handled within 3 s");
        g_spin_flag = 1;
        wait_for(&g_spin_done, 2000);
    } else {
        CHECK(g_two_a == 1 && g_two_b == 1, "each handler once");
        check_regs(g_spin_out, 1UL << 1, "after two asynchronous handlers");
    }
    set_dfl(SIGUSR1);
    set_dfl(SIGUSR2);
}

/* A process whose threads all spin ends on SIGKILL (every one stopped). */
static int mt_spin(void *a)
{
    (void)a;
    for (volatile u64 i = 0;; i++)
        ;
    return 0;
}
static void case_kill_spin_mt(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"spin-forever-mt", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    sleep_ms(500);
    kill_(pid, SIGKILL);
    i32 st = 0;
    i64 r = 0;
    u64 t0 = now_ns();
    while ((r = S4(NR_wait4, pid, &st, 1, 0)) == 0 && now_ns() - t0 < 4000000000ULL)
        sleep_ms(10);
    CHECKV(r == pid && (st & 0x7f) == SIGKILL, "SIGKILL to a process of 4 spinning threads: wait4 within 4 s",
           r == pid ? st : -1);
}

/* A fork child that spins before execve, on its parent's thread: its own
 * timer's SIGALRM ends it (default action), and the parent goes on. */
static void case_fork_child_alarm_kill(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        i64 it[4] = {0, 0, 0, 200000};
        S3(NR_setitimer, 0, it, 0);
        for (volatile u64 i = 0;; i++)
            ;
    }
    i32 st = -1;
    i64 r = S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(r == pid && (st & 0x7f) == SIGALRM, "a spinning fork child's SIGALRM: status", r == pid ? st : -1);
}

/* A fork child ended by its own SIGALRM while it waits in a call that a
 * signal restarts (nanosleep: ERESTART_RESTARTBLOCK; futex: ERESTARTSYS;
 * ppoll: ERESTARTNOHAND): the thread is its parent's again, and the parent
 * returns from its fork once, with the child's pid. (The loader once
 * restarted the child's call with the parent's registers: the parent made
 * its clone again.) Not a pipe's read: a fork child's read of a pipe that
 * only its suspended parent can write ends at once there (pipe.c). */
static volatile int g_fork_returns;
static void case_fork_child_killed_in_call(void)
{
    for (int how = 0; how < 3; how++) {
        g_fork_returns = 0;
        i64 pid = fork_();
        if (pid == 0) {
            i64 it[4] = {0, 0, 0, 100000};
            S3(NR_setitimer, 0, it, 0);
            u32 word = 0;
            i64 ts[2] = {5, 0};
            if (how == 0)
                S2(NR_nanosleep, ts, 0);
            else if (how == 1)
                S6(NR_futex, &word, 0 /* FUTEX_WAIT */, 0, 0, 0, 0);
            else
                S6(NR_ppoll, 0, 0, ts, 0, 8, 0);
            S1(NR_exit_group, 50);   /* (not reached: SIGALRM ends it first) */
        }
        g_fork_returns++;
        i32 st = -1;
        i64 r = S4(NR_wait4, pid, &st, 0, 0);
        i32 st2 = 0;
        i64 more = S4(NR_wait4, -1, &st2, 1 /* WNOHANG */, 0);
        if (r != pid || (st & 0x7f) != SIGALRM)
            why2(how == 0 ? "a fork child's SIGALRM in nanosleep: status (want 14)"
                 : how == 1 ? "a fork child's SIGALRM in futex: status (want 14)"
                            : "a fork child's SIGALRM in ppoll: status (want 14)",
                 r == pid ? st : -1);
        CHECKV(g_fork_returns == 1, "the parent returned from its fork once; times", g_fork_returns);
        CHECKV(more == -10, "no other child (wait4 WNOHANG: ECHILD)", more);
    }
}

/* The same with a handler: it runs in the child (on the parent's thread),
 * the loop sees its flag, and the child exits with 42. */
static volatile int g_fca;
static void h_fca(int sig) { (void)sig; g_fca = 1; }
static void case_fork_child_alarm_handler(void)
{
    g_fca = 0;
    set_sa(SIGALRM, (void *)h_fca, 0, 0);
    i64 pid = fork_();
    if (pid == 0) {
        i64 it[4] = {0, 0, 0, 200000};
        S3(NR_setitimer, 0, it, 0);
        while (!g_fca)
            ;
        S1(NR_exit_group, 42);
    }
    i32 st = -1;
    i64 r = S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(r == pid && st == (42 << 8), "a spinning fork child's SIGALRM handler: status", r == pid ? st : -1);
    CHECKV(g_fca == 0, "the parent sees the child's write", g_fca);
    set_dfl(SIGALRM);
}

/* A stopped process does not run: not its threads that make calls, not
 * the one that spins. The child reports its spinner's counter on a pipe
 * every 20 ms; while it is stopped for 600 ms the counter must not move. */
static volatile u64 g_mt_count;
static int counter_spin(void *a)
{
    (void)a;
    for (;;)
        g_mt_count++;
    return 0;
}
static int stop_child_main(void)
{
    thread(counter_spin, 0);
    for (;;) {
        u64 v = g_mt_count;
        S3(NR_write, 1, &v, 8);
        sleep_ms(20);
    }
    return 0;
}
static u64 g_rl_first;
static u64 read_last(int fd, int ms, u64 last)
{
    u64 v = 0;
    g_rl_first = 0;
    u64 end = now_ns() + (u64)ms * 1000000ULL;
    struct { i32 fd; i16 ev, rev; } p = {fd, 1, 0};
    while (now_ns() < end) {
        i64 ts[2] = {0, 5000000};
        if (S4(NR_ppoll, &p, 1, ts, 0) > 0 && S3(NR_read, fd, &v, 8) == 8) {
            if (!g_rl_first)
                g_rl_first = v;
            last = v;
        }
    }
    return last;
}
static void case_stop_mt(void)
{
    int pfd[2];
    S2(NR_pipe2, pfd, 0);
    i64 pid = fork_();
    if (pid == 0) {
        S3(24 /* dup3 */, pfd[1], 1, 0);
        char *argv[] = {(char *)g_self, (char *)"stop-child", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    S1(NR_close, pfd[1]);
    u64 a = read_last(pfd[0], 400, 0);
    u64 a0 = g_rl_first;   /* the counter at the window's start: a - a0 in about 380 ms */
    kill_(pid, SIGSTOP);
    i32 st = 0;
    i64 r = 0;
    u64 t0 = now_ns();
    while ((r = S4(NR_wait4, pid, &st, 1 | 2, 0)) == 0 && now_ns() - t0 < 2000000000ULL)
        sleep_ms(10);
    CHECKV(r == pid && (st & 0xff) == 0x7f, "SIGSTOP: wait4(WUNTRACED)", r == pid ? st : -1);
    u64 b = read_last(pfd[0], 100, a);   /* what was written before it stopped */
    u64 c = read_last(pfd[0], 600, 0);   /* nothing comes while stopped */
    kill_(pid, SIGCONT);
    u64 d = read_last(pfd[0], 200, b);
    CHECK(a != 0 && b >= a, "the child's counter did not move before the stop");
    CHECK(c == 0, "the stopped child wrote to its pipe");
    /* the spinner's rate: about (b - a) per ~400 ms; in 600 ms stopped it
     * must not have gone on (what it counted before the stop took hold and
     * after SIGCONT is less than half of that) */
    u64 per380 = a > a0 ? a - a0 : 1;   /* counts in about 380 ms of running */
    CHECK(d > b, "the child did not go on after SIGCONT");
    /* running only ~200 ms after SIGCONT (and a moment before the stop
     * took hold) it counts well under 450 ms worth; 600 ms more if the
     * spinner ran while stopped */
    CHECKV(d - b < per380 * 450 / 380, "the spinning thread ran while stopped: counted (in ms of running)",
           (i64)((d - b) * 380 / per380));
    kill_(pid, SIGKILL);
    S4(NR_wait4, pid, &st, 0, 0);
    S1(NR_close, pfd[0]);
}

/* SIGCHLD for a stop and a continue: si_code CLD_STOPPED (5), CLD_CONTINUED (6). */
static volatile i32 g_cs_codes[4];
static volatile int g_cs_n;
static void h_cs(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)uc;
    if (g_cs_n < 4)
        g_cs_codes[g_cs_n] = si->code;
    g_cs_n++;
}
static void case_sigchld_stop(void)
{
    g_cs_n = 0;
    set_sa(SIGCHLD, (void *)h_cs, SA_SIGINFO | SA_RESTART, 0);
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"spin-forever", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    sleep_ms(300);
    kill_(pid, SIGSTOP);
    sleep_ms(300);
    kill_(pid, SIGCONT);
    sleep_ms(300);
    CHECKV(g_cs_n >= 2, "SIGCHLD handler runs for stop and continue", g_cs_n);
    if (g_cs_n >= 2)
        CHECK(g_cs_codes[0] == 5 && g_cs_codes[1] == 6, "si_code: CLD_STOPPED then CLD_CONTINUED");
    set_dfl(SIGCHLD);
    kill_(pid, SIGKILL);
    i32 st;
    S4(NR_wait4, pid, &st, 0, 0);
}

/* waitid: WNOWAIT leaves the child to be waited for again. */
static void case_waitid(void)
{
    i64 pid = fork_();
    if (pid == 0)
        S1(NR_exit_group, 5);
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    i64 r = S6(NR_waitid, 1 /* P_PID */, pid, &si, 4 | 0x01000000 /* WEXITED|WNOWAIT */, 0, 0);
    CHECKV(r == 0, "waitid WNOWAIT", r);
    CHECKV(si.signo == SIGCHLD && si.code == 1 && si.u.c.pid == pid && si.u.c.status == 5, "waitid siginfo status",
           si.u.c.status);
    memset(&si, 0, sizeof(si));
    r = S6(NR_waitid, 1, pid, &si, 4, 0, 0);
    CHECKV(r == 0 && si.u.c.pid == pid, "waitid after WNOWAIT", r);
    r = S6(NR_waitid, 1, pid, &si, 4, 0, 0);
    CHECKV(r == -10, "waitid once reaped (ECHILD)", r);
}

/* ppoll's mask: a blocked pending signal is taken during the wait (EINTR),
 * and the mask is the old one after. */
static void case_ppoll_mask(void)
{
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_count, 0, 0);
    set_mask(BIT(SIGUSR1));
    kill_(getpid_(), SIGUSR1);
    CHECKV(g_hits == 0, "blocked: the handler ran", g_hits);
    int p[2];
    S2(NR_pipe2, p, 0);
    struct { i32 fd; i16 ev, rev; } pf = {p[0], 1, 0};
    i64 ts[2] = {2, 0};
    u64 none = 0;
    u64 t0 = now_ns();
    i64 r = S6(NR_ppoll, &pf, 1, ts, &none, 8, 0);
    u64 dt = (now_ns() - t0) / 1000000;
    CHECKV(r == -EINTR, "ppoll with a mask that unblocks a pending signal", r);
    CHECKV(g_hits == 1, "handler runs", g_hits);
    CHECKV(dt < 1000, "ppoll waited (ms)", (i64)dt);
    CHECKV(get_mask() == BIT(SIGUSR1), "mask after ppoll", (i64)get_mask());
    S1(NR_close, p[0]);
    S1(NR_close, p[1]);
    set_mask(0);
    set_dfl(SIGUSR1);
}

/* brk: SIGTRAP; a handler that steps over it (pc + 4) goes on after it. */
static volatile int g_trap_n;
static void h_trap(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)si;
    u64 *mc = (u64 *)((u8 *)uc + 184);
    mc[32] += 4;
    g_trap_n++;
}
static void case_brk_trap(void)
{
    g_trap_n = 0;
    set_sa(5 /* SIGTRAP */, (void *)h_trap, SA_SIGINFO, 0);
    i64 x = 1;
    __asm__ volatile("mov x9, #3\n brk #0x7\n add %0, %0, x9" : "+r"(x) : : "x9", "memory");
    CHECKV(g_trap_n == 1, "SIGTRAP handler runs once", g_trap_n);
    CHECKV(x == 4, "execution went on after the brk with its registers", x);
    set_dfl(5);
}

/* glibc's setxid protocol: a signal to every thread, wherever each is (a
 * futex wait, read, nanosleep, a loop); each handler counts down and wakes
 * the sender, who waits on the count. */
static volatile i32 g_sx_left;
static volatile int g_sx_ready;
static volatile u32 g_sx_fx;
static int g_sx_pfd[2];
static volatile int g_sx_stop;
static void h_sx(int sig)
{
    (void)sig;
    __atomic_fetch_sub(&g_sx_left, 1, __ATOMIC_SEQ_CST);
    S3(NR_futex, &g_sx_left, 129, 1);
}
static int sx_futex(void *a) { (void)a; __atomic_fetch_add(&g_sx_ready, 1, __ATOMIC_SEQ_CST); while (!g_sx_stop) S4(NR_futex, &g_sx_fx, 128, 0, 0); return 0; }
static int sx_read(void *a) { (void)a; char c; __atomic_fetch_add(&g_sx_ready, 1, __ATOMIC_SEQ_CST); while (!g_sx_stop) S3(NR_read, g_sx_pfd[0], &c, 1); return 0; }
static int sx_sleep(void *a) { (void)a; __atomic_fetch_add(&g_sx_ready, 1, __ATOMIC_SEQ_CST); while (!g_sx_stop) sleep_ms(1000); return 0; }
static int sx_spin(void *a) { (void)a; __atomic_fetch_add(&g_sx_ready, 1, __ATOMIC_SEQ_CST); while (!g_sx_stop) ; return 0; }
static volatile int g_sx_tids[4];
static int sx_wrap(void *a)
{
    int k = (int)(u64)a;
    g_sx_tids[k] = (int)gettid_();
    if (k == 0) return sx_futex(0);
    if (k == 1) return sx_read(0);
    if (k == 2) return sx_sleep(0);
    return sx_spin(0);
}

/* Go's runtime·clone: the new thread's function and a magic word go just
 * below its stack's top before the clone, and the child reads them after
 * its first call (gettid), its sp still at that top. Linux writes nothing
 * there; the loader's svc stubs save x16, x17 and x30 there (proc.c's
 * k_fresh_stack puts what was there back). */
static volatile int g_gc_ok;
static void gc_child(u64 magic)
{
    g_gc_ok = magic == 0x4d2 ? 1 : 2;
}
i64 goclone(u64 flags, void *stack_top, void (*fn)(u64));
__asm__(".text\n.global goclone\n.type goclone,%function\ngoclone:\n"
        "    stur x2, [x1, #-0x18]\n"
        "    mov x10, #0x4d2\n"
        "    stur x10, [x1, #-0x20]\n"
        "    mov x2, #0\n"
        "    mov x8, #220\n"
        "    svc #0\n"
        "    cbz x0, 1f\n"
        "    ret\n"
        "1:  mov x8, #178\n"
        "    svc #0\n"
        "    ldur x0, [sp, #-0x20]\n"
        "    ldur x12, [sp, #-0x18]\n"
        "    blr x12\n"
        "    mov x0, #0\n"
        "    mov x8, #93\n"
        "    svc #0\n"
        ".size goclone, . - goclone\n");
static void case_clone_stack_top(void)
{
    g_gc_ok = 0;
    int i = g_stack_next++ % NSTACKS;
    i64 tid = goclone(CLONE_THREAD_FLAGS, g_stacks[i] + sizeof(g_stacks[i]), gc_child);
    CHECKV(tid > 0, "clone", tid);
    wait_for(&g_gc_ok, 3000);
    CHECKV(g_gc_ok == 1, "the child read what its creator left below its sp (1; 2: overwritten; 0: it never ran)",
           g_gc_ok);
}

static void case_setxid(void)
{
    g_sx_ready = 0;
    g_sx_stop = 0;
    S2(NR_pipe2, g_sx_pfd, 0);
    set_sa(SIGRT + 1, (void *)h_sx, SA_RESTART, 0);
    for (int k = 0; k < 4; k++) {
        g_sx_tids[k] = 0;
        thread(sx_wrap, (void *)(u64)k);
    }
    u64 t0 = now_ns();
    while (g_sx_ready < 4 && now_ns() - t0 < 2000000000ULL)
        sleep_ms(5);
    sleep_ms(100);
    g_sx_left = 4;
    for (int k = 0; k < 4; k++)
        tgkill_(g_sx_tids[k], SIGRT + 1);
    t0 = now_ns();
    while (g_sx_left > 0 && now_ns() - t0 < 3000000000ULL) {
        i64 ts[2] = {0, 50000000};
        i32 v = g_sx_left;
        if (v > 0)
            S4(NR_futex, &g_sx_left, 128, v, ts);
    }
    CHECKV(g_sx_left == 0, "threads that did not take the signal within 3 s", g_sx_left);
    g_sx_stop = 1;
    g_sx_fx = 1;
    S3(NR_futex, &g_sx_fx, 129, 100);
    S3(NR_write, g_sx_pfd[1], "xx", 2);
    sleep_ms(1200);
    S1(NR_close, g_sx_pfd[0]);
    S1(NR_close, g_sx_pfd[1]);
    set_dfl(SIGRT + 1);
}

/* A handler that moves the pc: the code it moves to gets every register
 * as the frame says, x16 and x17 too. The target follows no svc (the nops:
 * no stub's epilogue returns there), so the loader's rt_sigreturn resumes
 * it through an injection slot it writes under a hold; with asynchronous
 * delivery off it writes no code, and the resume is a jump that loses x16
 * and x17 (signals-test.sh checks both ways). */
static volatile u64 g_pc_x16, g_pc_x17, g_pc_x9;
void pc_target(void);
__asm__(".text\n.balign 16\n    nop\n    nop\n    nop\n.global pc_target\n.type pc_target,%function\npc_target:\n"
        "    adrp x9, g_pc_x16\n    str x16, [x9, :lo12:g_pc_x16]\n"
        "    adrp x9, g_pc_x17\n    str x17, [x9, :lo12:g_pc_x17]\n"
        "    mov x0, #55\n    ret\n.size pc_target, . - pc_target\n");
static void h_pcmove(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    (void)si;
    u64 *mc = (u64 *)((u8 *)uc + 184);
    mc[16] = 0x1616161616161616UL;
    mc[17] = 0x1717171717171717UL;
    mc[32] = (u64)(void *)pc_target;
}
static void case_pcmove_x16(void)
{
    g_pc_x16 = g_pc_x17 = 0;
    set_sa(SIGUSR1, (void *)h_pcmove, SA_SIGINFO, 0);
    i64 r = kill_leaf(getpid_(), SIGUSR1);
    CHECKV(r == 55, "the moved pc did not run", r);
    CHECK(g_pc_x16 == 0x1616161616161616UL, "x16 at the moved pc is not the frame's");
    CHECK(g_pc_x17 == 0x1717171717171717UL, "x17 at the moved pc is not the frame's");
    set_dfl(SIGUSR1);
}

/* ---- a restart and a second signal --------------------------------------
 * An SA_RESTART handler interrupts a blocking call; a second signal, one
 * the first handler blocks (its sa_mask) or the same one again, becomes
 * deliverable at that handler's rt_sigreturn. Linux restores the svc as
 * the pc: the second handler runs with its own signal number in x0, and
 * the call is made again, with its own arguments, once that handler has
 * returned. (The loader once made the call again at once with the second
 * handler's registers: read(12, &info, &uc), the handler's x0 its result.) */
static int g_rp_pfd[2];
static volatile int g_rp_alrm, g_rp_usr2;
static volatile i64 g_rp_sig;
static volatile u32 g_rp_fx;
static void h_rp_alrm(int sig)
{
    (void)sig;
    g_rp_alrm++;
    kill_(getpid_(), SIGUSR2);   /* blocked here (sa_mask): pending until the handler returns */
}
static void h_rp_usr2(int sig)
{
    g_rp_sig = sig;
    g_rp_usr2++;
    S3(NR_write, g_rp_pfd[1], "x", 1);
}
static void h_rp_usr2_fx(int sig)
{
    g_rp_sig = sig;
    g_rp_usr2++;
    g_rp_fx = 1;
    S3(NR_futex, &g_rp_fx, 129, 100);   /* FUTEX_WAKE_PRIVATE */
}
static void alarm_ms(i64 ms)
{
    i64 it[4] = {0, 0, ms / 1000, (ms % 1000) * 1000};   /* timevals: no interval, the value */
    S3(NR_setitimer, 0, it, 0);
}
static void restart_pending_case(int tramp)
{
    g_rp_alrm = g_rp_usr2 = 0;
    g_rp_sig = 0;
    S2(NR_pipe2, g_rp_pfd, 0);
    if (tramp) {   /* glibc's way: no SA_RESTORER, the loader's trampoline returns */
        set_sa_norestorer(SIGALRM, (void *)h_rp_alrm, SA_RESTART, BIT(SIGUSR2));
        set_sa_norestorer(SIGUSR2, (void *)h_rp_usr2, SA_RESTART, 0);
    } else {
        set_sa(SIGALRM, (void *)h_rp_alrm, SA_RESTART, BIT(SIGUSR2));
        set_sa(SIGUSR2, (void *)h_rp_usr2, SA_RESTART, 0);
    }
    alarm_ms(150);
    char buf[16];
    memset(buf, 0, sizeof(buf));
    i64 r = S3(NR_read, g_rp_pfd[0], buf, sizeof(buf));
    CHECKV(g_rp_alrm == 1, "SIGALRM's handler runs once", g_rp_alrm);
    CHECKV(g_rp_usr2 == 1, "SIGUSR2's handler runs once", g_rp_usr2);
    CHECKV(g_rp_sig == SIGUSR2, "SIGUSR2's handler's x0 (its signal number)", g_rp_sig);
    CHECKV(r == 1 && buf[0] == 'x', "the read made again returned (1: the handler's byte)", r);
    S1(NR_close, g_rp_pfd[0]);
    S1(NR_close, g_rp_pfd[1]);
    set_dfl(SIGALRM);
    set_dfl(SIGUSR2);
}
static void case_restart_pending(void) { restart_pending_case(0); }
static void case_restart_pending_tramp(void) { restart_pending_case(1); }

/* The same with a futex wait (no timeout: ERESTARTSYS); the second handler
 * sets the word, and the wait made again finds it changed: EAGAIN. */
static void case_restart_pending_futex(void)
{
    g_rp_alrm = g_rp_usr2 = 0;
    g_rp_sig = 0;
    g_rp_fx = 0;
    set_sa(SIGALRM, (void *)h_rp_alrm, SA_RESTART, BIT(SIGUSR2));
    set_sa(SIGUSR2, (void *)h_rp_usr2_fx, SA_RESTART, 0);
    alarm_ms(150);
    i64 r = S4(NR_futex, &g_rp_fx, 128, 0, 0);   /* FUTEX_WAIT_PRIVATE while 0 */
    CHECKV(g_rp_usr2 == 1 && g_rp_sig == SIGUSR2, "SIGUSR2's handler's x0 (its signal number)", g_rp_sig);
    CHECKV(r == -EAGAIN, "the futex wait made again (EAGAIN: the word is 1 now)", r);
    set_dfl(SIGALRM);
    set_dfl(SIGUSR2);
}

/* The same signal again, inside its own SA_RESTART handler (blocked there,
 * as a signal is in its own handler), from the loader's trampoline. */
static volatile int g_ss_hits;
static volatile i64 g_ss_sig2;
static void h_ss(int sig)
{
    if (++g_ss_hits == 1) {
        kill_(getpid_(), SIGALRM);   /* pending until this handler returns */
    } else {
        g_ss_sig2 = sig;
        S3(NR_write, g_rp_pfd[1], "y", 1);
    }
}
static void case_restart_same_signal(void)
{
    g_ss_hits = 0;
    g_ss_sig2 = 0;
    S2(NR_pipe2, g_rp_pfd, 0);
    set_sa_norestorer(SIGALRM, (void *)h_ss, SA_RESTART, 0);
    alarm_ms(150);
    char buf[8];
    memset(buf, 0, sizeof(buf));
    i64 r = S3(NR_read, g_rp_pfd[0], buf, sizeof(buf));
    CHECKV(g_ss_hits == 2, "the handler runs twice", g_ss_hits);
    CHECKV(g_ss_sig2 == SIGALRM, "its second run's x0 (its signal number)", g_ss_sig2);
    CHECKV(r == 1 && buf[0] == 'y', "the read made again returned (1: the handler's byte)", r);
    S1(NR_close, g_rp_pfd[0]);
    S1(NR_close, g_rp_pfd[1]);
    set_dfl(SIGALRM);
}

/* ---- rt_sigtimedwait keeps its set blocked (real_blocked) ------------------
 * A blocked signal whose default is to end, stop or be ignored, sent while
 * the thread waits for it in sigtimedwait (sigwait, sigwaitinfo): Linux
 * gives it to the call. The waiter unblocks its set while it waits, but
 * the set still counts as blocked: never dropped as ignored, never the
 * fast paths that end or stop the whole process, never pid 1's drop (these
 * run as pid 1 under the loader, and under a shell: signals-test.sh). The
 * sender blocks it too, as programs that sigwait do in every thread. */
#define SIGTERM 15
#define SIGTSTP 20
#define SIGWINCH 28
static volatile int g_sw_sig, g_sw_tid;
static int sw_sender(void *a)
{
    (void)a;
    sleep_ms(150);
    if (g_sw_tid)
        tgkill_(g_sw_tid, g_sw_sig);
    else
        kill_(getpid_(), g_sw_sig);
    return 0;
}
static void sigwait_case(int sig, int directed)
{
    set_mask(BIT(sig));   /* (before the sender is made: it blocks it too) */
    g_sw_sig = sig;
    g_sw_tid = directed ? (int)gettid_() : 0;
    thread(sw_sender, 0);
    u64 set = BIT(sig);
    i64 ts[2] = {3, 0};
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    i64 r = S4(NR_rt_sigtimedwait, &set, &si, ts, 8);
    CHECKV(r == sig, "sigtimedwait returned", r);
    CHECKV(si.signo == sig, "its si_signo", si.signo);
    sleep_ms(50);   /* (the sender is done) */
    set_mask(0);
}
static void case_sigwait_term(void) { sigwait_case(SIGTERM, 0); }
static void case_sigwait_term_tgkill(void) { sigwait_case(SIGTERM, 1); }
static void case_sigwait_tstp(void) { sigwait_case(SIGTSTP, 0); }
static void case_sigwait_winch(void) { sigwait_case(SIGWINCH, 0); }

/* argv for /usr/bin/sleep, built at run time: an initialized array of two
 * string literals would be a copy of a table that needs relocating, which
 * nothing does here. */
static void sleep_argv(char **argv, const char *secs)
{
    argv[0] = (char *)"sleep";
    __asm__ volatile("" : "+m"(argv[0]));
    argv[1] = (char *)secs;
    __asm__ volatile("" : "+m"(argv[1]));
    argv[2] = 0;
}

/* SIGCHLD (ignored by default), the child ending while its parent waits
 * for it in sigtimedwait: the child runs /usr/bin/sleep, which ends on its
 * own meanwhile (the image's; under plain qemu, the PC's own). */
static void case_sigwait_chld(void)
{
    set_mask(BIT(SIGCHLD));
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[3];
        sleep_argv(argv, "0.3");
        S3(NR_execve, "/usr/bin/sleep", argv, g_envp);
        S1(NR_exit_group, 127);
    }
    u64 set = BIT(SIGCHLD);
    i64 ts[2] = {3, 0};
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    u64 t0 = now_ns();
    i64 r = S4(NR_rt_sigtimedwait, &set, &si, ts, 8);
    CHECKV(r == SIGCHLD, "sigtimedwait (3 s) for the child's SIGCHLD returned", r);
    CHECKV(si.u.c.pid == pid, "its si_pid", si.u.c.pid);
    CHECK(now_ns() - t0 < 2500000000ULL, "the SIGCHLD came late");
    i32 st = -1;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(st == 0, "the child's wait status (sleep 0.3; 127<<8: no /usr/bin/sleep)", st);
    set_mask(0);
}

/* ---- forced signals -----------------------------------------------------
 * A trap whose signal is blocked, with a handler: Linux's force_sig makes
 * it unblocked and SIG_DFL first; the handler does not run, the process
 * ends (a fork child here). */
static void case_brk_blocked(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        g_trap_n = 0;
        set_sa(5 /* SIGTRAP */, (void *)h_trap, SA_SIGINFO, 0);
        set_mask(BIT(5));
        __asm__ volatile("brk #0x7" ::: "memory");
        S1(NR_exit_group, g_trap_n ? 3 : 4);
    }
    i32 st = -1;
    i64 w = S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(w == pid, "wait4", w);
    CHECKV((st & 0x7f) == 5, "the child's wait status (killed by SIGTRAP; exit 3<<8: the blocked handler ran, 4<<8: "
           "it went on)", st);
}

/* SA_RESETHAND: the action is SIG_DFL once the handler has been entered,
 * and the flags read back as they were set (Linux resets only the
 * handler). */
static void h_nop(int sig) { (void)sig; }
static void case_resethand_flags(void)
{
    set_sa(SIGUSR1, (void *)h_nop, SA_RESETHAND | SA_SIGINFO | SA_RESTART, 0);
    kill_(getpid_(), SIGUSR1);
    struct ksa o;
    memset(&o, 0, sizeof(o));
    S4(NR_rt_sigaction, SIGUSR1, 0, &o, 8);
    CHECKV(o.handler == 0, "the handler after its delivery (SA_RESETHAND: SIG_DFL)", o.handler);
    u64 want = SA_RESETHAND | SA_SIGINFO | SA_RESTART | SA_RESTORER;
    CHECKV((o.flags & want) == want, "the flags read back (Linux keeps them all)", (i64)o.flags);
    set_dfl(SIGUSR1);
}

/* ---- __WCLONE and __WALL ------------------------------------------------------------
 * Linux's eligible_child: a "clone" child, one whose exit signal is not
 * SIGCHLD (clone with no CSIGNAL: Qt's forkfd makes its QProcess children
 * so, CLONE_PIDFD and no signal), is waited for only with __WCLONE or
 * __WALL, and __WCLONE waits for those only. (Loader only: qemu refuses
 * such a clone.) */
#define WCLONE_ 0x80000000L
#define WALL_ 0x40000000L
#define ECHILD 10
static void case_wait_clone_kinds(void)
{
    /* A clone child with a pidfd, and a fork child: wait4(-1) sees only
     * the second, waitid(P_PIDFD) the first only with __WALL. */
    i32 pidfd = -1;
    i64 cc = S6(NR_clone, 0x1000 /* CLONE_PIDFD, no exit signal */, 0, &pidfd, 0, 0, 0);
    if (cc == 0)
        S1(NR_exit_group, 3);
    i64 fc = fork_();
    if (fc == 0)
        S1(NR_exit_group, 4);
    CHECKV(cc > 0 && pidfd >= 0, "clone(CLONE_PIDFD) with no exit signal", cc);
    sleep_ms(100);
    i32 st = -1;
    i64 w = S4(NR_wait4, -1, &st, 1 /* WNOHANG */, 0);
    CHECKV(w == fc && ((st >> 8) & 0xff) == 4, "wait4(-1): the fork child, not the clone child", w);
    w = S4(NR_wait4, -1, &st, 1, 0);
    CHECKV(w == -ECHILD, "wait4(-1) with only a clone child left (ECHILD)", w);
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    i64 r = S6(NR_waitid, 3 /* P_PIDFD */, pidfd, &si, 4 /* WEXITED */, 0, 0);
    CHECKV(r == -ECHILD, "waitid(P_PIDFD) of a clone child without __WALL (ECHILD)", r);
    r = S6(NR_waitid, 3, pidfd, &si, 4 | WALL_, 0, 0);
    CHECKV(r == 0 && si.u.c.pid == cc && si.u.c.status == 3, "waitid(P_PIDFD, __WALL): the clone child's exit", r);
    S1(NR_close, pidfd);
    /* __WCLONE: the clone children only. */
    cc = S6(NR_clone, 0, 0, 0, 0, 0, 0);
    if (cc == 0)
        S1(NR_exit_group, 5);
    fc = fork_();
    if (fc == 0)
        S1(NR_exit_group, 6);
    sleep_ms(100);
    memset(&si, 0, sizeof(si));
    r = S6(NR_waitid, 0 /* P_ALL */, 0, &si, 4 | 1 /* WNOHANG */ | WCLONE_, 0, 0);
    CHECKV(r == 0 && si.u.c.pid == cc, "waitid(P_ALL, __WCLONE): the clone child", si.u.c.pid);
    w = S4(NR_wait4, -1, &st, 1 | WCLONE_, 0);
    CHECKV(w == -ECHILD, "wait4(-1, __WCLONE) with only a fork child left (ECHILD)", w);
    w = S4(NR_wait4, -1, &st, WALL_, 0);
    CHECKV(w == fc && ((st >> 8) & 0xff) == 6, "wait4(-1, __WALL): the fork child", w);
}

/* An orphan goes to init with SIGCHLD as its exit signal (Linux's
 * reparent_leader), whatever its clone said, so that init's plain wait4
 * sees it. Under the loader this program is pid 1, init (qemu refuses the
 * clone): a child makes a clone child that runs /usr/bin/sleep, and ends
 * before it. */
static void case_orphan_clone(void)
{
    if (getpid_() != 1)
        return;   /* (only init has orphans to wait for) */
    i32 pfd[2];
    S2(NR_pipe2, pfd, 0);
    i64 a = fork_();
    if (a == 0) {
        i64 b = S6(NR_clone, 0 /* no exit signal */, 0, 0, 0, 0, 0);
        if (b == 0) {
            char *argv[3];
            sleep_argv(argv, "0.4");
            S3(NR_execve, "/usr/bin/sleep", argv, g_envp);
            S1(NR_exit_group, 127);
        }
        i32 b32 = (i32)b;
        S3(NR_write, pfd[1], &b32, 4);
        S1(NR_exit_group, 0);   /* b is orphaned: init's now */
    }
    i32 st = -1;
    S4(NR_wait4, a, &st, 0, 0);
    i32 b = 0;
    S3(NR_read, pfd[0], &b, 4);
    st = -1;
    i64 w = S4(NR_wait4, -1, &st, 0, 0);   /* (until b ends, 0.4 s) */
    CHECKV(w == b && st == 0, "init's wait4(-1) for the orphaned clone child", w);
    S1(NR_close, pfd[0]);
    S1(NR_close, pfd[1]);
}

/* ---- the table ---------------------------------------------------------- */

typedef struct {
    const char *name;
    void (*fn)(void);
} tcase;

static int run(const char *name, void (*fn)(void))
{
    g_bad = 0;
    g_why[0] = 0;
    g_name = name;
    fn();
    if (g_bad) {
        out("FAIL ");
        out(name);
        out(": ");
        out(g_why);
        out("\n");
        g_fail++;
        return 1;
    }
    out("ok   ");
    out(name);
    out("\n");
    return 0;
}


/* ---- child-exit notification: waitid and pidfds ---------------------------------------- */

/* pidfd_open: the pidfd polls readable once its process has ended, waitid
 * (P_PIDFD) reaps it, and a descriptor that is no pidfd is EBADF (how Qt's
 * forkfd learns that pidfds exist). */
static void case_waitid_pidfd(void)
{
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    i64 r = S6(NR_waitid, 3 /* P_PIDFD */, 0x7fffffff, &si, 4 | 1 /* WEXITED|WNOHANG */, 0, 0);
    CHECKV(r == -9, "waitid(P_PIDFD, INT_MAX): EBADF", r);
    CHECKV(S2(NR_pidfd_open, 0, 0) == -22, "pidfd_open(0): EINVAL", S2(NR_pidfd_open, 0, 0));
    CHECKV(S2(NR_pidfd_open, getpid_(), 1) == -22, "pidfd_open with a bad flag: EINVAL", S2(NR_pidfd_open, getpid_(), 1));
    i64 pid = fork_();
    if (pid == 0) {
        sleep_ms(100);
        S1(NR_exit_group, 7);
    }
    i64 fd = S2(NR_pidfd_open, pid, 0);
    CHECKV(fd >= 0, "pidfd_open of a child", fd);
    if (fd < 0)
        return;
    CHECKV(S3(NR_fcntl, fd, 1 /* F_GETFD */, 0) == 1, "a pidfd is close-on-exec", S3(NR_fcntl, fd, 1, 0));
    struct { i32 fd; i16 ev, rev; } pf = {(i32)fd, 1, 0};
    i64 ts[2] = {3, 0};
    r = S6(NR_ppoll, &pf, 1, ts, 0, 8, 0);
    CHECKV(r == 1 && (pf.rev & 1), "the pidfd polls readable once the child has ended", pf.rev);
    memset(&si, 0, sizeof(si));
    r = S6(NR_waitid, 3, fd, &si, 4, 0, 0);
    CHECKV(r == 0, "waitid(P_PIDFD)", r);
    CHECKV(si.signo == SIGCHLD && si.code == 1 && si.u.c.pid == pid && si.u.c.status == 7,
           "waitid(P_PIDFD): siginfo (want SIGCHLD, CLD_EXITED, the pid, status 7); status", si.u.c.status);
    pf.rev = 0;
    ts[0] = 0;
    r = S6(NR_ppoll, &pf, 1, ts, 0, 8, 0);
    CHECKV(r == 1 && (pf.rev & 0x11) == 0x11, "a reaped process's pidfd: POLLIN and POLLHUP", pf.rev);
    r = S6(NR_waitid, 3, fd, &si, 4, 0, 0);
    CHECKV(r == -10, "waitid(P_PIDFD) once reaped: ECHILD", r);
    r = S6(NR_waitid, 3, 0 /* stdin: no pidfd */, &si, 4 | 1, 0, 0);
    CHECKV(r == -9, "waitid(P_PIDFD) of a descriptor that is no pidfd: EBADF", r);
    S1(NR_close, fd);
}

/* clone's CLONE_PIDFD: the parent gets a pidfd at parent_tid, the child's
 * own memory does not (as on Linux, where it is written after the copy). */
static void case_clone_pidfd(void)
{
    i32 pidfd = -1;
    i64 r = S6(NR_clone, 0x1000 | 0x100000 | SIGCHLD, 0, &pidfd, 0, 0, 0);
    CHECKV(r == -22, "CLONE_PIDFD with CLONE_PARENT_SETTID: EINVAL", r);
    pidfd = -1;
    i64 pid = S6(NR_clone, 0x1000 /* CLONE_PIDFD */ | SIGCHLD, 0, &pidfd, 0, 0, 0);
    if (pid == 0)
        S1(NR_exit_group, pidfd == -1 ? 3 : 4);
    CHECKV(pid > 0 && pidfd >= 0, "CLONE_PIDFD: the pidfd", pidfd);
    if (pidfd < 0)
        return;
    CHECKV(S3(NR_fcntl, pidfd, 1, 0) == 1, "the pidfd is close-on-exec", S3(NR_fcntl, pidfd, 1, 0));
    struct { i32 fd; i16 ev, rev; } pf = {pidfd, 1, 0};
    i64 ts[2] = {3, 0};
    r = S6(NR_ppoll, &pf, 1, ts, 0, 8, 0);
    CHECKV(r == 1 && (pf.rev & 1), "it polls readable once the child has ended", pf.rev);
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    r = S6(NR_waitid, 3, pidfd, &si, 4, 0, 0);
    CHECKV(r == 0 && si.u.c.pid == pid && si.code == 1 && si.u.c.status == 3,
           "waitid(P_PIDFD): the child's exit (3: the child's memory had no pidfd)", si.u.c.status);
    S1(NR_close, pidfd);
}

/* pidfd_send_signal, and a non-blocking pidfd: waitid says EAGAIN while
 * its child runs. */
static void case_pidfd_signal(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"spin-forever", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    i64 fd = S2(NR_pidfd_open, pid, 04000 /* PIDFD_NONBLOCK */);
    CHECKV(fd >= 0, "pidfd_open(PIDFD_NONBLOCK)", fd);
    if (fd < 0) {
        kill_(pid, SIGKILL);
        return;
    }
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    i64 r = S6(NR_waitid, 3, fd, &si, 4, 0, 0);
    CHECKV(r == -EAGAIN, "waitid on a non-blocking pidfd of a running child: EAGAIN", r);
    r = S4(NR_pidfd_send_signal, fd, SIGKILL, 0, 0);
    CHECKV(r == 0, "pidfd_send_signal(SIGKILL)", r);
    struct { i32 fd; i16 ev, rev; } pf = {(i32)fd, 1, 0};
    i64 ts[2] = {3, 0};
    S6(NR_ppoll, &pf, 1, ts, 0, 8, 0);
    memset(&si, 0, sizeof(si));
    r = S6(NR_waitid, 3, fd, &si, 4, 0, 0);
    CHECKV(r == 0 && si.code == 2 /* CLD_KILLED */ && si.u.c.status == SIGKILL, "waitid: killed by SIGKILL", si.u.c.status);
    r = S4(NR_pidfd_send_signal, fd, SIGKILL, 0, 0);
    CHECKV(r == -3, "pidfd_send_signal once reaped: ESRCH", r);
    r = S4(NR_pidfd_send_signal, fd, SIGKILL, 0, 1);
    CHECKV(r == -22, "pidfd_send_signal with flags: EINVAL", r);
    S1(NR_close, fd);
}

/* waitid's stops and continues (WSTOPPED, WCONTINUED), with siginfo. */
static void case_waitid_stop(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"spin-forever", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    sleep_ms(200);
    kill_(pid, SIGSTOP);
    ksiginfo si;
    i64 r = 0;
    u64 t0 = now_ns();
    do {
        memset(&si, 0, sizeof(si));
        r = S6(NR_waitid, 1, pid, &si, 2 /* WSTOPPED */ | 1, 0, 0);
        if (r || si.u.c.pid)
            break;
        sleep_ms(10);
    } while (now_ns() - t0 < 2000000000ULL);
    CHECKV(r == 0 && si.code == 5 && si.u.c.status == SIGSTOP && si.u.c.pid == pid,
           "waitid(WSTOPPED): CLD_STOPPED, SIGSTOP; code", si.code);
    kill_(pid, SIGCONT);
    t0 = now_ns();
    do {
        memset(&si, 0, sizeof(si));
        r = S6(NR_waitid, 1, pid, &si, 8 /* WCONTINUED */ | 1, 0, 0);
        if (r || si.u.c.pid)
            break;
        sleep_ms(10);
    } while (now_ns() - t0 < 2000000000ULL);
    CHECKV(r == 0 && si.code == 6 && si.u.c.status == SIGCONT, "waitid(WCONTINUED): CLD_CONTINUED, SIGCONT; code",
           si.code);
    kill_(pid, SIGKILL);
    memset(&si, 0, sizeof(si));
    r = S6(NR_waitid, 1, pid, &si, 4, 0, 0);
    CHECKV(r == 0 && si.code == 2 && si.u.c.status == SIGKILL, "waitid(WEXITED): CLD_KILLED, SIGKILL; status",
           si.u.c.status);
}

/* SA_NOCLDWAIT: the child is reaped at once, and SIGCHLD still comes. */
static void case_nocldwait(void)
{
    g_hits = 0;
    set_sa(SIGCHLD, (void *)h_count, 2 /* SA_NOCLDWAIT */, 0);
    i64 pid = fork_();
    if (pid == 0)
        S1(NR_exit_group, 0);
    u64 t0 = now_ns();
    while (!g_hits && now_ns() - t0 < 2000000000ULL)
        sleep_ms(10);
    CHECKV(g_hits == 1, "SIGCHLD under SA_NOCLDWAIT", g_hits);
    i32 st = 0;
    i64 r = S4(NR_wait4, -1, &st, 0, 0);
    CHECKV(r == -10, "wait4: ECHILD (the child was reaped at once)", r);
    set_dfl(SIGCHLD);
}

/* kill of a zombie succeeds (its pid is not free yet), and once it is
 * reaped, ESRCH. */
static void case_kill_zombie(void)
{
    i64 pid = fork_();
    if (pid == 0)
        S1(NR_exit_group, 0);
    sleep_ms(100);
    CHECKV(kill_(pid, 0) == 0, "kill(zombie, 0)", kill_(pid, 0));
    CHECKV(kill_(pid, SIGUSR1) == 0, "kill(zombie, SIGUSR1)", kill_(pid, SIGUSR1));
    i32 st;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(kill_(pid, 0) == -3, "kill of a reaped child: ESRCH", kill_(pid, 0));
}

/* ---- processes, sessions, timers ---------------------------------------------------------- */

/* setsid and setpgid's rules (EPERM, ESRCH, EINVAL). */
static void case_setsid_rules(void)
{
    i64 pid = fork_();
    if (pid == 0) {
        int bad = 0;
        if (S2(NR_setpgid, 0, 999999) != -1 /* EPERM: no such group */)
            bad |= 1;
        if (S2(NR_setpgid, 999999, 0) != -3 /* ESRCH */)
            bad |= 2;
        if (S2(NR_setpgid, 0, -1) != -22 /* EINVAL */)
            bad |= 4;
        if (S2(NR_setpgid, 0, 0) != 0)
            bad |= 8;
        if (S0(NR_setsid) != -1 /* EPERM: a group's leader */)
            bad |= 16;
        S1(NR_exit_group, bad);
    }
    i32 st = -1;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(st == 0, "setpgid in a child (bits: 1 unknown group, 2 unknown pid, 4 negative, 8 own group, 16 setsid)",
           (st >> 8) & 0xff);
    pid = fork_();
    if (pid == 0) {
        int bad = 0;
        if (S0(NR_setsid) != getpid_())
            bad |= 1;
        if (S0(NR_setsid) != -1)
            bad |= 2;
        if (S2(NR_setpgid, 0, 0) != -1 /* EPERM: a session's leader */)
            bad |= 4;
        S1(NR_exit_group, bad);
    }
    st = -1;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(st == 0, "setsid in a child (bits: 1 setsid, 2 setsid again, 4 setpgid of a session leader)",
           (st >> 8) & 0xff);
}

/* PR_SET_PDEATHSIG: a process whose parent ends gets that signal. A middle
 * process starts the child (which execs pdeath-child), waits until it has
 * set it, and ends; the child reports through a pipe. */
static void case_pdeathsig(void)
{
    int ready[2], res[2];
    S2(NR_pipe2, ready, 0);
    S2(NR_pipe2, res, 0);
    i64 mid = fork_();
    if (mid == 0) {
        i64 c = fork_();
        if (c == 0) {
            char a1[16], a2[16];
            a1[0] = (char)('0' + ready[1] / 10), a1[1] = (char)('0' + ready[1] % 10), a1[2] = 0;
            a2[0] = (char)('0' + res[1] / 10), a2[1] = (char)('0' + res[1] % 10), a2[2] = 0;
            char *argv[] = {(char *)g_self, (char *)"pdeath-child", a1, a2, 0};
            S3(NR_execve, g_self, argv, g_envp);
            S1(NR_exit_group, 100);
        }
        char b;
        S3(NR_read, ready[0], &b, 1);
        S1(NR_exit_group, 0);
    }
    i32 st;
    S4(NR_wait4, mid, &st, 0, 0);
    struct { i32 fd; i16 ev, rev; } pf = {res[0], 1, 0};
    i64 ts[2] = {4, 0};
    char b = 0;
    if (S6(NR_ppoll, &pf, 1, ts, 0, 8, 0) == 1)
        S3(NR_read, res[0], &b, 1);
    CHECKV(b == '1', "the child got its PR_SET_PDEATHSIG signal when its parent ended (1)", b);
    S4(NR_wait4, -1, &st, 1 /* WNOHANG */, 0);   /* (it may be this process's child now) */
    S1(NR_close, ready[0]);
    S1(NR_close, ready[1]);
    S1(NR_close, res[0]);
    S1(NR_close, res[1]);
}

static int pdeath_child_main(const char *a1, const char *a2)
{
    int rfd = (a1[0] - '0') * 10 + (a1[1] - '0'), wfd = (a2[0] - '0') * 10 + (a2[1] - '0');
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_count, 0, 0);
    S2(NR_prctl, 1 /* PR_SET_PDEATHSIG */, SIGUSR1);
    i32 got = 0;
    S2(NR_prctl, 2 /* PR_GET_PDEATHSIG */, &got);
    S3(NR_write, rfd, "r", 1);
    u64 t0 = now_ns();
    while (!g_hits && now_ns() - t0 < 3000000000ULL)
        sleep_ms(10);
    S3(NR_write, wfd, g_hits && got == SIGUSR1 ? "1" : "0", 1);
    return 0;
}

/* A timer whose signal is blocked: one is queued, the rest are overruns
 * (si_overrun, timer_getoverrun). */
static void case_timer_overrun(void)
{
    set_mask(BIT(SIGRT));
    struct { u64 value; i32 signo, notify; i32 tid; i32 pad[11]; } sev;
    memset(&sev, 0, sizeof(sev));
    sev.value = 77;
    sev.signo = SIGRT;
    i32 id = -1;
    i64 r = S3(NR_timer_create, 1 /* CLOCK_MONOTONIC */, &sev, &id);
    CHECKV(r == 0, "timer_create", r);
    i64 its[4] = {0, 10000000, 0, 10000000};   /* every 10 ms */
    S4(NR_timer_settime, id, 0, its, 0);
    sleep_ms(250);
    ksiginfo si;
    memset(&si, 0, sizeof(si));
    u64 set = BIT(SIGRT);
    i64 zero[2] = {0, 0};
    r = S4(NR_rt_sigtimedwait, &set, &si, zero, 8);
    CHECKV(r == SIGRT, "the timer's signal", r);
    CHECKV(si.code == -2 && si.u.t.value == 77 && si.u.t.overrun >= 5, "SI_TIMER, its value, si_overrun >= 5",
           si.u.t.overrun);
    i64 ov = S1(NR_timer_getoverrun, id);
    CHECKV(ov == si.u.t.overrun, "timer_getoverrun as si_overrun", ov);
    S1(NR_timer_delete, id);
    while (S4(NR_rt_sigtimedwait, &set, &si, zero, 8) == SIGRT)
        ;
    set_mask(0);
}

/* A signalfd in an epoll set: readable once its signal is pending, and its
 * record says who sent it. */
static void case_signalfd_epoll(void)
{
    set_mask(BIT(SIGUSR2));
    u64 m = BIT(SIGUSR2);
    i64 sfd = S4(NR_signalfd4, -1, &m, 8, 0);
    i64 ep = S1(NR_epoll_create1, 0);
    struct { u32 ev; u32 pad; u64 data; } e = {1 /* EPOLLIN */, 0, 99}, o = {0, 0, 0};
    i64 r = S4(NR_epoll_ctl, ep, 1 /* EPOLL_CTL_ADD */, sfd, &e);
    CHECKV(r == 0, "epoll_ctl(signalfd)", r);
    r = S6(NR_epoll_pwait, ep, &o, 1, 0, 0, 8);
    CHECKV(r == 0, "nothing pending yet", r);
    kill_(getpid_(), SIGUSR2);
    r = S6(NR_epoll_pwait, ep, &o, 1, 1000, 0, 8);
    CHECKV(r == 1 && o.data == 99, "epoll sees the signalfd readable", r);
    u8 buf[128];
    r = S3(NR_read, sfd, buf, 128);
    u32 signo, pid;
    i32 code;
    memcpy(&signo, buf, 4);
    memcpy(&code, buf + 8, 4);
    memcpy(&pid, buf + 12, 4);
    CHECKV(r == 128 && signo == SIGUSR2 && code == 0 && pid == (u32)getpid_(),
           "its record: SIGUSR2, SI_USER, the sender's pid", r);
    S1(NR_close, ep);
    S1(NR_close, sfd);
    set_mask(0);
}

/* ppoll leaves the time not slept in its timeout when a signal ends it. */
static void case_ppoll_timeout(void)
{
    g_hits = 0;
    set_sa(SIGALRM, (void *)h_count, 0, 0);
    i64 it[4] = {0, 0, 0, 100000};   /* ITIMER_REAL: once, in 100 ms */
    S3(NR_setitimer, 0, it, 0);
    int p[2];
    S2(NR_pipe2, p, 0);
    struct { i32 fd; i16 ev, rev; } pf = {p[0], 1, 0};
    i64 ts[2] = {1, 0};
    i64 r = S6(NR_ppoll, &pf, 1, ts, 0, 8, 0);
    CHECKV(r == -EINTR && g_hits == 1, "ppoll ended by a handler: EINTR", r);
    i64 left_ms = (ts[0] * 1000000000 + ts[1]) / 1000000;
    CHECKV(left_ms > 600 && left_ms < 950, "the time it did not sleep, in its timeout (ms)", left_ms);
    S1(NR_close, p[0]);
    S1(NR_close, p[1]);
    set_dfl(SIGALRM);
}

/* ---- Syscall User Dispatch ------------------------------------------------------------------ */

static volatile u8 g_sud_sel;
static volatile i64 g_sud_code, g_sud_nr, g_sud_x0;
static volatile u32 g_sud_arch;
static void h_sys(int sig, ksiginfo *si, void *uc)
{
    (void)sig;
    g_sud_sel = 0;   /* ALLOW: its own calls (and the return) go through */
    g_sud_code = si->code;
    g_sud_nr = *(i32 *)((u8 *)si + 24);
    g_sud_arch = *(u32 *)((u8 *)si + 28);
    u64 *mc = (u64 *)((u8 *)uc + 184);
    g_sud_x0 = (i64)mc[0];
    mc[0] = 4242;   /* the blocked call's result, as an emulator would set it */
}
static void case_sud(void)
{
    g_sud_code = g_sud_nr = g_sud_x0 = 0;
    set_sa(SIGSYS, (void *)h_sys, SA_SIGINFO, 0);
    g_sud_sel = 1;   /* BLOCK */
    i64 r = S6(NR_prctl, 59 /* PR_SET_SYSCALL_USER_DISPATCH */, 1, 0, 0, (i64)&g_sud_sel, 0);
    CHECKV(r == 0, "PR_SET_SYSCALL_USER_DISPATCH on", r);
    i64 v = S1(NR_close, 77);
    CHECKV(v == 4242, "a blocked call: not made, its result the handler's", v);
    CHECKV(g_sud_code == 2 && g_sud_nr == NR_close && g_sud_x0 == 77 && g_sud_arch == 0xc00000b7,
           "SIGSYS: SYS_USER_DISPATCH, the call's number, x0 and arch; code", g_sud_code);
    CHECKV(getpid_() > 0 && g_sud_code == 2, "with the selector at ALLOW, calls are made", g_sud_code);
    r = S6(NR_prctl, 59, 0, 0, 0, 0, 0);
    CHECKV(r == 0, "PR_SET_SYSCALL_USER_DISPATCH off", r);
    r = S6(NR_prctl, 59, 0, 1, 0, 0, 0);
    CHECKV(r == -22, "off with a range: EINVAL", r);
    set_dfl(SIGSYS);
}

/* ---- queue limits, orphaned groups, a pty's job control, clones during injections ---------- */

enum { NR_openat = 56, NR_ioctl = 29, NR_getpgid = 155, NR_prlimit64 = 261 };

/* rt_sigqueueinfo past the queue's limit (RLIMIT_SIGPENDING; the loader's
 * is per process, 4096 unless the limit says less): EAGAIN; what was
 * queued is all there, in order, and once it is taken one queues again.
 * Under the loader only: plain qemu-aarch64 keeps one of each signal
 * itself, and Linux counts the limit per user. */
static void case_sigqueue_limit(void)
{
    set_mask(BIT(SIGRT));
    ksiginfo si;
    i64 n = 0, r = 0, me = getpid_();
    while (n < 1000000) {
        memset(&si, 0, sizeof(si));
        si.signo = SIGRT;
        si.code = -1;                /* SI_QUEUE */
        si.u.t.tid = (i32)me;        /* si_pid */
        si.u.t.value = (u64)n;       /* si_value */
        r = S3(NR_rt_sigqueueinfo, me, SIGRT, &si);
        if (r)
            break;
        n++;
    }
    CHECKV(r == -EAGAIN, "past the limit: EAGAIN", r);
    u64 lim[2] = {0, 0};
    S4(NR_prlimit64, 0, 11 /* RLIMIT_SIGPENDING */, 0, lim);
    i64 want = lim[0] && lim[0] < 1000000 ? (i64)lim[0] : 4096;
    CHECKV(n == want, "how many queued before EAGAIN", n);
    u64 set = BIT(SIGRT);
    i64 ts[2] = {0, 0};
    i64 got = 0;
    int order = 1;
    while (S4(NR_rt_sigtimedwait, &set, &si, ts, 8) == SIGRT) {
        if (si.u.t.value != (u64)got)
            order = 0;
        got++;
    }
    CHECKV(got == n, "each one queued is taken", got);
    CHECK(order, "they are taken in the order they were queued");
    memset(&si, 0, sizeof(si));
    si.signo = SIGRT;
    si.code = -1;
    r = S3(NR_rt_sigqueueinfo, me, SIGRT, &si);
    CHECKV(r == 0, "one queues again once they are taken", r);
    S4(NR_rt_sigtimedwait, &set, &si, ts, 8);
    set_mask(0);
}

/* A group left orphaned with a stopped member gets SIGHUP, then SIGCONT
 * (POSIX; Linux's kill_orphaned_pgrp). A middle process starts the child,
 * which execs orphan-child (a group of its own, then SIGSTOP), sees it
 * stop (WUNTRACED) and ends; the child reports through a pipe. */
static void case_orphan_hup(void)
{
    int res[2];
    S2(NR_pipe2, res, 0);
    i64 mid = fork_();
    if (mid == 0) {
        i64 c = fork_();
        if (c == 0) {
            char a1[4];
            a1[0] = (char)('0' + res[1] / 10), a1[1] = (char)('0' + res[1] % 10), a1[2] = 0;
            char *argv[] = {(char *)g_self, (char *)"orphan-child", a1, 0};
            S3(NR_execve, g_self, argv, g_envp);
            S1(NR_exit_group, 100);
        }
        i32 st = 0;
        i64 r = S4(NR_wait4, c, &st, 2 /* WUNTRACED */, 0);
        S1(NR_exit_group, r == c && (st & 0xff) == 0x7f ? 0 : 1);
    }
    i32 st = -1;
    S4(NR_wait4, mid, &st, 0, 0);
    CHECKV(st == 0, "the middle process saw its child stop (WUNTRACED); its status", st);
    struct { i32 fd; i16 ev, rev; } pf = {res[0], 1, 0};
    i64 ts[2] = {4, 0};
    char b[2] = {0, 0};
    if (S6(NR_ppoll, &pf, 1, ts, 0, 8, 0) == 1)
        S3(NR_read, res[0], b, 2);
    CHECK(b[0] == 'H', "the orphaned group's stopped member did not get SIGHUP");
    CHECK(b[1] == 'C', "the orphaned group's stopped member did not get SIGCONT (and go on)");
    S4(NR_wait4, -1, &st, 1 /* WNOHANG */, 0);   /* (it may be this process's child now) */
    S1(NR_close, res[0]);
    S1(NR_close, res[1]);
}

static volatile int g_oc_hup, g_oc_cont;
static void h_oc(int sig)
{
    if (sig == 1 /* SIGHUP */)
        g_oc_hup = 1;
    else
        g_oc_cont = 1;
}
static int orphan_child_main(const char *a1)
{
    int wfd = (a1[0] - '0') * 10 + (a1[1] - '0');
    S2(NR_setpgid, 0, 0);
    set_sa(1 /* SIGHUP */, (void *)h_oc, 0, 0);
    set_sa(SIGCONT, (void *)h_oc, 0, 0);
    kill_(getpid_(), SIGSTOP);
    u64 t0 = now_ns();
    while (!(g_oc_hup && g_oc_cont) && now_ns() - t0 < 3000000000ULL)
        sleep_ms(10);
    char b[2] = {g_oc_hup ? 'H' : '-', g_oc_cont ? 'C' : '-'};
    S3(NR_write, wfd, b, 2);
    return 0;
}

/* A pty's job control (TIOCGPGRP, TIOCSPGRP's rules, SIGWINCH): a child
 * starts a session and opens the pty's slave, its controlling terminal
 * from then on, and checks them; it exits with the number of the first
 * that failed. The parent, of another session, may not set the group. */
#define TIOCGPGRP_ 0x540f
#define TIOCSPGRP_ 0x5410
#define TIOCSWINSZ_ 0x5414
#define TIOCGPTN_ 0x80045430
#define TIOCSPTLCK_ 0x40045431

static int pty_child(const char *path, i32 other_pgid)
{
    if (S0(NR_setsid) != getpid_())
        return 1;
    i64 s = S4(NR_openat, -100, path, 2 /* O_RDWR */, 0);
    if (s < 0)
        return 2;
    i32 pg = 0;
    if (S3(NR_ioctl, s, TIOCGPGRP_, &pg) != 0 || pg != (i32)getpid_())
        return 3;   /* the session leader's group is in the foreground */
    pg = -1;
    if (S3(NR_ioctl, s, TIOCSPGRP_, &pg) != -22)
        return 4;   /* EINVAL */
    pg = 0x3ffffff0;
    if (S3(NR_ioctl, s, TIOCSPGRP_, &pg) != -3)
        return 5;   /* ESRCH: no such group */
    pg = other_pgid;
    if (S3(NR_ioctl, s, TIOCSPGRP_, &pg) != -1)
        return 6;   /* EPERM: a group of another session */
    pg = (i32)getpid_();
    if (S3(NR_ioctl, s, TIOCSPGRP_, &pg) != 0)
        return 7;
    g_hits = 0;
    set_sa(28 /* SIGWINCH */, (void *)h_count, 0, 0);
    u16 ws[4] = {30, 100, 0, 0};
    if (S3(NR_ioctl, s, TIOCSWINSZ_, ws) != 0)
        return 8;
    if (g_hits != 1)
        return 9;   /* a new size: SIGWINCH to the foreground group, this process */
    S3(NR_ioctl, s, TIOCSWINSZ_, ws);
    if (g_hits != 1)
        return 10;  /* the same size again: none */
    set_dfl(28);
    S1(NR_close, s);
    return 0;
}

static void case_pty_pgrp(void)
{
    i64 m = S4(NR_openat, -100, "/dev/ptmx", 2 | 0400 /* O_RDWR | O_NOCTTY */, 0);
    CHECKV(m >= 0, "open /dev/ptmx", m);
    if (m < 0)
        return;
    i32 zero = 0, n = -1;
    S3(NR_ioctl, m, TIOCSPTLCK_, &zero);
    S3(NR_ioctl, m, TIOCGPTN_, &n);
    char path[32] = "/dev/pts/";
    int k = 9;
    char d[12];
    int nd = 0;
    do
        d[nd++] = (char)('0' + n % 10);
    while ((n /= 10) > 0);
    while (nd)
        path[k++] = d[--nd];
    path[k] = 0;
    i64 my_pg = S1(NR_getpgid, 0);
    i64 pid = fork_();
    if (pid == 0)
        S1(NR_exit_group, pty_child(path, (i32)my_pg));
    i32 st = -1;
    S4(NR_wait4, pid, &st, 0, 0);
    CHECKV(st == 0,
           "in a session of its own with the pty as its terminal, the first check that failed (1 setsid, 2 open, "
           "3 TIOCGPGRP, 4 EINVAL, 5 ESRCH, 6 EPERM, 7 TIOCSPGRP, 8-10 SIGWINCH)",
           (st >> 8) & 0xff);
    i32 pg = (i32)my_pg;
    i64 r = S3(NR_ioctl, m, TIOCSPGRP_, &pg);
    CHECKV(r == -25, "TIOCSPGRP on a terminal that is not the caller's: ENOTTY", r);
    S1(NR_close, m);
}

/* Clones while asynchronous delivery holds the memory: a thread spins with
 * a handler and keeps getting signals, while another starts and ends short
 * threads without end. A thread started while a hold waits must be held
 * too before any code is written (the PC loader faults otherwise). */
i64 spawn_ct(u64 flags, void *stack_top, int (*fn)(void *), void *arg, volatile i32 *ctid);
__asm__(".text\n"
        ".global spawn_ct\n"
        ".type spawn_ct, %function\n"
        "spawn_ct:\n"
        "    stp x2, x3, [x1, #-16]!\n"
        "    mov x2, x4\n"   /* parent_tid: the tid, written before clone returns */
        "    mov x3, #0\n"   /* tls; x4 stays the child_tid that its exit clears */
        "    mov x8, #220\n"
        "    svc #0\n"
        "    cbz x0, 1f\n"
        "    ret\n"
        "1:  ldp x1, x0, [sp], #16\n"
        "    blr x1\n"
        "    mov x8, #93\n"
        "    svc #0\n"
        ".size spawn_ct, . - spawn_ct\n");

static volatile int g_ic_stop, g_ic_spin_tid, g_ic_hits, g_ic_clones, g_ic_done;
static u8 g_ic_stack[2][64 << 10] __attribute__((aligned(16)));
static void h_ic(int sig)
{
    (void)sig;
    g_ic_hits++;
}
static int ic_spin(void *a)
{
    (void)a;
    g_ic_spin_tid = (int)gettid_();
    while (!g_ic_stop)
        for (volatile int i = 0; i < 1000; i++)
            ;
    return 0;
}
static int ic_short(void *a)
{
    (void)a;
    for (volatile int i = 0; i < 2000; i++)
        ;
    return 0;
}
static int ic_cloner(void *a)
{
    (void)a;
    volatile i32 ct = 0;
    int k = 0;
    while (!g_ic_stop) {
        i64 t = spawn_ct(CLONE_THREAD_FLAGS | 0x00100000 /* PARENT_SETTID */ | 0x00200000 /* CHILD_CLEARTID */,
                         g_ic_stack[k] + sizeof(g_ic_stack[k]), ic_short, 0, &ct);
        if (t < 0)
            break;
        i32 v;
        while ((v = ct) != 0)
            S6(NR_futex, &ct, 0 /* FUTEX_WAIT */, v, 0, 0, 0);
        g_ic_clones++;
        k ^= 1;
    }
    g_ic_done = 1;
    return 0;
}
static void case_inject_clone(void)
{
    g_ic_stop = g_ic_spin_tid = g_ic_hits = g_ic_clones = g_ic_done = 0;
    set_sa(SIGUSR1, (void *)h_ic, 0, 0);
    thread(ic_spin, 0);
    wait_for(&g_ic_spin_tid, 2000);
    thread(ic_cloner, 0);
    u64 t0 = now_ns();
    while (now_ns() - t0 < 1500000000ULL) {
        tgkill_(g_ic_spin_tid, SIGUSR1);
        sleep_ms(3);
    }
    g_ic_stop = 1;
    wait_for(&g_ic_done, 2000);
    sleep_ms(50);
    CHECKV(g_ic_hits > 0, "the spinning thread's handler ran; times", g_ic_hits);
    CHECKV(g_ic_clones > 0, "threads were started and ended meanwhile; how many", g_ic_clones);
    set_dfl(SIGUSR1);
}

/* ---- CPU time ---------------------------------------------------------------------------- */

enum { NR_getrusage = 165, NR_times = 153 };

static u64 cpu_ns(int clk)
{
    i64 ts[2] = {0, 0};
    S2(NR_clock_gettime, clk, ts);
    return (u64)ts[0] * 1000000000ULL + (u64)ts[1];
}
/* Spins (the clock read now and then) until clk has gone on by ns, or
 * 4 s of real time pass: 1 if it did. */
static int spin_cpu(int clk, u64 ns)
{
    u64 c0 = cpu_ns(clk), t0 = now_ns();
    for (;;) {
        for (volatile int i = 0; i < 20000; i++)
            ;
        if (cpu_ns(clk) - c0 >= ns)
            return 1;
        if (now_ns() - t0 > 4000000000ULL)
            return 0;
    }
}
static volatile int g_prof, g_vtalrm;
static void h_prof(int sig)
{
    if (sig == 27)
        g_prof++;
    else
        g_vtalrm++;
}

/* The CPU clocks count what a thread runs, not the time it sleeps;
 * getrusage and times say the same; ITIMER_PROF, ITIMER_VIRTUAL and a
 * timer on CLOCK_PROCESS_CPUTIME_ID fire as CPU time goes by, never while
 * the process sleeps. */
static void case_cpu_time(void)
{
    u64 p0 = cpu_ns(2 /* CLOCK_PROCESS_CPUTIME_ID */), t0 = cpu_ns(3 /* CLOCK_THREAD_CPUTIME_ID */);
    CHECK(spin_cpu(3, 150000000ULL), "a spinning thread's CPU clock did not reach 150 ms in 4 s");
    u64 p1 = cpu_ns(2), t1 = cpu_ns(3);
    CHECKV(p1 - p0 >= 150000000ULL, "the process's CPU clock follows its thread's; ms", (i64)((p1 - p0) / 1000000));
    u64 self_clock = cpu_ns(-6 /* ~0 << 3 | 4 | 2: this thread, CPUCLOCK_SCHED */);
    CHECKV(self_clock >= t1, "this thread's clock as clock_getcpuclockid gives it; ms", (i64)(self_clock / 1000000));
    sleep_ms(200);
    u64 p2 = cpu_ns(2);
    CHECKV(p2 - p1 < 100000000ULL, "sleeping 200 ms costs CPU time; ms", (i64)((p2 - p1) / 1000000));
    struct { i64 us[4]; i64 rest[14]; } ru;
    memset(&ru, 0, sizeof(ru));
    S2(NR_getrusage, 0 /* RUSAGE_SELF */, &ru);
    u64 ru_ns = (u64)ru.us[0] * 1000000000ULL + (u64)ru.us[1] * 1000ULL + (u64)ru.us[2] * 1000000000ULL +
                (u64)ru.us[3] * 1000ULL;
    CHECKV(ru_ns >= 140000000ULL, "getrusage(RUSAGE_SELF): user and system time; ms", (i64)(ru_ns / 1000000));
    i64 tms[4] = {0, 0, 0, 0};
    S1(NR_times, tms);
    CHECKV(tms[0] + tms[1] >= 14, "times(): user and system ticks", tms[0] + tms[1]);
    i64 cur[2] = {0, 0};
    CHECKV(S2(NR_clock_gettime, -5 /* ~0 << 3 | 4 | 3: no such clock */, cur) == -22, "an invalid CPU clock: EINVAL",
           S2(NR_clock_gettime, -5, cur));

    /* ITIMER_PROF and ITIMER_VIRTUAL every 20 ms of CPU time: none while
     * the process sleeps, some while it spins. */
    g_prof = g_vtalrm = 0;
    set_sa(27 /* SIGPROF */, (void *)h_prof, SA_RESTART, 0);
    set_sa(26 /* SIGVTALRM */, (void *)h_prof, SA_RESTART, 0);
    i64 it[4] = {0, 20000, 0, 20000};   /* interval, value: 20 ms */
    S3(NR_setitimer, 2 /* ITIMER_PROF */, it, 0);
    S3(NR_setitimer, 1 /* ITIMER_VIRTUAL */, it, 0);
    sleep_ms(150);
    int slept_prof = g_prof + g_vtalrm;
    i64 got[4] = {0, 0, 0, 0};
    S2(NR_getitimer, 2, got);
    CHECKV(got[0] == 0 && got[1] == 20000, "getitimer(ITIMER_PROF): its interval; us", got[1]);
    spin_cpu(3, 200000000ULL);
    i64 zero[4] = {0, 0, 0, 0};
    S3(NR_setitimer, 2, zero, 0);
    S3(NR_setitimer, 1, zero, 0);
    CHECKV(slept_prof <= 1, "CPU-time timers fired while the process slept; times", slept_prof);
    CHECKV(g_prof >= 2, "SIGPROF while spinning 200 ms of CPU time, every 20 ms; times", g_prof);
    CHECKV(g_vtalrm >= 2, "SIGVTALRM while spinning 200 ms of CPU time, every 20 ms; times", g_vtalrm);
    set_dfl(27);
    set_dfl(26);

    /* timer_create on CLOCK_PROCESS_CPUTIME_ID, 50 ms of CPU time */
    g_hits = 0;
    set_sa(SIGUSR1, (void *)h_count, SA_RESTART, 0);
    struct { u64 value; i32 signo, notify; i32 tid; i32 pad[11]; } sev;
    memset(&sev, 0, sizeof(sev));
    sev.signo = SIGUSR1;
    i32 id = -1;
    i64 r = S3(NR_timer_create, 2, &sev, &id);
    CHECKV(r == 0, "timer_create(CLOCK_PROCESS_CPUTIME_ID)", r);
    i64 its[4] = {0, 0, 0, 50000000};
    S4(NR_timer_settime, id, 0, its, 0);
    sleep_ms(150);
    CHECKV(g_hits == 0, "a timer on CPU time fired while the process slept; times", g_hits);
    spin_cpu(3, 120000000ULL);
    CHECKV(g_hits == 1, "the timer on CPU time fired once its 50 ms were spent; times", g_hits);
    S1(NR_timer_delete, id);
    set_dfl(SIGUSR1);
}

/* A child's CPU time is its parent's to know once it is reaped: in wait4's
 * rusage, then RUSAGE_CHILDREN and times()'s cutime. The child execs
 * cpu-spin (a fork child here runs on its parent's thread until execve,
 * and its time there counts as the parent's). */
static void case_cpu_children(void)
{
    struct { i64 us[4]; i64 rest[14]; } ru, rc;
    memset(&rc, 0, sizeof(rc));
    S2(NR_getrusage, -1 /* RUSAGE_CHILDREN */, &rc);
    u64 before = (u64)rc.us[0] * 1000000ULL + (u64)rc.us[1];
    i64 pid = fork_();
    if (pid == 0) {
        char *argv[] = {(char *)g_self, (char *)"cpu-spin", 0};
        S3(NR_execve, g_self, argv, g_envp);
        S1(NR_exit_group, 100);
    }
    i32 st = -1;
    memset(&ru, 0, sizeof(ru));
    S4(NR_wait4, pid, &st, 0, &ru);
    CHECKV(st == 0, "the child's status", st);
    u64 us = (u64)ru.us[0] * 1000000ULL + (u64)ru.us[1] + (u64)ru.us[2] * 1000000ULL + (u64)ru.us[3];
    CHECKV(us >= 140000, "wait4's rusage: the child's CPU time; ms", (i64)(us / 1000));
    memset(&rc, 0, sizeof(rc));
    S2(NR_getrusage, -1, &rc);
    u64 after = (u64)rc.us[0] * 1000000ULL + (u64)rc.us[1] + (u64)rc.us[2] * 1000000ULL + (u64)rc.us[3];
    CHECKV(after - before >= 140000, "getrusage(RUSAGE_CHILDREN) after it; ms", (i64)((after - before) / 1000));
    i64 tms[4] = {0, 0, 0, 0};
    S1(NR_times, tms);
    CHECKV(tms[2] + tms[3] >= 14, "times(): the children's ticks", tms[2] + tms[3]);
}

/* storm: three threads spin with a handler, and the main one signals them
 * without end. For the quit's tests (signals-test.sh): injections are in
 * flight when it comes. */
static volatile int g_storm_tid[3];
static int storm_spin(void *a)
{
    g_storm_tid[(u64)a] = (int)gettid_();
    for (;;)
        for (volatile int i = 0; i < 1000; i++)
            ;
    return 0;
}
static int storm_main(void)
{
    set_sa(SIGUSR1, (void *)h_count, SA_RESTART, 0);
    for (u64 i = 0; i < 3; i++)
        thread(storm_spin, (void *)i);
    for (int i = 0; i < 3; i++)
        wait_for(&g_storm_tid[i], 2000);
    out("storm: running\n");
    for (;;) {
        for (int i = 0; i < 3; i++)
            tgkill_(g_storm_tid[i], SIGUSR1);
        sleep_ms(1);
    }
    return 0;
}

/* No table of pointers (it would need relocating): a chain of tests. Each
 * is X(name, function, runs under plain qemu-aarch64). */
#define CASES(X) \
    X("frame", case_frame, 1)                                        \
    X("sigreturn-edit", case_sigreturn_edit, 1)                      \
    X("nodefer-resethand", case_nodefer, 1)                          \
    X("queue", case_queue, 1)                                        \
    X("altstack", case_altstack, 0)                                  \
    X("async", case_async, 1)                                        \
    X("tgkill", case_tgkill, 1)                                      \
    X("restart-read", case_restart, 1)                               \
    X("eintr-read", case_eintr, 1)                                   \
    X("poll-eintr", case_poll_eintr, 1)                              \
    X("nanosleep", case_nanosleep, 1)                                \
    X("futex-restart", case_futex_restart, 1)                        \
    X("futex-eintr", case_futex_eintr, 1)                            \
    X("sigsuspend", case_sigsuspend, 1)                              \
    X("sigtimedwait", case_sigtimedwait, 1)                          \
    X("signalfd", case_signalfd, 1)                                  \
    X("itimer", case_itimer, 1)                                      \
    X("timer-create", case_timer_create, 1)                          \
    X("sigpipe", case_sigpipe, 1)                                    \
    X("sigchld", case_sigchld, 1)                                    \
    X("fork-mask", case_fork_mask, 1)                                \
    X("fork-handler", case_fork_handler, 1)                          \
    X("exec-reset", case_exec_reset, 0)                              \
    X("stop-cont", case_stop_cont, 0)                                \
    X("kill-spin", case_kill_spin, 0)                                \
    X("no-restorer", case_no_restorer, 1)                            \
    X("proc-status", case_proc_status, 1)                            \
    X("async-altstack", case_async_altstack, 1)                      \
    X("async-two", case_async_two, 1)                                \
    X("kill-spin-mt", case_kill_spin_mt, 0)                          \
    X("fork-child-alarm-kill", case_fork_child_alarm_kill, 1)        \
    X("fork-child-alarm-handler", case_fork_child_alarm_handler, 1)  \
    X("fork-child-killed-in-call", case_fork_child_killed_in_call, 1) \
    X("stop-mt", case_stop_mt, 0)                                    \
    X("sigchld-stop", case_sigchld_stop, 0)                          \
    X("waitid", case_waitid, 1)                                      \
    X("ppoll-mask", case_ppoll_mask, 1)                              \
    X("brk-trap", case_brk_trap, 1)                                  \
    X("setxid", case_setxid, 1)                                      \
    X("clone-stack-top", case_clone_stack_top, 1)                    \
    X("pcmove-x16", case_pcmove_x16, 1)                              \
    X("waitid-pidfd", case_waitid_pidfd, 1)                          \
    X("clone-pidfd", case_clone_pidfd, 1)                            \
    X("pidfd-signal", case_pidfd_signal, 0)                          \
    X("waitid-stop", case_waitid_stop, 0)                            \
    X("nocldwait", case_nocldwait, 0)                                \
    X("kill-zombie", case_kill_zombie, 1)                            \
    X("setsid-rules", case_setsid_rules, 1)                          \
    X("pdeathsig", case_pdeathsig, 0)                                \
    X("timer-overrun", case_timer_overrun, 1)                        \
    X("signalfd-epoll", case_signalfd_epoll, 1)                      \
    X("ppoll-timeout", case_ppoll_timeout, 1)                        \
    X("sud", case_sud, 0)                                            \
    X("sigqueue-limit", case_sigqueue_limit, 0)                      \
    X("orphan-hup", case_orphan_hup, 0)                              \
    X("pty-pgrp", case_pty_pgrp, 1)                                  \
    X("inject-clone", case_inject_clone, 1)                          \
    X("cpu-time", case_cpu_time, 1)                                  \
    X("cpu-children", case_cpu_children, 0)                          \
    X("restart-pending", case_restart_pending, 1)                    \
    X("restart-pending-tramp", case_restart_pending_tramp, 1)        \
    X("restart-pending-futex", case_restart_pending_futex, 1)        \
    X("restart-same-signal", case_restart_same_signal, 1)            \
    X("sigwait-term", case_sigwait_term, 1)                          \
    X("sigwait-term-tgkill", case_sigwait_term_tgkill, 1)            \
    X("sigwait-tstp", case_sigwait_tstp, 1)                          \
    X("sigwait-winch", case_sigwait_winch, 1)                        \
    X("sigwait-chld", case_sigwait_chld, 1)                          \
    X("brk-blocked", case_brk_blocked, 1)                            \
    X("resethand-flags", case_resethand_flags, 1)                    \
    X("wait-clone-kinds", case_wait_clone_kinds, 0)                  \
    X("orphan-clone", case_orphan_clone, 0)

int cmain(u64 *sp)
{
    i64 argc = (i64)sp[0];
    char **argv = (char **)(sp + 1);
    g_envp = argv + argc + 1;
    g_self = argv[0];
    const char *w = argc > 1 ? argv[1] : "all";
    if (seq(w, "spin-forever")) {
        for (volatile u64 i = 0;; i++)
            ;
    }
    if (seq(w, "exec-report"))
        return exec_report();
    if (seq(w, "spin-forever-mt")) {
        for (int i = 0; i < 3; i++)
            thread(mt_spin, 0);
        for (volatile u64 i = 0;; i++)
            ;
    }
    if (seq(w, "stop-child"))
        return stop_child_main();
    if (seq(w, "pdeath-child") && argc > 3)
        return pdeath_child_main(argv[2], argv[3]);
    if (seq(w, "orphan-child") && argc > 2)
        return orphan_child_main(argv[2]);
    if (seq(w, "storm"))
        return storm_main();
    /* A trap, or a call Syscall User Dispatch blocks, with no handler:
     * the program ends by its signal (SIGTRAP, SIGILL, SIGSYS), pid 1 too
     * (Linux's force_sig clears init's protection). signals-test.sh runs
     * these as the loader's first program. */
    if (seq(w, "brk-exit")) {
        __asm__ volatile("brk #0x3e8" ::: "memory");
        out("CONTINUED after a brk with no SIGTRAP handler\n");
        return 42;
    }
    if (seq(w, "hlt-exit")) {
        __asm__ volatile("hlt #0" ::: "memory");
        out("CONTINUED after a hlt with no SIGILL handler\n");
        return 43;
    }
    if (seq(w, "sud-exit")) {
        g_sud_sel = 0;   /* ALLOW while it is set up */
        if (S6(NR_prctl, 59 /* PR_SET_SYSCALL_USER_DISPATCH */, 1, 0, 0, (i64)&g_sud_sel, 0))
            return 2;
        g_sud_sel = 1;   /* BLOCK */
        i64 p = getpid_();
        g_sud_sel = 0;
        out("CONTINUED after a blocked call with no SIGSYS handler; getpid gave ");
        outn(p);
        out("\n");
        return 44;
    }
    if (seq(w, "cpu-spin"))
        return spin_cpu(3, 200000000ULL) ? 0 : 1;
    if (seq(w, "list") || seq(w, "list-linux")) {
        int lx = seq(w, "list-linux");
#define LIST(n, f, l)        \
    if (!lx || l)            \
        out(n), out("\n");
        CASES(LIST)
        return 0;
    }
    int any = 0;
#define RUN(n, f, l)                    \
    if (seq(w, "all") || seq(w, n)) {   \
        any = 1;                        \
        run(n, f);                      \
    }
    CASES(RUN)
    if (!any) {
        out("no such case\n");
        return 2;
    }
    if (seq(w, "all")) {
        if (g_fail) {
            outn(g_fail);
            out(" failed\n");
        } else {
            out("signals: all ok\n");
        }
    }
    return g_fail ? 1 : 0;
}

__asm__(".text\n.global _start\n_start:\n    mov x0, sp\n    bl cmain\n    mov x8, #94\n    svc #0\n");
