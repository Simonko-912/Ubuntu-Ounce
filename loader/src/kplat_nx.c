/* SPDX-License-Identifier: MIT
 *
 * The kernel's platform services on the console: Horizon threads (each
 * guest thread is one, its libounce Thread inside its context, which is
 * how entry.S finds the context), waiting on libounce's condition
 * variables, futexes on the kernel's address arbiter, and the log.
 */
#include "kernel.h"
#include "backend.h"
#include "hooks.h"
#include "netif.h"

#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <unistd.h>

#define CTX_MAGIC 0x4452485432584e21ULL   /* "!NX2THRD" */

static Mutex g_log_lock;
static FILE *g_log;
static int g_screen = 1;
static u64 g_core_mask = 1;
static int g_next_core;

void kplat_set_log(FILE *f, int screen)
{
    g_log = f;
    g_screen = screen;
}

void kplat_init(void)
{
    mutexInit(&g_log_lock);
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && mask)
        g_core_mask = mask;
}

/* The screen's copy of a log line: the on-screen terminal (localterm_nx.c)
 * shows it, outside the shell's escape sequences. */
__attribute__((weak)) void localterm_log(const char *line) { (void)line; }

void klog(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    mutexLock(&g_log_lock);
    /* The file first: if drawing it is what goes wrong, the line is saved. */
    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
        fsync(fileno(g_log));
    }
    if (g_screen)
        localterm_log(line);
    mutexUnlock(&g_log_lock);
}

/* Text for the screen from the terminal (tty_tcp.c). */
void kplat_screen(const char *buf, size_t len)
{
    mutexLock(&g_log_lock);
    fwrite(buf, 1, len, stdout);
    mutexUnlock(&g_log_lock);
}

void kcond_init(kcond_t *c) { condvarInit(c); }

/* A guest thread notes what it waits on: the quit wakes it there, and once
 * the programs are given up on (k_frozen) it ends instead of going on. A
 * fork's hold (proc.c) parks it before its call goes on. */
int kcond_wait(kcond_t *c, int64_t timeout_ns)
{
    ao_thread *self = k_current();
    if (self)
        self->waiting_on = c;
    Result rc = condvarWaitTimeout(c, &k_lock, timeout_ns < 0 ? UINT64_MAX : (u64)timeout_ns);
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
    return R_VALUE(rc) == KERNELRESULT(TimedOut) ? -1 : 0;
}

void kcond_broadcast(kcond_t *c) { condvarWakeAll(c); }

uint64_t k_now_ns(void) { return be_monotonic_ns(); }
uint64_t k_realtime_ns(void) { return be_realtime_ns(); }

/* A guest thread's CPU time (ksignal.c): the ticks Horizon counted for its
 * thread on every core (svcGetInfo's ThreadTickCount, firmware 13.0.0 and
 * later). An error (design:signals lists it for the console probe) says
 * the platform cannot tell, and the CPU clocks fall back to what they did
 * before. */
uint64_t kplat_thread_cpu_ns(ao_thread *t)
{
    Thread *h = (Thread *)t->hthread;
    if (!h->handle)
        return 0;   /* (not started yet) */
    u64 ticks = 0;
    if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h->handle, TickCountInfo_Total)))
        return UINT64_MAX;
    return armTicksToNs(ticks);
}

int k_futex_wait(uint32_t *addr, uint32_t val, int64_t timeout_ns)
{
    Result rc = svcWaitForAddress(addr, ArbitrationType_WaitIfEqual, (s64)(s32)val, timeout_ns < 0 ? -1 : timeout_ns);
    if (R_SUCCEEDED(rc))
        return 0;
    if (R_VALUE(rc) == KERNELRESULT(TimedOut))
        return -LX_ETIMEDOUT;
    if (R_VALUE(rc) == KERNELRESULT(InvalidState))
        return -LX_EAGAIN;   /* the value had changed */
    return 0;
}

int k_futex_wake(uint32_t *addr, int n)
{
    svcSignalToAddress(addr, SignalType_Signal, 0, n >= 0x7fffffff ? -1 : n);
    return n > 0 ? 1 : 0;   /* the arbiter does not say how many woke */
}

