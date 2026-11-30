/* SPDX-License-Identifier: MIT
 *
 * The k_lock agent (input.h): work that needs k_lock, for the threads that
 * must never wait for it. The display's thread draws the + menu, which has
 * to open, draw and quit while a system call holds k_lock, so it only ever
 * tries k_lock. A try is not enough on the console, though: libounce's
 * mutex hands itself from its holder to the next waiter (mutexUnlock calls
 * svcArbitrateUnlock while anyone waits), so while two threads take turns
 * with it the lock word never comes back to 0, and mutexTryLock, which
 * only takes a free word, fails every time. Guest threads that make system
 * calls back to back (two busy programs, a parallel build) are just that.
 * So what the display's thread cannot do at once goes to the agent, a
 * service thread that waits for k_lock in line with the system calls (a
 * blocking ao_lock, which the kernel serves by priority, then by arrival)
 * and runs it:
 *
 *   kagent_try    k_lock if it is free now: the quick way, no other thread.
 *   kagent_post   a job for the agent: it runs once with k_lock held
 *                 (KJOB_NOLOCK: without it, the job takes it itself), after
 *                 the jobs before it; the poster looks at its state when it
 *                 likes. Posted again while it waits, nothing more happens;
 *                 while it runs, it runs once more afterwards.
 *   kagent_run    a job tried at once (kagent_try), else posted and waited
 *                 for until a deadline, frame(arg) running meanwhile. One
 *                 that has not started by then never does (its poster has
 *                 gone on without it): 0.
 *
 * Jobs are static: the agent may still be waiting for k_lock with one when
 * its poster has given up on it. Their states change under the agent's own
 * lock, which is held only for moments and never while k_lock is waited
 * for; it is taken after k_lock (the agent looks at a job with k_lock
 * held), never before it.
 *
 * The agent starts at boot (kagent_start), from the platform's main before
 * any guest thread runs (kplat_service_thread's list takes no lock), and
 * ends at the shutdown (k_stopping), leaving what is still queued. Before
 * the console's freeze (nx/main.c), kagent_stop: from then on no job
 * starts, for the freeze and the shutdown take k_lock themselves, and go
 * on without it when they cannot have it, which a job must not run into.
 *
 * The PC's glibc mutex lets a try in between two waiters, so the console's
 * case never shows there by itself: AO_KLOCK_TRY=0 makes every kagent_try
 * fail, which is that case, for the tests.
 */
#include "kernel.h"
#include "hooks.h"
#include "gfx.h"
#include "input.h"

#include <stdlib.h>
#include <string.h>

#ifdef AO_HOST
#include <pthread.h>
#include <time.h>
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
#else
#include <switch.h>
static CondVar g_cv;               /* zero: no waiters */
#endif

#define IDLE_WAIT_NS 100000000LL   /* the agent looks at k_stopping this often */

static ao_lock_t g_mu;             /* the queue and the jobs' states; zero: unlocked */
static kjob *g_head, *g_tail;
static int g_started;
static int g_stopped;              /* kagent_stop: no job starts any more */
static int g_try = 1;              /* AO_KLOCK_TRY=0 (the PC's tests): every try fails */

static void cv_wait(int64_t ns)
{
#ifdef AO_HOST
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ns / 1000000000LL);
    ts.tv_nsec += (long)(ns % 1000000000LL);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&g_cv, &g_mu, &ts);
#else
    condvarWaitTimeout(&g_cv, &g_mu, (u64)ns);
#endif
}

static void cv_wake(void)
{
#ifdef AO_HOST
    pthread_cond_signal(&g_cv);
#else
    condvarWakeOne(&g_cv);
#endif
}

int kagent_try(void) { return g_try && ao_trylock(&k_lock); }

/* With g_mu held. */
static void enqueue(kjob *j)
{
    j->state = KJOB_QUEUED;
    if (!j->queued) {
        j->queued = 1;
        j->next = NULL;
        if (g_tail)
            g_tail->next = j;
        else
            g_head = j;
        g_tail = j;
    }
}

void kagent_post(kjob *j)
{
    ao_lock(&g_mu);
    if (j->state == KJOB_RUNNING)
        j->again = 1;
    else if (j->state != KJOB_QUEUED)
        enqueue(j);
    ao_unlock(&g_mu);
    cv_wake();
}

int kagent_state(kjob *j)
{
    ao_lock(&g_mu);
    int s = j->state;
    ao_unlock(&g_mu);
    return s;
}

int kagent_run(kjob *j, uint64_t deadline, void (*frame)(void *), void *arg)
{
    /* At once if k_lock is free, unless the agent has this job already
     * (then it is its run that counts). */
    int s0 = kagent_state(j);
    if (!(j->flags & KJOB_NOLOCK) && s0 != KJOB_QUEUED && s0 != KJOB_RUNNING && kagent_try()) {
        j->fn(j->arg);
        ao_unlock(&k_lock);
        return 1;
    }
    kagent_post(j);
    uint64_t next_frame = 0;
    for (;;) {
        ao_lock(&g_mu);
        int s = j->state;
        if (s == KJOB_QUEUED && k_now_ns() >= deadline) {
            j->state = s = KJOB_EXPIRED;   /* (the agent leaves it when it comes to it) */
            j->again = 0;
        }
        ao_unlock(&g_mu);
        if (s == KJOB_DONE)
            return 1;
        if (s == KJOB_EXPIRED)
            return 0;
        /* Queued (in line for k_lock), or running: it ends soon then. */
        uint64_t now = k_now_ns();
        if (frame && now >= next_frame) {
            frame(arg);
            next_frame = now + 16000000;
        }
        gfx_sleep_ns(2000000);
    }
}

static void agent_main(void *arg)
{
    (void)arg;
    ao_lock(&g_mu);
    while (!k_stopping) {
        kjob *j = g_head;
        if (!j) {
            cv_wait(IDLE_WAIT_NS);
            continue;
        }
        g_head = j->next;
        if (!g_head)
            g_tail = NULL;
        j->queued = 0;
        if (j->state != KJOB_QUEUED)
            continue;   /* given up on, or run already: no k_lock for it */
        ao_unlock(&g_mu);
        int locked = !(j->flags & KJOB_NOLOCK);
        if (locked)
            ao_lock(&k_lock);   /* in line with the system calls */
        /* It runs unless its poster gave up meanwhile (or posted it again:
         * then this is that run, and its entry later finds it done). */
        ao_lock(&g_mu);
        int go = j->state == KJOB_QUEUED && !k_stopping && !g_stopped;
        if (go)
            j->state = KJOB_RUNNING;
        ao_unlock(&g_mu);
        if (go)
            j->fn(j->arg);
        if (locked)
            ao_unlock(&k_lock);
        ao_lock(&g_mu);
        if (go) {
            if (j->again) {
                j->again = 0;
                enqueue(j);
            } else {
                j->state = KJOB_DONE;
            }
        }
    }
    ao_unlock(&g_mu);
}

void kagent_stop(void)
{
    ao_lock(&g_mu);
    g_stopped = 1;
    ao_unlock(&g_mu);
}

void kagent_start(void)
{
    if (g_started)
        return;
    g_started = 1;
#ifdef AO_HOST
    const char *e = getenv("AO_KLOCK_TRY");
    if (e && !strcmp(e, "0")) {
        g_try = 0;
        klog("kagent: AO_KLOCK_TRY=0: the display's tries for k_lock all fail (the console's contended case)");
    }
#else
    condvarInit(&g_cv);
#endif
    kplat_service_thread(agent_main, NULL);
}
