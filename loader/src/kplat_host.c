/* SPDX-License-Identifier: MIT
 *
 * The kernel's platform services on the PC (under qemu-aarch64): host
 * threads, waiting, futexes and the console (the terminal the loader runs
 * in: termios and window size pass through, so readline works; its Ctrl-C,
 * Ctrl-Z and new sizes go to the guest's foreground job).
 */
#define _GNU_SOURCE
#include "kernel.h"
#include "backend.h"
#include "netif.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

extern uint64_t ao_host_ctx_table[];

static __thread ao_thread *g_cur;
static pthread_condattr_t g_cattr;
static int g_cattr_init;

void klog(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "\033[2m[ubuntu-ounce] %s\033[0m\n", line);
}

void kcond_init(kcond_t *c)
{
    if (!g_cattr_init) {
        pthread_condattr_init(&g_cattr);
        pthread_condattr_setclock(&g_cattr, CLOCK_MONOTONIC);
        g_cattr_init = 1;
    }
    pthread_cond_init(c, &g_cattr);
}

/* As on the console (kplat_nx.c): the quit can wake a guest thread here,
 * and end it once the programs are given up on; a fork's hold parks it
 * before its call goes on. */
int kcond_wait(kcond_t *c, int64_t timeout_ns)
{
    ao_thread *self = g_cur;
    if (self)
        self->waiting_on = c;
    int r;
    if (timeout_ns < 0) {
        r = pthread_cond_wait(c, &k_lock) ? -1 : 0;
    } else {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t ns = (uint64_t)ts.tv_nsec + (uint64_t)timeout_ns;
        ts.tv_sec += (time_t)(ns / 1000000000ULL);
        ts.tv_nsec = (long)(ns % 1000000000ULL);
        r = pthread_cond_timedwait(c, &k_lock, &ts) == ETIMEDOUT ? -1 : 0;
    }
    if (self) {
        self->waiting_on = NULL;
        if (k_frozen)
            k_thread_exit(self);
        /* Its process ended (or ran execve) while it waited: the call it is
         * in must not go on with the process's files and memory. */
        if (self->old_mm)
            k_thread_leave(self);
        k_fork_park(self, 0);
        k_jc_park(self);   /* a stopped process's thread goes no further in its call (ksignal.c) */
    }
    return r;
}

void kcond_broadcast(kcond_t *c) { pthread_cond_broadcast(c); }

uint64_t k_now_ns(void) { return be_monotonic_ns(); }
uint64_t k_realtime_ns(void) { return be_realtime_ns(); }

/* A guest thread's CPU time (ksignal.c): its host thread's, from Linux's
 * per-thread CPU clock (MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED)), which
 * counts qemu's work for it too. */
uint64_t kplat_thread_cpu_ns(ao_thread *t)
{
    long tid = __atomic_load_n(&t->host_tid, __ATOMIC_SEQ_CST);
    if (tid <= 0)
        return 0;   /* (not started yet) */
    struct timespec ts;
    clockid_t id = (clockid_t)((~(unsigned)tid << 3) | 6);
    if (syscall(SYS_clock_gettime, id, &ts))
        return UINT64_MAX;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int k_futex_wait(uint32_t *addr, uint32_t val, int64_t timeout_ns)
{
    struct timespec ts, *tp = NULL;
    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000LL);
        ts.tv_nsec = (long)(timeout_ns % 1000000000LL);
        tp = &ts;
    }
    long r = syscall(SYS_futex, addr, FUTEX_WAIT_PRIVATE, val, tp, NULL, 0);
    if (r == 0)
        return 0;
    if (errno == EAGAIN)
        return -LX_EAGAIN;
    if (errno == ETIMEDOUT)
        return -LX_ETIMEDOUT;
    return 0; /* EINTR: a spurious wake-up is allowed */
}

int k_futex_wake(uint32_t *addr, int n)
{
    long r = syscall(SYS_futex, addr, FUTEX_WAKE_PRIVATE, n, NULL, NULL, 0);
    return r < 0 ? 0 : (int)r;
}

void k_yield(void) { sched_yield(); }

ao_thread *k_current(void) { return g_cur; }
task *k_task(void) { return g_cur ? g_cur->task : NULL; }

ao_thread *k_thread_alloc(void)
{
    ao_thread *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    size_t hs = K_GUARD + K_HOST_STACK;
    t->host_stack = malloc(hs);
    if (!t->host_stack) {
        free(t);
        return NULL;
    }
    t->host_stack_size = hs;
    t->host_sp = ((uint64_t)(uintptr_t)t->host_stack + hs) & ~15ULL;
    k_host_stack_init(t);
    return t;
}

void k_thread_free(ao_thread *t)
{
    if (!t)
        return;
    free(t->host_stack);
    free(t);
}