void k_yield(void) { svcSleepThread(0); }

/* ---- threads -------------------------------------------------------------- */

static ao_thread *g_dead;

ao_thread *k_current(void)
{
    Thread *self = threadGetSelf();
    if (!self)
        return NULL;
    ao_thread *t = (ao_thread *)((uint8_t *)self - T_HTHREAD);
    return t->pad == CTX_MAGIC ? t : NULL;
}

task *k_task(void)
{
    ao_thread *t = k_current();
    return t ? t->task : NULL;
}

static void reap(void)
{
    while (g_dead) {
        ao_thread *t = g_dead;
        g_dead = t->next_dead;
        threadWaitForExit((Thread *)t->hthread);
        threadClose((Thread *)t->hthread);
        free(t->host_stack);
        free(t);
    }
}

ao_thread *k_thread_alloc(void)
{
    reap();
    ao_thread *t = memalign(16, sizeof(*t));
    if (!t)
        return NULL;
    memset(t, 0, sizeof(*t));
    size_t hs = K_GUARD + K_HOST_STACK;
    t->host_stack = memalign(16, hs);
    if (!t->host_stack) {
        free(t);
        return NULL;
    }
    t->host_stack_size = hs;
    t->host_sp = ((uint64_t)(uintptr_t)t->host_stack + hs) & ~15ULL;
    k_host_stack_init(t);
    t->pad = CTX_MAGIC;
    return t;
}

void k_thread_free(ao_thread *t)
{
    if (!t)
        return;
    free(t->host_stack);
    free(t);
}

static void thread_entry(void *arg)
{
    ao_thread *t = arg;
    /* Out of libounce's _EntryWrap (see k_thread_start): guest code next. */
    __atomic_store_n(&t->in_kernel, 0, __ATOMIC_SEQ_CST);
    ao_resume(t);
}

static int pick_core(void)
{
    for (int i = 0; i < 64; i++) {
        int c = (g_next_core + i) % 64;
        if (g_core_mask & (1ULL << c)) {
            g_next_core = c + 1;
            return c;
        }
    }
    return -2;
}

int k_thread_start(ao_thread *t, task *owner)
{
    t->task = owner;
    Thread *th = (Thread *)t->hthread;
    /* In the loader until thread_entry: libounce's _EntryWrap takes its
     * thread list's mutex first, and a thread paused there (a fork's hold,
     * the quit) would keep it, or be handed it, for good. */
    __atomic_store_n(&t->in_kernel, 1, __ATOMIC_SEQ_CST);
    /* The thread's own stack only runs thread_entry: guest code has its
     * stack, and system calls run on host_stack. */
    Result rc = threadCreate(th, thread_entry, t, NULL, 64 << 10, 0x2c, pick_core());
    if (R_FAILED(rc)) {
        klog("threadCreate failed: %#x", rc);
        return -1;
    }
    rc = threadStart(th);
    if (R_FAILED(rc)) {
        threadClose(th);
        klog("threadStart failed: %#x", rc);
        return -1;
    }
    k_live_add(t);
    return 0;
}

void k_thread_exit(ao_thread *t)
{
    k_live_del(t);
    t->exiting = 1;
    t->next_dead = g_dead;
    g_dead = t;
    ao_unlock(&k_lock);
    threadExit();
}

/* Host threads for the loader's own services (the terminal, the network
 * watcher). They watch k_stopping and end their loops at shutdown;
 * kplat_join_services waits for them, so that none is still running when
 * the NRO returns to hbloader (its code would be gone). */
#define MAX_SERVICES 16
static Thread *g_services[MAX_SERVICES];
static int g_nservices;

void kplat_service_thread(void (*fn)(void *), void *arg)
{
    Thread *th = calloc(1, sizeof(Thread));
    if (!th || g_nservices == MAX_SERVICES)
        return;
    if (R_SUCCEEDED(threadCreate(th, fn, arg, NULL, 128 << 10, 0x2c, -2)) && R_SUCCEEDED(threadStart(th)))
        g_services[g_nservices++] = th;
    else
        free(th);
}

void kplat_spawn(void (*fn)(void *), void *arg) { kplat_service_thread(fn, arg); }

