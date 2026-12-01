/* SPDX-License-Identifier: MIT
 *
 * What the loader keeps about its guest threads, for the two moments where
 * it matters: a crash and the quit.
 *
 * The flight recorder: the last KT_N system calls (who, which, the first
 * four arguments, the result or "still in it"), in memory, recorded by
 * ao_dispatch with k_lock held. The console delivers no exception to a
 * homebrew program: a fault anywhere ends the game with nothing but the
 * error screen. So nx/main.c writes kt_text to the SD card whenever there
 * are new calls (at most four times a second), and after a crash the file
 * shows what every thread was doing up to a quarter of a second before.
 * host/main.c prints it when the PC build faults.
 *
 * The live threads (k_live): at the quit, the ones that will not end are
 * logged with what they are in (k_report_stuck), and k_frozen makes any
 * guest thread that comes back to the loader end there (ao_dispatch,
 * kcond_wait), so that their memory can be taken back.
 *
 * Host stacks: a system call runs on the loader's stack for that thread
 * (K_HOST_STACK, from the heap, with no guard page: the console maps none
 * there). K_GUARD bytes below it hold a pattern that ao_dispatch checks
 * after each call; an overflow is logged with the call that did it, where
 * it would otherwise corrupt whatever heap block lay below, and fault far
 * from the cause.
 */
#include "kernel.h"

#include <stdio.h>
#include <string.h>

ao_thread *k_live;
volatile int k_frozen;

/* ---- live threads -------------------------------------------------------- */

void k_live_add(ao_thread *t)
{
    if (t->live)
        return;
    t->live_prev = NULL;
    t->live_next = k_live;
    if (k_live)
        k_live->live_prev = t;
    k_live = t;
    t->live = 1;
}

void k_live_del(ao_thread *t)
{
    k_signal_thread_gone(t);   /* its own pending signals go with it, its CPU time to its process (ksignal.c) */
    if (!t->live)
        return;
    if (t->live_prev)
        t->live_prev->live_next = t->live_next;
    else
        k_live = t->live_next;
    if (t->live_next)
        t->live_next->live_prev = t->live_prev;
    t->live_next = t->live_prev = NULL;
    t->live = 0;
}

/* ---- host stacks ---------------------------------------------------------- */

#define GUARD_WORD 0x4e58324755415244ULL   /* "NX2GUARD" */

void k_host_stack_init(ao_thread *t)
{
    uint64_t *g = (uint64_t *)t->host_stack;
    for (size_t i = 0; i < K_GUARD / 8; i++)
        g[i] = GUARD_WORD;
}

/* The words nearest the stack go first; a sample of the rest catches a big
 * frame that skipped them. */
void k_host_stack_check(ao_thread *t)
{
    const uint64_t *g = (const uint64_t *)t->host_stack;
    size_t n = K_GUARD / 8;
    int bad = 0;
    for (size_t i = n - 16; i < n && !bad; i++)
        bad = g[i] != GUARD_WORD;
    for (size_t i = 0; i < n && !bad; i += 64)
        bad = g[i] != GUARD_WORD;
    if (!bad)
        return;
    static int told;
    if (told++ < 8)
        klog("loader: the host stack of thread %d overflowed in %s (%u); memory below it may be damaged", t->tid,
             k_syscall_name(t->last_nr), t->last_nr);
    k_host_stack_init(t);
}

/* ---- the flight recorder ------------------------------------------------- */

#define KT_N 1024
#define KT_PENDING ((int64_t)0x7eadbeefcafe0000LL)
#define KT_THREADS (16u << 10)

typedef struct {
    uint64_t seq;   /* 0: never used */
    uint64_t ns;
    uint64_t a[4];
    int64_t r;
    int32_t tid, pid;
    uint32_t nr;
    char comm[16];
} kt_ent;

static kt_ent g_ring[KT_N];
static uint64_t g_seq;
static uint64_t g_t0;

/* kt_copy's: the ring as it was, and the threads as text. */
static kt_ent g_cring[KT_N];
static uint64_t g_cseq;
static char g_cthreads[KT_THREADS];

uint64_t kt_enter(ao_thread *t, uint64_t nr, const uint64_t *x)
{
    if (!g_t0)
        g_t0 = k_now_ns();
    uint64_t seq = ++g_seq;
    kt_ent *e = &g_ring[seq % KT_N];
    e->seq = seq;
    e->ns = k_now_ns();
    memcpy(e->a, x, sizeof(e->a));
    e->r = KT_PENDING;
    e->tid = t->tid;
    e->pid = t->task ? t->task->pid : 0;
    e->nr = (uint32_t)nr;
    const char *comm = t->task ? t->task->comm : "?";
    size_t i = 0;
    for (; i < sizeof(e->comm) - 1 && comm[i]; i++)
        e->comm[i] = comm[i];
    e->comm[i] = 0;
    t->kt_seq = seq;
    return seq;
}