static void *thread_entry(void *arg)
{
    ao_thread *t = arg;
    /* host/main.c's crash report runs on this (a fault may be a stack's),
     * and so does a fork's hold (below): never the guest's stack. */
    static __thread char altstack[64 << 10];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    sigaltstack(&ss, NULL);
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(t->host_tp));
    long tid = gettid();
    if (tid <= 0 || tid >= AO_HOST_CTX_SLOTS) {
        /* entry.S could not find this thread's context: better to stop
         * here, saying why, than to run with another thread's. */
        fprintf(stderr, "[ubuntu-ounce] host thread id %ld is beyond the context table\n", tid);
        abort();
    }
    ao_host_ctx_table[tid] = (uint64_t)(uintptr_t)t;
    /* g_cur first: once host_tid is published, a fork's hold may signal
     * this thread, and its handler needs k_current(). */
    g_cur = t;
    __atomic_store_n(&t->host_tid, tid, __ATOMIC_SEQ_CST);
    ao_resume(t);
}

/* ---- a fork's hold on a thread that runs its own code (proc.c) ----------------
 * The PC cannot pause a thread from outside: the hold sends it HOLD_SIG,
 * and the handler parks it (k_fork_park_signal) until the hold ends. The
 * handler may have stopped guest code, whose TPIDR_EL0 is the guest's
 * thread pointer, not bionic's: nothing in it may use the loader's TLS
 * (errno, g_cur, bionic itself) before it has set the loader's again, and
 * it puts the guest's back before it returns (a signal frame does not keep
 * TPIDR_EL0). It finds its context as entry.S does, by thread id; one that
 * is in the loader (in_kernel), or not held, is left alone: it parks in
 * ao_dispatch. A signal that came to nothing is sent again (proc.c). */
#define HOLD_SIG SIGUSR2

static long raw_gettid(void)
{
    register long x8 __asm__("x8") = SYS_gettid;
    register long x0 __asm__("x0");
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    return x0;
}

__attribute__((no_stack_protector)) static void hold_signal(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    (void)uc;
    long tid = raw_gettid();
    ao_thread *t = tid > 0 && tid < AO_HOST_CTX_SLOTS ? (ao_thread *)(uintptr_t)ao_host_ctx_table[tid] : NULL;
    if (!t || __atomic_load_n(&t->host_tid, __ATOMIC_SEQ_CST) != tid ||
        __atomic_load_n(&t->in_kernel, __ATOMIC_SEQ_CST) ||
        !(__atomic_load_n(&t->fork_hold, __ATOMIC_SEQ_CST) || (t->task && t->task->jc_stopped)))
        return;
    /* Where its code stopped, as the console reads it with
     * svcGetThreadContext3 (asynchronous signal delivery patches that
     * instruction: ksignal.c). Read only: the frame is not changed. */
    __atomic_store_n(&t->paused_pc, (uint64_t)((ucontext_t *)uc)->uc_mcontext.pc, __ATOMIC_SEQ_CST);
    uint64_t tp;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(t->host_tp) : "memory");
    k_fork_park_signal(t);   /* (another file: nothing of it runs before the msr) */
    __asm__ volatile("msr tpidr_el0, %0" : : "r"(tp) : "memory");
}

static void hold_install(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = hold_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(HOLD_SIG, &sa, NULL);
}

int kplat_hold(ao_thread *t)
{
    long tid = __atomic_load_n(&t->host_tid, __ATOMIC_SEQ_CST);
    if (tid > 0)   /* (0: not at thread_entry yet; the next round sends it) */
        syscall(SYS_tgkill, getpid(), tid, HOLD_SIG);
    return 0;
}

void kplat_unhold(ao_thread *t) { (void)t; }   /* (it parks in k_fork_park, which the hold's end wakes) */

/* (The PC never pauses a thread: a held one parks in its signal handler,
 * and ends there when its process left the memory.) */
void kplat_abandon(ao_thread *t) { (void)t; }

int k_thread_start(ao_thread *t, task *owner)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, hold_install);
    t->task = owner;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, 256 << 10);
    pthread_t th;
    int r = pthread_create(&th, &a, thread_entry, t);
    pthread_attr_destroy(&a);
    if (r)
        return -1;
    k_live_add(t);
    return 0;
}

void k_thread_exit(ao_thread *t)
{
    k_live_del(t);
    /* Its slot goes too: a crash report or a hold's signal on a later host
     * thread with this id must not take this context for its own. */
    long tid = t->host_tid;
    if (tid > 0 && tid < AO_HOST_CTX_SLOTS && ao_host_ctx_table[tid] == (uint64_t)(uintptr_t)t)
        ao_host_ctx_table[tid] = 0;
    g_cur = NULL;
    ao_unlock(&k_lock);
    /* The context and its host stack stay allocated: this thread is still
     * running on that stack until it is gone. */
    pthread_exit(NULL);
}

/* ---- the console ---------------------------------------------------------- */

typedef struct {
    int rfd, wfd;
} console;