/* 0 when every service thread ended within timeout_ns. The ones that did
 * not stay listed, for kplat_abandon_services. */
int kplat_join_services(int64_t timeout_ns)
{
    int stuck = 0;
    for (int i = 0; i < g_nservices; i++) {
        Thread *th = g_services[i];
        if (!th)
            continue;
        if (R_FAILED(svcWaitSynchronizationSingle(th->handle, timeout_ns))) {
            stuck++;
            continue;
        }
        threadClose(th);
        free(th);
        g_services[i] = NULL;
    }
    if (!stuck)
        g_nservices = 0;
    return stuck;
}

/* ---- threads that will not end -----------------------------------------------
 * Ending the game process (svcExitProcess) shows the console's error screen,
 * and a thread left running would run this NRO's code after hbloader has
 * unloaded it. What is left: pause such a thread for good
 * (svcSetThreadActivity) and close its host thread, so that its stack
 * mapping goes (the heap pages under it are the next program's); the
 * kernel keeps the paused thread until the game ends. */

Handle kplat_klock_owner(void)
{
    return (Handle)(__atomic_load_n((volatile u32 *)&k_lock, __ATOMIC_SEQ_CST) & ~0x40000000u);
}

/* Guest threads a fork's hold paused (kplat_hold), by their Thread: the
 * quit may come while they are paused (written with k_lock held, and only
 * read without it once k_frozen is set, when nothing changes it). */
#define MAX_HELD 256
static ao_thread *g_held[MAX_HELD];

/* th's slot, or with th NULL a free one; -1 if none. */
static int held_slot(Thread *th)
{
    for (int i = 0; i < MAX_HELD; i++)
        if (th ? g_held[i] && (Thread *)g_held[i]->hthread == th : !g_held[i])
            return i;
    return -1;
}

/* 1: th is paused. Not when it holds k_lock (it would hold it forever). A
 * guest thread a fork's hold paused is paused already: the quit keeps it
 * so (the hold does not let it go once k_frozen is set). */
int kplat_pause(Thread *th)
{
    if (R_FAILED(svcSetThreadActivity(th->handle, ThreadActivity_Paused))) {
        int i = held_slot(th);
        if (i < 0)
            return 0;   /* it has ended */
        g_held[i] = NULL;
        return 1;
    }
    if (kplat_klock_owner() == th->handle) {
        svcSetThreadActivity(th->handle, ThreadActivity_Runnable);
        return 0;
    }
    return 1;
}

void kplat_unpause(Thread *th) { svcSetThreadActivity(th->handle, ThreadActivity_Runnable); }

void kplat_where(Thread *th, uint64_t *pc, uint64_t *lr, uint64_t *sp);

/* switch.ld's bounds of the NRO's code. */
extern char __code_start[] __attribute__((visibility("hidden")));
extern char __rodata_start[] __attribute__((visibility("hidden")));

/* Is a paused guest thread running the NRO's own code? Once the GPU is
 * open, guest code calls OunceVK directly (gpu_nx.c): a thread stopped
 * there may hold the driver's locks, and is not to be paused (but by the
 * quit, at its deadline). It comes out soon: the waits that have no end of
 * their own go through the loader's thunks, which mark the thread
 * (in_driver) and look up every 50 ms. Before the GPU opens, no guest
 * thread runs loader code but on its way in and out of a system call. */
int kplat_in_loader_code(Thread *th)
{
    if (!gpu_is_open())
        return 0;
    uint64_t pc, lr, sp;
    kplat_where(th, &pc, &lr, &sp);
    return pc >= (uintptr_t)__code_start && pc < (uintptr_t)__rodata_start;
}

/* A fork's hold (proc.c) on a guest thread running its own code: paused
 * under the quit's rules (nx/main.c's pause_guest), since a paused thread
 * that holds k_lock, or waits for it, would be handed it and keep it: only
 * with in_kernel and waiting_on clear, looked at again once it is paused.
 * k_lock is held here, so it cannot be handed to the thread meanwhile. A
 * thread inside the GPU driver is not still yet either (in_driver, or its
 * pc in the NRO's code): the fork waits for it to come out. */