void kt_leave(uint64_t seq, long r)
{
    kt_ent *e = &g_ring[seq % KT_N];
    if (e->seq == seq)
        e->r = r;
}

uint64_t kt_count(void) { return g_seq; }

#define ADD(...)                                                                                                     \
    do {                                                                                                             \
        if (len < cap) {                                                                                             \
            int n_ = snprintf(buf + len, cap - len, __VA_ARGS__);                                                    \
            len += n_ > 0 ? (size_t)n_ : 0;                                                                          \
        }                                                                                                            \
    } while (0)

static size_t threads_text(char *buf, size_t cap)
{
    size_t len = 0;
    if (!cap)
        return 0;
    buf[0] = 0;
    uint64_t now = k_now_ns();
    ADD("-- live guest threads at %.6f s:\n", g_t0 ? (double)(now - g_t0) / 1e9 : 0.0);
    for (ao_thread *t = k_live; t; t = t->live_next) {
        task *k = t->task;
        ADD("thread %d, pid %d (%s)%s: %s", t->tid, k ? k->pid : 0, k ? k->comm : "?",
            t->fork_hold ? (t->fork_paused ? ", held for a fork (paused)" : ", held for a fork") : "",
            t->paused      ? "paused; last"
            : t->in_kernel ? (t->waiting_on ? "waiting in" : "in")
            : t->in_driver ? "in the GPU driver; last"
                           : "running its own code; last");
        if (t->last_ns)
            ADD(" %s (%u), %.3f s ago\n", k_syscall_name(t->last_nr), t->last_nr, (double)(now - t->last_ns) / 1e9);
        else
            ADD(" no system call yet\n");
    }
    return len < cap ? len : cap - 1;
}

static size_t ring_text(const kt_ent *ring, uint64_t seq, const char *threads, char *buf, size_t cap)
{
    size_t len = 0;
    if (!cap)
        return 0;
    buf[0] = 0;
    ADD("ubuntu-ounce flight recorder, call %llu: the last %u system calls, oldest first (seconds since the first; "
        "... = still in it), then every live guest thread.\n",
        (unsigned long long)seq, KT_N);
    uint64_t first = seq > KT_N ? seq - KT_N + 1 : 1;
    for (uint64_t s = first; s <= seq; s++) {
        const kt_ent *e = &ring[s % KT_N];
        if (e->seq != s)
            continue;
        ADD("%11.6f %5d %5d %-15.15s %s(%#llx, %#llx, %#llx, %#llx)", (double)(e->ns - g_t0) / 1e9, e->pid, e->tid,
            e->comm, k_syscall_name(e->nr), (unsigned long long)e->a[0], (unsigned long long)e->a[1],
            (unsigned long long)e->a[2], (unsigned long long)e->a[3]);
        if (e->r == KT_PENDING)
            ADD(" ...\n");
        else
            ADD(" = %lld\n", (long long)e->r);
    }
    ADD("%s", threads);
    return len < cap ? len : cap - 1;
}

/* Everything, now: k_lock held, or a crash (where nothing else matters). */
size_t kt_text(char *buf, size_t cap)
{
    threads_text(g_cthreads, sizeof(g_cthreads));
    return ring_text(g_ring, g_seq, g_cthreads, buf, cap);
}

void kt_copy(void)
{
    memcpy(g_cring, g_ring, sizeof(g_ring));
    g_cseq = g_seq;
    threads_text(g_cthreads, sizeof(g_cthreads));
}

size_t kt_copy_text(char *buf, size_t cap) { return ring_text(g_cring, g_cseq, g_cthreads, buf, cap); }

/* ---- the quit --------------------------------------------------------- */

int k_should_die(const task *t)
{
    return t && (t->state != TASK_RUNNING || (t->sigpending & (1ULL << (LX_SIGKILL - 1))));
}

void k_report_stuck(void)
{
    uint64_t now = k_now_ns();
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING)
            continue;
        int threads = 0;
        for (ao_thread *th = k_live; th; th = th->live_next)
            threads += th->task == t;
        klog("  still running: pid %d (%s), parent %d, %d thread(s) counted, %d live%s%s, signals pending %#llx",
             t->pid, t->comm, t->ppid, t->nthreads, threads, t->fork_parent ? ", a fork child on its parent's thread" : "",
             t->vfork ? " (vfork)" : "", (unsigned long long)t->sigpending);
    }
    for (ao_thread *th = k_live; th; th = th->live_next) {
        task *k = th->task;
        klog("  thread %d of pid %d (%s)%s: %s %s (%u) for %.1f s", th->tid, k ? k->pid : 0, k ? k->comm : "?",
             th->fork_hold ? (th->fork_paused ? ", held for a fork (paused)" : ", held for a fork") : "",
             th->in_kernel   ? (th->waiting_on ? "waiting in" : "in")
             : th->in_driver ? "in the GPU driver after"
                             : "running its own code after",
             k_syscall_name(th->last_nr), th->last_nr, th->last_ns ? (double)(now - th->last_ns) / 1e9 : 0.0);
    }
}