/* ---- the PC's own terminal and job control ----------------------------------
 * Run on the user's terminal (no -p), the loader is one program of the
 * host's shell, and the terminal's Ctrl-C, Ctrl-\ and Ctrl-Z (its ISIG,
 * which the guest sets through TCSETS) and a new size reach it as the
 * host's SIGINT, SIGQUIT, SIGTSTP and SIGWINCH: they ended or stopped qemu
 * itself. They go to the guest's foreground process group instead, as a
 * terminal's would (design:signals, "PC host terminal forwarding"): the
 * group the guest named with TIOCSPGRP (bash's job control), else pid 1's.
 * A background reader of the terminal stops (SIGTTIN), and a read ends for
 * a signal (ERESTARTSYS), as on the console's terminal (tty_tcp.c).
 * AO_HOST_SIGNALS=0 leaves the four signals to the host: qemu ends or
 * stops, as before. The handler runs on whatever thread the host picks,
 * maybe in guest code with the guest's thread pointer: it only writes the
 * signal's number into a pipe with a raw system call, and a thread of the
 * loader's own sends the signal on. */
static int g_con_fg;            /* the guest's foreground group on the PC's terminal (0: none named) */
static int g_fwd[2] = {-1, -1};
#define CON_SLICE_MS 50         /* a reader looks at its signals this often */

__attribute__((no_stack_protector)) static void fwd_signal(int sig)
{
    unsigned char b = (unsigned char)sig;
    register long x8 __asm__("x8") = SYS_write;
    register long x0 __asm__("x0") = g_fwd[1];
    register long x1 __asm__("x1") = (long)&b;
    register long x2 __asm__("x2") = 1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
}

/* The group a terminal's signal goes to: the one named, while it has a
 * member, else pid 1's. */
static int con_fg(void)
{
    if (g_con_fg > 0)
        for (task *t = k_tasks; t; t = t->next)
            if (t->state == TASK_RUNNING && t->pgid == g_con_fg)
                return g_con_fg;
    return k_init_task && k_init_task->state == TASK_RUNNING ? k_init_task->pgid : 0;
}

static void fwd_service(void *arg)
{
    (void)arg;
    for (;;) {
        unsigned char b[16];
        ssize_t n = read(g_fwd[0], b, sizeof(b));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        ao_lock(&k_lock);
        int fg = con_fg();
        for (ssize_t i = 0; i < n && fg > 0; i++)
            k_signal_pgrp(fg, b[i]);   /* (the PC's signal numbers are Linux's) */
        ao_unlock(&k_lock);
    }
}