int kplat_hold(ao_thread *t)
{
    if (t->fork_paused)
        return 1;
    if (k_frozen || __atomic_load_n(&t->in_kernel, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&t->in_driver, __ATOMIC_SEQ_CST) || t->waiting_on)
        return 0;   /* on its way in or out of the loader: it parks in ao_dispatch */
    int slot = held_slot(NULL);
    if (slot < 0)
        return -1;   /* MAX_HELD paused at once: the fork fails (proc.c) */
    Thread *h = (Thread *)t->hthread;
    if (!kplat_pause(h))
        return 0;
    if (__atomic_load_n(&t->in_kernel, __ATOMIC_SEQ_CST) || __atomic_load_n(&t->in_driver, __ATOMIC_SEQ_CST) ||
        t->waiting_on || kplat_in_loader_code(h)) {
        kplat_unpause(h);   /* it entered the loader meanwhile, and may wait for k_lock */
        return 0;
    }
    /* Where its code stopped: the instruction asynchronous signal delivery
     * patches (ksignal.c). */
    ThreadContext ctx;
    t->paused_pc = R_SUCCEEDED(svcGetThreadContext3(&ctx, h->handle)) ? ctx.pc.x : 0;
    t->fork_paused = 1;
    g_held[slot] = t;
    return 1;
}

void kplat_unhold(ao_thread *t)
{
    if (!t->fork_paused)
        return;
    int i = held_slot((Thread *)t->hthread);
    if (i >= 0)
        g_held[i] = NULL;
    t->fork_paused = 0;
    kplat_unpause((Thread *)t->hthread);
}

/* Where a paused thread stopped, for the log. */
void kplat_where(Thread *th, uint64_t *pc, uint64_t *lr, uint64_t *sp)
{
    ThreadContext ctx;
    if (R_FAILED(svcGetThreadContext3(&ctx, th->handle))) {
        *pc = *lr = *sp = 0;
        return;
    }
    *pc = ctx.pc.x;
    *lr = ctx.lr;
    *sp = ctx.sp;
}

/* threadClose refuses a thread that has not ended (its TLS array is still
 * set): this one never will, so its stack mapping and its handle go anyway.
 * The Thread itself must stay allocated: libounce's thread list links it. */
void kplat_close_paused(Thread *th)
{
    th->tls_array = NULL;
    Result rc = threadClose(th);
    if (R_FAILED(rc))
        klog("closing a paused thread: %#x", rc);
}

/* A thread a fork's hold paused in its own code (kplat_hold) whose process
 * left that memory meanwhile: a fork child that ended or ran execve while
 * one of its own threads computed (proc.c's fork_child_let_go). Its code
 * and stack are gone or its parent's again, and nothing can move a paused
 * thread elsewhere: it stays paused for good, as the quit leaves a thread
 * that will not end. Off k_live and the held list, its host thread closed;
 * its context stays allocated (its TLS points into it), and so does the
 * kernel's thread until the game ends. k_lock held. */
void kplat_abandon(ao_thread *t)
{
    Thread *h = (Thread *)t->hthread;
    int i = held_slot(h);
    if (i >= 0)
        g_held[i] = NULL;
    uint64_t pc, lr, sp;
    kplat_where(h, &pc, &lr, &sp);
    klog("thread %d: its process left the memory it ran in; it stays paused at pc %#llx", t->tid,
         (unsigned long long)pc);
    k_live_del(t);
    kplat_close_paused(h);
}

/* The service threads kplat_join_services left: paused and closed. Their
 * Thread stays allocated (see kplat_close_paused). Returns how many. */
int kplat_abandon_services(void)
{
    int n = 0;
    for (int i = 0; i < g_nservices; i++) {
        Thread *th = g_services[i];
        if (!th)
            continue;
        int paused = 0, ended = 0;
        for (int tries = 0; tries < 200 && !paused && !ended; tries++) {
            ended = R_SUCCEEDED(svcWaitSynchronizationSingle(th->handle, 0));
            if (!ended && !(paused = kplat_pause(th)))
                svcSleepThread(5000000);   /* it holds k_lock: a moment */
        }
        if (ended) {
            threadClose(th);
            free(th);
        } else if (paused) {
            uint64_t pc, lr, sp;
            kplat_where(th, &pc, &lr, &sp);
            klog("a service thread would not end: paused at pc %#llx (lr %#llx)", (unsigned long long)pc,
                 (unsigned long long)lr);
            kplat_close_paused(th);
            n++;
        } else {
            klog("a service thread would not end and holds the kernel lock; it is left running");
        }
        g_services[i] = NULL;
    }
    g_nservices = 0;
    return n;
}