/* Once, when the console is the PC's terminal (host_console_fds). */
static void host_signals_start(void)
{
    const char *e = getenv("AO_HOST_SIGNALS");
    if ((e && !strcmp(e, "0")) || !isatty(0) || g_fwd[0] >= 0 || pipe2(g_fwd, O_CLOEXEC))
        return;
    fcntl(g_fwd[1], F_SETFL, O_NONBLOCK);   /* (the handler never waits: a signal too many is lost) */
    kplat_service_thread(fwd_service, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fwd_signal;
    sa.sa_flags = SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    static const int sigs[] = {SIGINT, SIGQUIT, SIGTSTP, SIGWINCH};
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
        sigaction(sigs[i], &sa, NULL);
}

/* TIOCGPGRP and TIOCSPGRP on the PC's terminal: the guest's foreground
 * group, which the host's terminal never hears of (qemu stays in the
 * host's foreground). */
static long con_pgrp_ioctl(int fd, unsigned long req, uint64_t arg)
{
    if (!isatty(fd))
        return -LX_ENOTTY;
    int sid = k_console_sid();
    if (req == LX_TIOCGPGRP) {
        task *t = k_task();
        int pg = g_con_fg > 0 ? g_con_fg : t ? t->pgid : 1;
        return copy_to_user(arg, &pg, 4) ? -LX_EFAULT : 0;
    }
    long bg = k_tty_job_check(sid, g_con_fg, LX_SIGTTOU);   /* (a background caller stops first) */
    if (bg)
        return bg == -LX_EIO ? -LX_ENOTTY : bg;
    int pg;
    if (copy_from_user(&pg, arg, 4))
        return -LX_EFAULT;
    long ok = k_tty_check_pgrp(sid, pg);
    if (ok)
        return ok;
    g_con_fg = pg;
    return 0;
}

/* The terminal may keep a reader waiting for ever: it reads without k_lock
 * into a buffer of the loader's own, so that a fork's hold (proc.c) need
 * not wait for it, and copies into guest memory once the hold lets it. */
static long con_read(kfile *f, void *buf, size_t len)
{
    console *c = f->priv;
    char tmp[16 << 10];
    if (len > sizeof(tmp))
        len = sizeof(tmp);
    ao_thread *self = k_current();
    long bg = k_tty_job_check(k_console_sid(), g_con_fg, LX_SIGTTIN);   /* a background reader stops */
    if (bg)
        return bg;
    if (self)
        self->unlocked_safe = 1;
    ao_unlock(&k_lock);
    ssize_t r = 0;
    int stop = 0;
    for (;;) {
        /* In slices: a signal for the reader (a forwarded Ctrl-C) ends the
         * wait, as on the console's terminal. (A hold's signal sent as it
         * came here, or a host one: EINTR, which the guest is not to see.) */
        struct pollfd pf = {c->rfd, POLLIN, 0};
        int ready = poll(&pf, 1, CON_SLICE_MS);
        int perr = errno;
        /* Looked at before every read too: a reader whose process was
         * stopped meanwhile (Ctrl-Z) reads nothing, as on Linux, so that
         * the line typed next goes to the shell. Its call ends; delivery
         * parks it (k_jc_park), and the read is made again once it is
         * continued. (A signal ends only a wait: input that is there is
         * read first, as Linux's tty does.) */
        ao_lock(&k_lock);
        stop = self && ((self->task && self->task->jc_stopped) || (ready <= 0 && k_signal_interrupts(self)));
        ao_unlock(&k_lock);
        if (stop)
            break;
        if (ready > 0 || (ready < 0 && perr != EINTR)) {
            r = read(c->rfd, tmp, len);
            if (r >= 0 || errno != EINTR)
                break;
        }
    }
    int e = errno;
    ao_lock(&k_lock);
    if (self) {
        self->unlocked_safe = 0;
        k_fork_park(self, 0);
        /* Its process ran execve (or ended) while it read: buf belonged to
         * the memory it gave up, and the same address may be the new
         * program's now. The input is lost, as on Linux. */
        if (self->old_mm)
            k_thread_leave(self);
    }
    if (stop)
        return -LX_ERESTARTSYS;   /* (restarted after an SA_RESTART handler: ksignal.c) */
    if (r < 0)
        return e == EINTR ? -LX_EINTR : -LX_EIO;
    if (!self) {
        memcpy(buf, tmp, (size_t)r);
        return r;
    }
    /* (Checked again: the memory may have changed while k_lock was free.) */
    return copy_to_user((uint64_t)(uintptr_t)buf, tmp, (size_t)r) ? -LX_EFAULT : r;
}

static long con_write(kfile *f, const void *buf, size_t len)
{
    console *c = f->priv;
    ssize_t r = write(c->wfd, buf, len);
    return r < 0 ? -LX_EIO : r;
}

static int con_poll(kfile *f)
{
    console *c = f->priv;
    struct pollfd p = {c->rfd, POLLIN, 0};
    int r = LX_POLLOUT;
    if (poll(&p, 1, 0) > 0 && (p.revents & POLLIN))
        r |= LX_POLLIN;
    return r;
}

long tty_console_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    console *c = f->priv;
    int fd = c->rfd;
    if (req == LX_TIOCGPGRP || req == LX_TIOCSPGRP)
        return con_pgrp_ioctl(fd, req, arg);   /* the guest's foreground group (above) */
    switch (req) {
    case LX_TCGETS:
    case LX_TCSETS:
    case LX_TCSETSW:
    case LX_TCSETSF:
    case LX_TCGETS2:
    case LX_TCSETS2:
    case LX_TCSETSW2:
    case LX_TCSETSF2:
    case LX_TIOCGWINSZ:
    case LX_TIOCSWINSZ:
    case LX_FIONREAD: {
        /* The PC's kernel speaks the same ABI: pass the call on, through a
         * kernel-side copy of the argument. */
        uint8_t tmp[64];
        size_t sz = req == LX_TIOCGWINSZ || req == LX_TIOCSWINSZ ? sizeof(lx_winsize)
                  : req == LX_FIONREAD ? 4
                  : (req >> 16) == 0x802c || (req >> 16) == 0x402c ? sizeof(lx_termios2) : sizeof(lx_termios);
        int in = req == LX_TCSETS || req == LX_TCSETSW || req == LX_TCSETSF || req == LX_TIOCSWINSZ ||
                 req == LX_TCSETS2 || req == LX_TCSETSW2 || req == LX_TCSETSF2;
        if (in && copy_from_user(tmp, arg, sz))
            return -LX_EFAULT;
        if (ioctl(fd, req, tmp) < 0)
            return errno == ENOTTY ? -LX_ENOTTY : -LX_EINVAL;
        if (!in && copy_to_user(arg, tmp, sz))
            return -LX_EFAULT;
        return 0;
    }
    case LX_TIOCGPGRP: {
        if (!isatty(fd))
            return -LX_ENOTTY;
        task *t = k_task();
        int pg = t ? t->pgid : 1;
        return copy_to_user(arg, &pg, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCSPGRP:
        return isatty(fd) ? 0 : -LX_ENOTTY;
    case LX_TIOCSCTTY:
        return isatty(fd) ? k_console_sctty() : -LX_ENOTTY;
    case LX_TIOCNOTTY:   /* (its SIGHUP to the guest's foreground group: con_fg) */
        return isatty(fd) ? k_console_notty(con_fg()) : -LX_ENOTTY;
    case LX_TIOCGSID: {
        if (!isatty(fd))
            return -LX_ENOTTY;
        int sid = k_console_sid();
        return copy_to_user(arg, &sid, 4) ? -LX_EFAULT : 0;
    }
    }
    return -LX_ENOTTY;
}

static void con_close(kfile *f) { free(f->priv); }

static const fops con_fops = {
    .read = con_read,
    .write = con_write,
    .ioctl = tty_console_ioctl,
    .poll = con_poll,
    .close = con_close,
};

static kfile *console_file(int rfd, int wfd, int flags)
{
    kfile *f = kfile_new(&con_fops, flags);
    console *c = malloc(sizeof(*c));
    c->rfd = rfd;
    c->wfd = wfd;
    f->priv = c;
    snprintf(f->path, sizeof(f->path), "/dev/console");   /* (as tty_tcp.c's: login reopens it by name) */
    return f;
}

int tty_tcp_active(void);
kfile *tty_tcp_file(int flags);

kfile *tty_open_console(void)
{
    return tty_tcp_active() ? tty_tcp_file(LX_O_RDWR) : console_file(0, 1, LX_O_RDWR);
}

fdtable *host_console_fds(void)
{
    fdtable *f = fdt_new();
    if (tty_tcp_active()) {
        f->fd[0] = tty_tcp_file(LX_O_RDONLY);
        f->fd[1] = tty_tcp_file(LX_O_WRONLY);
        f->fd[2] = tty_tcp_file(LX_O_WRONLY);
        return f;
    }
    f->fd[0] = console_file(0, 1, LX_O_RDONLY);
    f->fd[1] = console_file(0, 1, LX_O_WRONLY);
    f->fd[2] = console_file(0, 2, LX_O_WRONLY);
    host_signals_start();   /* the terminal's Ctrl-C and its kind go to the guest (above) */
    return f;
}

static void *spawn_entry(void *arg)
{
    void **a = arg;
    void (*fn)(void *) = (void (*)(void *))a[0];
    void *x = a[1];
    free(a);
    fn(x);
    return NULL;
}

void kplat_service_thread(void (*fn)(void *), void *arg);
int kplat_join_services(int64_t timeout_ns) { (void)timeout_ns; return 0; }
void k_reap_threads(void) {}

void host_spawn(void (*fn)(void *), void *arg) { kplat_service_thread(fn, arg); }

void kplat_service_thread(void (*fn)(void *), void *arg)
{
    void **a = malloc(2 * sizeof(void *));
    a[0] = (void *)fn;
    a[1] = arg;
    pthread_t th;
    pthread_create(&th, NULL, spawn_entry, a);
    pthread_detach(th);
}

/* ---- host sockets (hsock_*, kernel.h) --------------------------------------
 * The PC's own sockets, through bionic. bionic speaks Linux's ABI, so the
 * values change only in name (hsock_map.h); errno passes through. Sends
 * never raise SIGPIPE in the loader (MSG_NOSIGNAL). The watcher's wait is
 * poll() with a pipe that hsock_kick writes to.
 *
 * The console's rules, by default (the PC's own way with AO_NET_V6=1):
 *   - no AF_INET6 (bsd:u has none): sock.c's tier 1 serves IPv6 sockets;
 *   - ICMP only through a raw socket (FreeBSD has no ping sockets). The PC
 *     gives a raw one to root only, so for others it is made of the PC's
 *     own ping socket (net.ipv4.ping_group_range): see "raw ICMP" below.
 *     AO_NET_RAW=0 refuses raw ICMP, as bsd:u may, to try that path. */
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include "hsock_map.h"

static int env_flag(const char *name, int dflt)
{
    const char *e = getenv(name);
    return e && *e ? e[0] != '0' : dflt;
}

/* ---- raw ICMP over the PC's ping socket ---------------------------------------
 * What a raw ICMP socket does for ping, made of a ping socket: an echo
 * request goes out with the identifier it carries (the ping socket is bound
 * to it: its "port"), and a reply comes back with an IPv4 header in front,
 * as a raw socket gives it, and that identifier again. */
#define PR_MAX 4096
static struct {
    uint8_t on, bound;
    uint16_t id;        /* the identifier the sender chose, network order */
} g_pr[PR_MAX];

static int pr_socket(void)
{
    int h = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMP);
    if (h < 0)
        return -1;
    if (h >= PR_MAX) {
        close(h);
        return -1;
    }
    g_pr[h].on = 1;
    g_pr[h].bound = 0;
    g_pr[h].id = 0;
    return h;
}

static uint16_t pr_csum(const uint8_t *p, size_t n)
{
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1)
        sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static long pr_send(int h, const uint8_t *buf, size_t len, const struct sockaddr_in *to)
{
    if (len < 8 || buf[0] != 8 || buf[1] != 0)
        return -LX_EPERM;   /* a ping socket sends echo requests only */
    uint16_t id;
    memcpy(&id, buf + 4, 2);
    if (!g_pr[h].bound) {
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = id};
        if (bind(h, (struct sockaddr *)&a, sizeof(a))) {
            a.sin_port = 0;   /* taken by another ping socket: any, the reply's is put back */
            bind(h, (struct sockaddr *)&a, sizeof(a));
        }
        g_pr[h].bound = 1;
        g_pr[h].id = id;
    }
    ssize_t r = sendto(h, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT, (const struct sockaddr *)to, sizeof(*to));
    return r < 0 ? (errno > 0 ? -errno : -LX_EIO) : r;
}