void k_reap_threads(void)
{
    reap();
}

/* ---- the console terminal ------------------------------------------------- */

kfile *tty_tcp_file(int flags);

kfile *tty_open_console(void) { return tty_tcp_file(LX_O_RDWR); }

long tty_console_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    (void)f;
    (void)req;
    (void)arg;
    return -LX_ENOTTY;
}

fdtable *kplat_console_fds(void)
{
    fdtable *f = fdt_new();
    f->fd[0] = tty_tcp_file(LX_O_RDONLY);
    f->fd[1] = tty_tcp_file(LX_O_WRONLY);
    f->fd[2] = tty_tcp_file(LX_O_WRONLY);
    return f;
}

/* ---- host sockets (hsock_*, kernel.h): bsd:u ---------------------------------
 * libounce's bsd* calls straight, not its newlib descriptors (the terminal
 * in tty_tcp.c keeps those). Families, levels, option names and flags are
 * FreeBSD's here (libounce's headers, through hsock_map.h); errno is
 * Linux's, and so is the O_NONBLOCK bit bsd's fcntl takes, 0x800
 * (cordial-switch2 measured both on the console). bsd:u has no IPv6:
 * AF_INET6 sockets fail with EAFNOSUPPORT (measured with the console's IPv6
 * setting off), and sock.c then gives Linux programs IPv6 sockets that
 * behave as Linux's with no IPv6 route.
 *
 * Data goes through a buffer of the loader's own: a guest's buffer may be
 * code-mapped memory (RO), which IPC need not accept. hsock_* other than
 * hsock_wait and hsock_kick run with k_lock held, so one buffer does.
 *
 * FreeBSD's ways that stay: a refused non-blocking connect polls as POLLOUT
 * and POLLHUP without POLLERR (callers read SO_ERROR anyway). */
#define HS_SIN_LEN 1
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <switch/services/bsd.h>
#include <switch/services/nifm.h>
#include <sys/filio.h>
#include <sys/socket.h>

#include "hsock_map.h"

#define BSD_O_NONBLOCK 0x800
#define BOUNCE (64u << 10)

static uint8_t g_bounce[BOUNCE] __attribute__((aligned(0x1000)));
static int g_kick_rx = -1, g_kick_tx = -1;
static Mutex g_kick_lock;
static int g_kick_state;   /* 0: not tried, 1: ready, 2: failed */

static int bsd_err(void)
{
    int e = g_bsdErrno;
    return e > 0 && e < 512 ? -e : -LX_EIO;
}

static void nonblock(int h) { bsdFcntl(h, F_SETFL, BSD_O_NONBLOCK); }

int hsock_socket(int family, int type, int proto)
{
    /* Never bsd's own AF_INET6, even if the console's IPv6 setting lets bsd
     * make one: hs_addr_in lays IPv6 addresses out in libounce's struct,
     * which bsd (FreeBSD) would read wrongly, and nothing of native IPv6
     * has been tried on the console. sock.c's tier 1 serves IPv6 sockets
     * over IPv4 instead. */
    if (family == LX_AF_INET6)
        return -LX_EAFNOSUPPORT;
    int f = hs_family(family), t = hs_type(type), p = hs_proto(proto);
    if (f < 0 || f == AF_UNSPEC)
        return -LX_EAFNOSUPPORT;
    if (t < 0)
        return -LX_ESOCKTNOSUPPORT;
    if (p < 0)
        return -LX_EPROTONOSUPPORT;
    int h = bsdSocket(f, t | SOCK_NONBLOCK, p);
    if (h < 0 && g_bsdErrno == LX_EINVAL) {
        /* a bsd that takes no flags in the type */
        h = bsdSocket(f, t, p);
        if (h >= 0)
            nonblock(h);
    }
    return h < 0 ? bsd_err() : h;
}