static long pr_recv(int h, uint8_t *buf, size_t len, int flags, struct sockaddr_in *from)
{
    static uint8_t pkt[20 + 65536];   /* (hsock_* run with k_lock held) */
    socklen_t fl = sizeof(*from);
    ssize_t n = recvfrom(h, pkt + 20, sizeof(pkt) - 20, (flags & MSG_PEEK) | MSG_DONTWAIT, (struct sockaddr *)from,
                         &fl);
    if (n < 0)
        return errno > 0 ? -errno : -LX_EIO;
    if (n >= 8) {
        memcpy(pkt + 24, &g_pr[h].id, 2);
        pkt[22] = pkt[23] = 0;
        uint16_t c = pr_csum(pkt + 20, (size_t)n);
        pkt[22] = (uint8_t)(c >> 8);
        pkt[23] = (uint8_t)c;
    }
    size_t tot = 20 + (size_t)n;
    uint8_t *ip = pkt;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    ip[2] = (uint8_t)(tot >> 8);
    ip[3] = (uint8_t)tot;
    ip[8] = 64;   /* (the ping socket does not say) */
    ip[9] = IPPROTO_ICMP;
    memcpy(ip + 12, &from->sin_addr, 4);
    if ((ntohl(from->sin_addr.s_addr) >> 24) == 127)
        memcpy(ip + 16, &from->sin_addr, 4);
    uint16_t c = pr_csum(ip, 20);
    ip[10] = (uint8_t)(c >> 8);
    ip[11] = (uint8_t)c;
    size_t m = tot < len ? tot : len;
    memcpy(buf, pkt, m);
    return (flags & MSG_TRUNC) ? (long)tot : (long)m;
}

static int g_kick[2] = {-1, -1};
static pthread_once_t g_kick_once = PTHREAD_ONCE_INIT;

static void kick_init(void)
{
    if (pipe2(g_kick, O_NONBLOCK | O_CLOEXEC))
        g_kick[0] = g_kick[1] = -1;
}

static int neg_errno(void) { return errno > 0 ? -errno : -LX_EIO; }

int hsock_socket(int family, int type, int proto)
{
    int f = hs_family(family), t = hs_type(type), p = hs_proto(proto);
    if (f < 0 || f == AF_UNSPEC)
        return -LX_EAFNOSUPPORT;
    if (t < 0)
        return -LX_ESOCKTNOSUPPORT;
    if (p < 0)
        return -LX_EPROTONOSUPPORT;
    static int v6 = -1, raw = -1;
    if (v6 < 0) {
        v6 = env_flag("AO_NET_V6", 0);
        raw = env_flag("AO_NET_RAW", 1);
    }
    if (family == LX_AF_INET6 && !v6)
        return -LX_EAFNOSUPPORT;   /* as bsd:u */
    if (proto == LX_IPPROTO_ICMP && type != LX_SOCK_RAW)
        return -LX_EPROTONOSUPPORT;   /* FreeBSD has no ping sockets */
    if (family == LX_AF_INET && type == LX_SOCK_RAW && proto == LX_IPPROTO_ICMP && !raw)
        return -LX_EPERM;
    int h = socket(f, t | SOCK_NONBLOCK | SOCK_CLOEXEC, p);
    if (h < 0 && (errno == EPERM || errno == EACCES) && family == LX_AF_INET && type == LX_SOCK_RAW &&
        proto == LX_IPPROTO_ICMP) {
        int e = errno;
        h = pr_socket();
        if (h < 0)
            errno = e;
    }
    return h < 0 ? neg_errno() : h;
}

void hsock_close(int h)
{
    if (h >= 0 && h < PR_MAX)
        g_pr[h].on = 0;
    close(h);
}

int hsock_bind(int h, const void *addr, uint32_t len)
{
    struct sockaddr_storage a;
    socklen_t al;
    int rc = hs_addr_in(addr, len, &a, &al);
    if (rc)
        return rc;
    return bind(h, (struct sockaddr *)&a, al) ? neg_errno() : 0;
}