void hsock_close(int h) { bsdClose(h); }

int hsock_bind(int h, const void *addr, uint32_t len)
{
    struct sockaddr_storage a;
    socklen_t al;
    int rc = hs_addr_in(addr, len, &a, &al);
    if (rc)
        return rc;
    return bsdBind(h, (struct sockaddr *)&a, al) < 0 ? bsd_err() : 0;
}

int hsock_connect(int h, const void *addr, uint32_t len)
{
    struct sockaddr_storage a;
    socklen_t al;
    int rc = hs_addr_in(addr, len, &a, &al);
    if (rc)
        return rc;
    return bsdConnect(h, (struct sockaddr *)&a, al) < 0 ? bsd_err() : 0;
}

int hsock_listen(int h, int backlog) { return bsdListen(h, backlog) < 0 ? bsd_err() : 0; }

int hsock_accept(int h, void *addr, uint32_t *len)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    int n = bsdAccept(h, (struct sockaddr *)&a, &al);
    if (n < 0)
        return bsd_err();
    nonblock(n);   /* FreeBSD's accept inherits it already; this is for certain */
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
    if (len > BOUNCE)
        len = BOUNCE;   /* streams send the rest in the next call; a datagram cannot be this big */
    memcpy(g_bounce, buf, len);
    ssize_t r = al ? bsdSendTo(h, g_bounce, len, hs_msgflags(flags), (struct sockaddr *)&a, al)
                   : bsdSend(h, g_bounce, len, hs_msgflags(flags));
    return r < 0 ? bsd_err() : r;
}

long hsock_recvfrom(int h, void *buf, size_t len, int flags, void *addr, uint32_t *alen)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    if (len > BOUNCE)
        len = BOUNCE;
    ssize_t r = bsdRecvFrom(h, g_bounce, len, hs_msgflags(flags), (struct sockaddr *)&a, &al);
    if (r < 0)
        return bsd_err();
    memcpy(buf, g_bounce, (size_t)r < len ? (size_t)r : len);
    if (addr && alen)
        *alen = al && a.ss_family ? hs_addr_out(&a, addr) : 0;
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
    return bsdSetSockOpt(h, hl, hn, v, vl) < 0 ? bsd_err() : 0;
}

int hsock_getsockopt(int h, int level, int name, void *val, uint32_t *len)
{
    int hl, hn;
    int rc = hs_option(level, name, &hl, &hn);
    if (rc)
        return rc;
    uint8_t v[64];
    socklen_t vl = *len > sizeof(v) ? sizeof(v) : *len;
    memset(v, 0, sizeof(v));
    if (bsdGetSockOpt(h, hl, hn, v, &vl) < 0)
        return bsd_err();
    memcpy(val, v, vl);
    *len = vl;
    hs_optval_out(level, name, val, vl);
    return 0;
}

int hsock_name(int h, int peer, void *addr, uint32_t *len)
{
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    int r = peer ? bsdGetPeerName(h, (struct sockaddr *)&a, &al) : bsdGetSockName(h, (struct sockaddr *)&a, &al);
    if (r < 0)
        return bsd_err();
    *len = hs_addr_out(&a, addr);
    return 0;
}

int hsock_shutdown(int h, int how)
{
    int hh = how == LX_SHUT_RD ? SHUT_RD : how == LX_SHUT_WR ? SHUT_WR : SHUT_RDWR;
    return bsdShutdown(h, hh) < 0 ? bsd_err() : 0;
}

int hsock_poll(int h)
{
    struct pollfd p = {h, (short)hs_pollev(LX_POLLIN | LX_POLLOUT | LX_POLLPRI), 0};
    if (bsdPoll(&p, 1, 0) <= 0)
        return 0;
    return lx_pollev(p.revents);
}

int hsock_nread(int h)
{
    int n = 0;
    return bsdIoctl(h, FIONREAD, &n) < 0 ? bsd_err() : n;
}

/* The watcher's kick: a UDP datagram over 127.0.0.1 to a socket the
 * watcher polls (cordial-switch2 measured UDP over 127.0.0.1 working). */