int hsock_connect(int h, const void *addr, uint32_t len)
{
    struct sockaddr_storage a;
    socklen_t al;
    int rc = hs_addr_in(addr, len, &a, &al);
    if (rc)
        return rc;
    return connect(h, (struct sockaddr *)&a, al) ? neg_errno() : 0;
}

int hsock_listen(int h, int backlog) { return listen(h, backlog) ? neg_errno() : 0; }

int hsock_accept(int h, void *addr, uint32_t *len)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    int n = accept4(h, (struct sockaddr *)&a, &al, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (n < 0)
        return neg_errno();
    if (addr && len)
        *len = hs_addr_out(&a, addr);
    return n;
}

long hsock_sendto(int h, const void *buf, size_t len, int flags, const void *addr, uint32_t alen)
{
    struct sockaddr_storage a;
    socklen_t al = 0;
    if (addr && alen) {
        int rc = hs_addr_in(addr, alen, &a, &al);
        if (rc)
            return rc;
    }
    if (h >= 0 && h < PR_MAX && g_pr[h].on) {
        if (!al || a.ss_family != AF_INET)
            return -LX_EDESTADDRREQ;
        return pr_send(h, buf, len, (const struct sockaddr_in *)&a);
    }
    ssize_t r = sendto(h, buf, len, hs_msgflags(flags) | MSG_NOSIGNAL | MSG_DONTWAIT,
                       al ? (struct sockaddr *)&a : NULL, al);
    return r < 0 ? neg_errno() : r;
}

long hsock_recvfrom(int h, void *buf, size_t len, int flags, void *addr, uint32_t *alen)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    if (h >= 0 && h < PR_MAX && g_pr[h].on) {
        long n = pr_recv(h, buf, len, hs_msgflags(flags), (struct sockaddr_in *)&a);
        if (n >= 0 && addr && alen)
            *alen = hs_addr_out(&a, addr);
        return n;
    }
    ssize_t r = recvfrom(h, buf, len, hs_msgflags(flags) | MSG_DONTWAIT, (struct sockaddr *)&a, &al);
    if (r < 0)
        return neg_errno();
    if (addr && alen)
        *alen = al ? hs_addr_out(&a, addr) : 0;
    return r;
}

int hsock_setsockopt(int h, int level, int name, const void *val, uint32_t len)
{
    int hl, hn;
    int rc = hs_option(level, name, &hl, &hn);
    if (rc)
        return rc;
    uint8_t v[64];
    socklen_t vl;
    rc = hs_optval_in(level, name, val, len, v, &vl);
    if (rc)
        return rc;
    return setsockopt(h, hl, hn, v, vl) ? neg_errno() : 0;
}

int hsock_getsockopt(int h, int level, int name, void *val, uint32_t *len)
{
    int hl, hn;
    int rc = hs_option(level, name, &hl, &hn);
    if (rc)
        return rc;
    socklen_t vl = *len > 64 ? 64 : *len;
    if (getsockopt(h, hl, hn, val, &vl))
        return neg_errno();
    *len = vl;
    hs_optval_out(level, name, val, vl);
    return 0;
}

int hsock_name(int h, int peer, void *addr, uint32_t *len)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    int r = peer ? getpeername(h, (struct sockaddr *)&a, &al) : getsockname(h, (struct sockaddr *)&a, &al);
    if (r)
        return neg_errno();
    *len = hs_addr_out(&a, addr);
    return 0;
}

int hsock_shutdown(int h, int how)
{
    int hh = how == LX_SHUT_RD ? SHUT_RD : how == LX_SHUT_WR ? SHUT_WR : SHUT_RDWR;
    return shutdown(h, hh) ? neg_errno() : 0;
}

int hsock_poll(int h)
{
    struct pollfd p = {h, (short)hs_pollev(LX_POLLIN | LX_POLLOUT | LX_POLLPRI | LX_POLLRDHUP), 0};
    if (poll(&p, 1, 0) <= 0)
        return 0;
    return lx_pollev(p.revents);
}

int hsock_nread(int h)
{
    int n = 0;
    return ioctl(h, FIONREAD, &n) ? neg_errno() : n;
}