static void kick_init(void)
{
    mutexLock(&g_kick_lock);
    if (g_kick_state) {
        mutexUnlock(&g_kick_lock);
        return;
    }
    g_kick_state = 2;
    int rx = bsdSocket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int tx = bsdSocket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_len = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = __builtin_bswap32(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (rx >= 0 && tx >= 0 && bsdBind(rx, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        bsdGetSockName(rx, (struct sockaddr *)&a, &al) == 0 && bsdConnect(tx, (struct sockaddr *)&a, sizeof(a)) == 0) {
        g_kick_rx = rx;
        g_kick_tx = tx;
        g_kick_state = 1;
    } else {
        klog("net: no wake-up socket over 127.0.0.1 (errno %d): socket waits poll every 20 ms", g_bsdErrno);
        if (rx >= 0)
            bsdClose(rx);
        if (tx >= 0)
            bsdClose(tx);
    }
    mutexUnlock(&g_kick_lock);
}

int hsock_wait(hsock_pollfd *fds, int n, int timeout_ms)
{
    if (!g_kick_state)
        kick_init();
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
    int np = n;
    if (g_kick_rx >= 0) {
        p[np].fd = g_kick_rx;
        p[np].events = POLLIN;
        p[np].revents = 0;
        np++;
    } else if (timeout_ms < 0 || timeout_ms > 20) {
        timeout_ms = 20;
    }
    int ready = 0;
    if (np) {
        int r = bsdPoll(p, (nfds_t)np, timeout_ms);
        if (r > 0) {
            for (int i = 0; i < n; i++) {
                fds[i].revents = lx_pollev(p[i].revents);
                if (fds[i].revents)
                    ready++;
            }
            if (np > n && (p[n].revents & POLLIN)) {
                uint8_t b[16];
                while (bsdRecv(g_kick_rx, b, sizeof(b), 0) > 0)
                    ;
            }
        } else if (r < 0) {
            svcSleepThread(20000000);   /* a socket closed under the poll: the set is rebuilt */
        }
    } else {
        svcSleepThread((s64)timeout_ms * 1000000);
    }
    if (p != stack)
        free(p);
    return ready;
}

void hsock_kick(void)
{
    if (!g_kick_state)
        kick_init();
    if (g_kick_tx >= 0) {
        static const uint8_t k = 1;
        bsdSend(g_kick_tx, &k, 1, 0);
    }
}

/* The network the console is on, from nifm: the connection's kind and
 * signal, and its IPv4 address, netmask, gateway and two DNS servers (nifm
 * knows no IPv6 ones). Read-only calls; the session is closed again, as at
 * start before. No connection (airplane mode, out of range): "not
 * connected". The MTU is Nintendo's default: the profile that holds the
 * real one is not read, its layout on this firmware being unknown. */
int kplat_net_read(kplat_netinfo *out)
{
    if (R_FAILED(nifmInitialize(NifmServiceType_User)))
        return -1;
    NifmInternetConnectionType type = 0;
    u32 bars = 0;
    NifmInternetConnectionStatus status = 0;
    Result rs = nifmGetInternetConnectionStatus(&type, &bars, &status);
    u32 addr = 0, mask = 0, gw = 0, dns[2] = {0, 0};
    Result rc = nifmGetCurrentIpConfigInfo(&addr, &mask, &gw, &dns[0], &dns[1]);
    nifmExit();
    if (R_FAILED(rc) || !addr) {
        out->connected = 0;
        return 0;
    }
    out->connected = 1;
    out->wired = R_SUCCEEDED(rs) && type == NifmInternetConnectionType_Ethernet;
    out->signal = R_SUCCEEDED(rs) && type == NifmInternetConnectionType_WiFi ? (int)(bars > 3 ? 3 : bars) : -1;
    out->addr = addr;   /* network order, as in_addr */
    out->mask = mask;
    out->gw = gw;
    out->mtu = 1400;
    for (int i = 0; i < 2; i++) {
        if (!dns[i])
            continue;
        const uint8_t *b = (const uint8_t *)&dns[i];
        snprintf(out->dns[out->ndns++], sizeof(out->dns[0]), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    }
    return 0;
}