int hsock_wait(hsock_pollfd *fds, int n, int timeout_ms)
{
    pthread_once(&g_kick_once, kick_init);
    struct pollfd stack[64];
    struct pollfd *p = n + 1 <= 64 ? stack : malloc(sizeof(*p) * (size_t)(n + 1));
    if (!p)
        return 0;
    for (int i = 0; i < n; i++) {
        p[i].fd = fds[i].h;
        p[i].events = (short)hs_pollev(fds[i].events);
        p[i].revents = 0;
        fds[i].revents = 0;
    }
    p[n].fd = g_kick[0];
    p[n].events = POLLIN;
    p[n].revents = 0;
    if (g_kick[0] < 0 && (timeout_ms < 0 || timeout_ms > 20))
        timeout_ms = 20;   /* no kick: look again soon */
    int r = poll(p, (nfds_t)(n + 1), timeout_ms);
    int ready = 0;
    if (r > 0) {
        for (int i = 0; i < n; i++) {
            fds[i].revents = lx_pollev(p[i].revents);
            if (fds[i].revents)
                ready++;
        }
        if (p[n].revents & POLLIN) {
            char b[64];
            while (read(g_kick[0], b, sizeof(b)) > 0)
                ;
        }
    }
    if (p != stack)
        free(p);
    return ready;
}

void hsock_kick(void)
{
    pthread_once(&g_kick_once, kick_init);
    if (g_kick[1] >= 0) {
        char c = 1;
        if (write(g_kick[1], &c, 1) < 0) {
            /* full: a kick is already waiting */
        }
    }
}

/* ---- the network (netif.h) -------------------------------------------------
 * AO_NETFIX=FILE: a fixture, read again at each reading, for tests that
 * need the console's network rather than the PC's. Lines (# comments):
 *   connected 1         (0: no network)
 *   wired 0             (1: eth0, the dock's LAN, instead of wlan0)
 *   addr 10.0.0.191/24
 *   gw 10.0.0.1
 *   mtu 1400
 *   signal 3            (Wi-Fi bars, 0..3)
 *   dns 207.246.121.77  (up to three)
 * Otherwise the PC's own network, shown as wlan0: the interface of its
 * default route, that interface's address, netmask and MTU, and the name
 * servers of its /etc/resolv.conf. */
static int read_fixture(const char *path, kplat_netinfo *out)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256];
    out->connected = 1;
    out->signal = 3;
    while (fgets(line, sizeof(line), f)) {
        char key[32], val[200];
        if (line[0] == '#' || sscanf(line, " %31s %199s", key, val) != 2)
            continue;
        unsigned a, b, c, d, p = 32;
        if (!strcmp(key, "connected")) {
            out->connected = atoi(val);
        } else if (!strcmp(key, "wired")) {
            out->wired = atoi(val);
        } else if (!strcmp(key, "addr") && sscanf(val, "%u.%u.%u.%u/%u", &a, &b, &c, &d, &p) >= 4 && p <= 32) {
            out->addr = htonl(a << 24 | b << 16 | c << 8 | d);
            out->mask = htonl(p ? 0xffffffffu << (32 - p) : 0);
        } else if (!strcmp(key, "gw") && sscanf(val, "%u.%u.%u.%u", &a, &b, &c, &d) == 4) {
            out->gw = htonl(a << 24 | b << 16 | c << 8 | d);
        } else if (!strcmp(key, "mtu")) {
            out->mtu = atoi(val);
        } else if (!strcmp(key, "signal")) {
            out->signal = atoi(val);
        } else if (!strcmp(key, "dns") && out->ndns < 3) {
            snprintf(out->dns[out->ndns++], sizeof(out->dns[0]), "%s", val);
        }
    }
    fclose(f);
    if (!out->addr)
        out->connected = 0;
    return 0;
}

static void read_resolv(kplat_netinfo *out)
{
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f)
        return;
    char line[256];
    while (out->ndns < 3 && fgets(line, sizeof(line), f)) {
        char addr[128];
        if (sscanf(line, " nameserver %127s", addr) == 1)
            snprintf(out->dns[out->ndns++], sizeof(out->dns[0]), "%s", addr);
    }
    fclose(f);
}

int kplat_net_read(kplat_netinfo *out)
{
    const char *fix = getenv("AO_NETFIX");
    if (fix && *fix)
        return read_fixture(fix, out);
    read_resolv(out);
    FILE *f = fopen("/proc/net/route", "r");
    if (!f)
        return 0;
    char line[256], dev[IFNAMSIZ] = "";
    unsigned dst, gw, flags;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "%15s %x %x %x", dev, &dst, &gw, &flags) == 4 && dst == 0 && (flags & 1)) {
            out->gw = gw;   /* (the file's hex is the address as it lies in memory) */
            break;
        } else {
            dev[0] = 0;
        }
    fclose(f);
    if (!dev[0])
        return 0;   /* no default route: no network */
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0)
        return 0;
    struct ifreq r;
    memset(&r, 0, sizeof(r));
    snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", dev);
    if (!ioctl(s, SIOCGIFADDR, &r)) {
        out->addr = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr;
        if (!ioctl(s, SIOCGIFNETMASK, &r))
            out->mask = ((struct sockaddr_in *)&r.ifr_netmask)->sin_addr.s_addr;
        if (!ioctl(s, SIOCGIFMTU, &r))
            out->mtu = r.ifr_mtu;
        out->connected = out->addr != 0;
        out->signal = 3;
    }
    close(s);
    return 0;
}
