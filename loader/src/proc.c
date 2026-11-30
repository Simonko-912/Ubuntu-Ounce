/* SPDX-License-Identifier: MIT
 *
 * Processes and threads.
 *
 * Every Linux thread is a host thread. All Linux processes share one
 * Horizon process, so fork cannot copy an address space: the child runs on
 * its parent's host thread, in its parent's memory, until it calls execve
 * or exits (as with vfork). The parent's writable memory is copied when it
 * forks and copied back then, so whatever the child changed before execve
 * is undone. The child's new program gets a host thread of its own, and
 * the parent continues from fork with the child's pid. A child that waits
 * for its parent before execve would wait for ever; shells do not (pipe.c
 * lets the two handshakes that do, bash's and Qt's, go on). The parent's
 * other threads are held meanwhile (see "holding" below): the same goes for
 * a child that waits for one of them. A child that never calls execve (a
 * daemon) may start threads of its own: they end with it, before the
 * parent's memory is copied back (fork_child_stop_others).
 */
#include "kernel.h"
#include "syscalls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

task *k_tasks;
static int g_next_pid = 1;
int k_init_exit;
int k_init_done;
kcond_t k_init_cv;
task *k_init_task;   /* pid 1: the shell the loader started (it may be started again) */

task *task_by_pid(int pid)
{
    for (task *t = k_tasks; t; t = t->next)
        if (t->pid == pid && t->state != TASK_DEAD)
            return t;
    return NULL;
}

/* The first process's resource limits (getrlimit's answers before they were
 * kept): 8 MiB of stack, K_MAX_FDS descriptors, 4096 processes, the rest
 * unlimited. Every other process gets its parent's (fork), and keeps them
 * across execve (sys.c's prlimit). */
static void default_limits(task *t)
{
    for (int i = 0; i < K_NRLIMITS; i++)
        t->rlim[i] = (lx_rlimit){~0ULL, ~0ULL};
    t->rlim[3].rlim_cur = 8 << 20;                      /* RLIMIT_STACK */
    t->rlim[6] = (lx_rlimit){4096, 4096};               /* RLIMIT_NPROC */
    t->rlim[7] = (lx_rlimit){K_MAX_FDS, K_MAX_FDS};     /* RLIMIT_NOFILE */
}

/* NULL when memory is short; then nothing is made (no process without a
 * thread is left for the quit to wait for). */
task *task_new(task *parent)
{
    task *t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    if (parent && parent->cmdline) {
        t->cmdline = malloc(parent->cmdline_len + 1);
        if (!t->cmdline) {
            free(t);
            return NULL;
        }
        memcpy(t->cmdline, parent->cmdline, parent->cmdline_len);
        t->cmdline_len = parent->cmdline_len;
    }
    t->pid = g_next_pid++;
    t->state = TASK_RUNNING;
    t->umask = 022;
    kcond_init(&t->wait_cv);
    if (parent) {
        t->ppid = parent->pid;
        t->pgid = parent->pgid;
        t->sid = parent->sid;
        t->parent = parent;
        t->cred = parent->cred;
        t->umask = parent->umask;
        memcpy(t->sigact, parent->sigact, sizeof(t->sigact));
        memcpy(t->rlim, parent->rlim, sizeof(t->rlim));
        t->no_ctty = parent->no_ctty;
        t->cwd = vn_get(parent->cwd);
        snprintf(t->comm, sizeof(t->comm), "%s", parent->comm);
        snprintf(t->exe, sizeof(t->exe), "%s", parent->exe);
    } else {
        t->pgid = t->sid = t->pid;
        t->cwd = vn_get(vfs_root());
        default_limits(t);
    }
    t->next = k_tasks;
    k_tasks = t;
    return t;
}

int k_new_tid(void) { return g_next_pid++; }

/* ---- thread names ---------------------------------------------------------
 * Linux names threads, not processes: PR_SET_NAME renames the calling
 * thread, and a process's name (ps, pkill, /proc/PID/comm) is its main
 * thread's. Qt and GLib name every worker ("QXcbEventQueue", "Thread
 * (pooled)", "pool-0"): with one name per process, ps showed those
 * instead of konsole or polkitd. The main thread (tid == pid) keeps its
 * name in the task, the others in their context; a new thread starts with
 * its creator's, as on Linux, and a fork child with the forking thread's. */
const char *k_thread_name(const ao_thread *th)
{
    if (!th->task || th->tid == th->task->pid || !th->comm[0])
        return th->task ? th->task->comm : "?";
    return th->comm;
}

void k_set_thread_name(ao_thread *th, const char *name, size_t len)
{
    char *dst = th->task && th->tid == th->task->pid ? th->task->comm : th->comm;
    if (len > 15)
        len = 15;
    memcpy(dst, name, len);
    dst[len] = 0;
}

/* ---- exit -------------------------------------------------------------- */

static void notify_parent(task *t)
{
    task *p = t->parent;
    if (!p || p->state != TASK_RUNNING) {
        t->state = TASK_DEAD;
        return;
    }
    /* Linux's do_notify_parent: SIGCHLD ignored or SA_NOCLDWAIT: reaped at
     * once (SA_NOCLDWAIT still sends SIGCHLD). The signal is clone's exit
     * signal (fork's: SIGCHLD), with the child's state in its siginfo. */
    lx_sigaction *sa = &p->sigact[LX_SIGCHLD];
    int sig = t->exit_signal;
    if (sig == LX_SIGCHLD && (sa->handler == LX_SIG_IGN || (sa->flags & LX_SA_NOCLDWAIT))) {
        t->state = TASK_DEAD;   /* reaped at once */
        if (sa->handler == LX_SIG_IGN)
            sig = 0;
    }
    if (sig > 0 && sig <= LX_NSIG) {
        int st = t->exit_status;
        lx_siginfo si;
        memset(&si, 0, sizeof(si));
        si.si_code = (st & 0x7f) ? ((st & 0x80) ? LX_CLD_DUMPED : LX_CLD_KILLED) : LX_CLD_EXITED;
        si.u.chld.pid = t->pid;
        si.u.chld.uid = t->cred.uid;
        si.u.chld.status = (st & 0x7f) ? (st & 0x7f) : ((st >> 8) & 0xff);
        uint64_t ut, cut;
        k_task_times(t, &ut, &cut);
        si.u.chld.utime = (int64_t)ut;   /* (all of its time is user time here) */
        k_send_signal(NULL, p, NULL, sig, &si);
    }
    kcond_broadcast(&p->wait_cv);
}

/* ---- memory a process gave up while other threads of it lived ----------
 * A worker parked in futex (xz's are) would otherwise come back from its
 * call into code that is no longer mapped, and a running one would fault on
 * its next instruction: on the console either ends the game. */
#define MAX_RETIRED 64
static mm *g_retired[MAX_RETIRED];

/* What a fork child's own threads are left with as their old_mm when the
 * child exits or calls execve: the memory they ran in is the parent's, so
 * they end as above, but nothing is freed when the last of them goes (see
 * fork_child_stop_others). */
static mm g_parents_memory;

void k_retire_mm(mm *m, task *t, ao_thread *self)
{
    if (!m)
        return;
    int others = 0;
    for (ao_thread *th = k_live; th; th = th->live_next)
        if (th->task == t && th != self && !th->old_mm) {
            th->old_mm = m;
            others++;
        }
    if (!others) {
        mm_destroy(m);
        return;
    }
    for (int i = 0; i < MAX_RETIRED; i++)
        if (!g_retired[i]) {
            g_retired[i] = m;
            return;
        }
    klog("pid %d: %d thread(s) still run memory it gave up; the quit cannot free it", t->pid, others);
}

static void fork_release(uint32_t id);

void k_thread_leave(ao_thread *th)
{
    /* It was forking, and waited for the threads it holds (a wait may end
     * a thread whose process ran execve): they go on. */
    if (th->fork_holding) {
        fork_release(th->fork_holding);
        th->fork_holding = 0;
    }
    mm *m = th->old_mm;
    th->old_mm = NULL;
    if (m == &g_parents_memory)
        m = NULL;   /* a fork child's thread: the memory is its parent's */
    int others = 0;
    for (ao_thread *o = k_live; o && m; o = o->live_next)
        others += o != th && o->old_mm == m;
    if (m && !others) {
        for (int i = 0; i < MAX_RETIRED; i++)
            if (g_retired[i] == m)
                g_retired[i] = NULL;
        mm_destroy(m);
    }
    k_thread_exit(th);
}

void k_retired_free_all(void)
{
    for (int i = 0; i < MAX_RETIRED; i++)
        if (g_retired[i]) {
            mm_destroy(g_retired[i]);
            g_retired[i] = NULL;
        }
    for (ao_thread *th = k_live; th; th = th->live_next)
        th->old_mm = NULL;
}

/* ---- holding the other threads while a fork child runs ----------------------
 * A fork child runs on the forking thread in its parent's memory, which is
 * copied at fork and copied back when the child calls execve or exits
 * (mm.c). Another thread running in that memory meanwhile would have its
 * writes undone and the mappings it made freed under it, and would see the
 * child's changes. So every other thread in that memory is held for the
 * child's life, from before the copy is taken:
 *   - one in a system call parks (k_fork_park) before its code runs again
 *     and before the call touches guest memory again: at ao_dispatch's end,
 *     after a kcond_wait, after the waits without k_lock that mark
 *     themselves unlocked_safe. Any other stretch without k_lock (a hostfs
 *     read straight into guest memory) is waited for;
 *   - one coming to the loader parks at ao_dispatch's start;
 *   - one running its own code is stopped by the platform (kplat_hold): the
 *     console pauses it, the PC's signal parks it in its handler.
 * Only then is the copy taken. A second fork in that memory waits for the
 * first child: its thread is held too. A fork child's own fork holds only
 * what is not held already. back_to_parent ends the hold. */
static kcond_t g_park_cv;   /* a held thread parked, or a hold ended */
static int g_park_cv_ready;
static uint32_t g_hold_seq;

static kcond_t *park_cv(void)
{
    if (!g_park_cv_ready) {
        kcond_init(&g_park_cv);
        g_park_cv_ready = 1;
    }
    return &g_park_cv;
}

/* The memory o's code runs in: its process's, or what it was left running
 * when its process called execve (k_retire_mm). */
static mm *runs_in(const ao_thread *o)
{
    return o->old_mm ? (mm *)o->old_mm : o->task ? o->task->mm : NULL;
}

/* Marks with id every thread running in m that no hold has, but except:
 * how many. Called again on each round of a hold's wait, so that a thread
 * started meanwhile (a clone made while k_lock was let go) is held too. */
static int hold_mark(mm *m, ao_thread *except, uint32_t id)
{
    int n = 0;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o != except && !o->fork_hold && !o->exiting && runs_in(o) == m) {
            o->fork_hold = id;
            n++;
        }
    return n;
}

/* Is the held thread o sure to touch no guest memory, and to make or
 * remove no mapping, until its hold ends? */
static int held_still(ao_thread *o)
{
    if (o->fork_parked || o->fork_paused)
        return 1;
    if (o->in_call)
        return o->waiting_on || o->unlocked_safe;   /* it parks when it is back */
    return kplat_hold(o);   /* -1: no room to hold it */
}

/* Ends the hold id: its threads go on. A paused one stays paused once the
 * quit has begun: the quit keeps it so (kplat_nx.c). */
static void fork_release(uint32_t id)
{
    if (!id)
        return;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->fork_hold == id) {
            o->fork_hold = 0;
            o->paused_pc = 0;
            if (o->fork_paused && !k_frozen && !o->jc_paused)   /* (a stopped process's stays paused) */
                kplat_unhold(o);
        }
    kcond_broadcast(park_cv());
}

/* The fork child running on th (its parent's thread) is over: it exited or
 * called execve. A fork child that never calls execve may have started
 * threads of its own (daemon() then threads: Kate), and they run in the
 * parent's memory, which back_to_parent is about to copy back, freeing the
 * child's mappings (their stacks too). So each is held first, as a fork
 * holds its parent's threads, and once every one is still it is marked to
 * end where it stopped, never running its code again (g_parents_memory:
 * k_fork_park, kcond_wait and ao_dispatch end it, as they end the threads
 * of a process that ran execve). Returns the hold, for fork_child_let_go
 * once the memory is the parent's again (0: no other thread). k_lock held;
 * it waits without it. Unlike a fork's hold this cannot fail: the child is
 * gone either way.
 * After fork, every thread that runs in that memory and is not held already
 * is the child's: its own, or one of them running a vfork child of it
 * (posix_spawn from a worker), which ends too (SIGKILL), its thread gone
 * with the worker it ran on. (The parent's threads are held for the
 * child's life, and a fork child of the child holds every other thread
 * while it runs.) Not after vfork: the memory is the parent's for real,
 * and its threads run on in it, unheld; only the child's own stop. */
static uint32_t fork_child_stop_others(ao_thread *th, task *child)
{
    uint32_t id = ++g_hold_seq;
    if (!id)
        id = ++g_hold_seq;
    mm *m = child->vfork ? NULL : child->mm;
    int n = 0;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o != th && !o->old_mm && !o->fork_hold && (o->task == child || (m && runs_in(o) == m))) {
            o->fork_hold = id;
            n++;
        }
    if (!n)
        return 0;
    uint64_t start = k_now_ns();
    int told = 0;
    for (;;) {
        ao_thread *busy = NULL;
        for (ao_thread *o = k_live; o; o = o->live_next)
            if (o->fork_hold == id && held_still(o) <= 0)
                busy = o;   /* (-1, no room to pause it: it parks when it comes in) */
        if (!busy)
            break;
        if (!told && k_now_ns() - start > 2000000000ULL) {
            klog("pid %d: its end waits for its thread %d to come out of %s", child->pid, busy->tid,
                 k_syscall_name(busy->last_nr));
            told = 1;
        }
        kcond_wait(park_cv(), 2000000);
    }
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->fork_hold == id) {
            o->old_mm = &g_parents_memory;
            if (o->task && o->task != child && o->task->state == TASK_RUNNING) {
                o->task->nthreads = 0;
                task_exit(o->task, LX_SIGKILL);   /* a vfork child running on one of them */
            }
        }
    return id;
}

/* The end of fork_child_stop_others' hold, the parent's memory being its own
 * again: the held threads end (they find their old_mm set). One paused in
 * its own code (the console) cannot be moved out of it, and must never run
 * it again: it stays paused for good (kplat_abandon). */
static void fork_child_let_go(uint32_t id)
{
    if (!id)
        return;
    for (ao_thread *o = k_live, *next; o; o = next) {
        next = o->live_next;
        if (o->fork_hold != id)
            continue;
        o->fork_hold = 0;
        if (o->fork_paused && !k_frozen)
            kplat_abandon(o);
    }
    kcond_broadcast(park_cv());
}

/* th is about to fork in m: holds every other thread that runs in m and
 * waits until each is still. 0, with *idp the hold (0: there was nothing to
 * hold), or -LX_EINTR, nothing held, when th's process is to end or ran
 * execve meanwhile (th then ends: ao_dispatch). */
static long fork_hold_others(ao_thread *th, mm *m, uint32_t *idp)
{
    *idp = 0;
    uint32_t id = ++g_hold_seq;
    if (!id)
        id = ++g_hold_seq;
    int n = 0;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o != th && !o->fork_hold && runs_in(o) == m) {
            o->fork_hold = id;
            n++;
        }
    if (!n)
        return 0;
    uint64_t start = k_now_ns();
    int told = 0;
    th->fork_holding = id;
    for (;;) {
        /* First: a held thread that was in execve may have finished it
         * meanwhile, and t->mm is not m any more. */
        if (k_should_die(th->task) || th->old_mm) {
            th->fork_holding = 0;
            fork_release(id);
            return -LX_EINTR;
        }
        hold_mark(m, th, id);
        ao_thread *busy = NULL;
        for (ao_thread *o = k_live; o; o = o->live_next) {
            if (o->fork_hold != id)
                continue;
            int still = held_still(o);
            if (still < 0) {
                /* More threads to pause than the platform can keep track
                 * of: the fork fails, as Linux's may (EAGAIN). */
                th->fork_holding = 0;
                fork_release(id);
                klog("pid %d: fork: too many threads to hold", th->task->pid);
                return -LX_EAGAIN;
            }
            if (!still)
                busy = o;
        }
        if (!busy)
            break;
        if (!told && k_now_ns() - start > 2000000000ULL) {
            klog("pid %d: fork waits for thread %d (%s) to come out of %s", th->task->pid, busy->tid,
                 busy->task ? busy->task->comm : "?", k_syscall_name(busy->last_nr));
            told = 1;
        }
        /* A thread that parks wakes this; the time is for the PC's signal,
         * which is sent again, and for a call without k_lock to come back. */
        kcond_wait(park_cv(), 2000000);
    }
    th->fork_holding = 0;
    *idp = id;
    return 0;
}

void k_fork_park(ao_thread *th, int between_calls)
{
    if (!th->fork_hold || th->fork_parked)
        return;
    th->fork_parked = 1;
    kcond_broadcast(park_cv());   /* its fork counts it */
    while (th->fork_hold) {
        if (k_frozen)
            k_thread_exit(th);
        task *t = th->task;
        if (between_calls && k_should_die(t) && t->nthreads > 1 && !(t->fork_parent && th->tid == t->pid)) {
            /* The process is to end: this thread goes now, touching
             * nothing. The process ends when the child gives back the
             * thread it runs on, which counts in nthreads. (A thread parked
             * inside a call keeps what the call holds until the hold ends,
             * and ends then.) Never the thread a fork child runs on: it is
             * its parent's, and goes back to it when the child ends. */
            th->fork_parked = 0;
            th->fork_hold = 0;
            t->nthreads--;
            k_thread_leave(th);
        }
        kcond_wait(park_cv(), 200000000);   /* (fork_parked: no park in there) */
    }
    th->fork_parked = 0;
    /* It is a fork child's thread, and the child ended or ran execve
     * meanwhile (fork_child_stop_others): the call it is in must not go on,
     * not even to copy its results out (after execve the process's memory
     * is the new program's), and its code is gone. */
    if (th->old_mm == &g_parents_memory)
        k_thread_leave(th);
}

#ifdef AO_HOST
void k_fork_park_signal(ao_thread *th)
{
    /* As in ao_dispatch: in_kernel covers the time it waits for k_lock or
     * holds it. */
    __atomic_store_n(&th->in_kernel, 1, __ATOMIC_SEQ_CST);
    ao_lock(&k_lock);
    th->parked_in_guest = 1;
    /* Not "between calls" for the hold: a thread stopped in its own code
     * goes when the hold ends, as on the console, where it is paused (and an
     * injection may let it go towards its patched instruction meanwhile:
     * ksignal.c). */
    k_fork_park(th, 0);
    k_jc_park(th);   /* (a stopped process's thread stays here until SIGCONT) */
    th->parked_in_guest = 0;
    if (th->inject_state) {
        /* An injection let it go: its patched instruction takes it in. */
        ao_unlock(&k_lock);
        __atomic_store_n(&th->in_kernel, 0, __ATOMIC_SEQ_CST);
        return;
    }
    /* The hold may end first when the child is killed too (the quit): a
     * thread of a process that ended, or is to end, ends here, as its next
     * call would end it in ao_dispatch; one that runs its own code may
     * never make that call, and the PC cannot pause it. (A fork child's
     * thread goes on: its next call gives the thread back to its parent.) */
    task *t = th->task;
    if (k_frozen)
        k_thread_exit(th);
    if (t->state != TASK_RUNNING || th->old_mm)
        k_thread_leave(th);
    if (k_should_die(t) && !t->fork_parent)
        k_check_fatal(th);
    ao_unlock(&k_lock);
    __atomic_store_n(&th->in_kernel, 0, __ATOMIC_SEQ_CST);
}
#endif

/* ---- holds for code written while a program runs (ksignal.c) ---------------
 * The same holds serve asynchronous signal delivery, which writes a branch
 * into a running program's code, and a handler's return to a pc of its own
 * choosing, which writes a slot: no thread of that memory may run a page
 * while it is unmapped to be written (an instruction abort ends the game).
 * Unlike a fork's, such a hold may fail, and is waited for only so long:
 * every thread it holds already waits meanwhile, and what it was for can be
 * done later (an injection) or another way (a resume by a jump). */
#define HOLD_INJECT_NS 100000000ULL   /* an injection's hold: tried again later */
#define HOLD_CODE_NS 500000000ULL     /* a slot for rt_sigreturn */

void k_hold_release(uint32_t id) { fork_release(id); }
void k_fork_wake(void) { kcond_broadcast(park_cv()); }

/* One thread of a hold goes on (asynchronous signal delivery: the one let
 * into the loader through its patched instruction); the others stay. */
void k_hold_release_one(ao_thread *o)
{
    o->fork_hold = 0;
    o->paused_pc = 0;
    if (o->fork_paused && !k_frozen)
        kplat_unhold(o);
    kcond_broadcast(park_cv());
}

/* A job-control stop ends (SIGCONT, or SIGKILL): the threads the platform
 * paused for it go on, but those a hold keeps. */
void k_jc_unhold(task *t)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && o->jc_paused) {
            o->jc_paused = 0;
            if (o->fork_paused && !o->fork_hold && !k_frozen)
                kplat_unhold(o);
        }
    kcond_broadcast(park_cv());
}

/* Asynchronous signal delivery (ksignal.c), and a rt_sigreturn that writes
 * code: holds every thread that runs in m but except (the caller, in the
 * loader), target included, until each is still, as a fork does. 0 with
 * *idp the hold (0: there was nothing to hold), or -EAGAIN with nothing
 * held: target ended or came to the loader by itself meanwhile, a thread
 * could not be held, or it took too long. k_lock is let go while it
 * waits. */
long k_hold_mm(mm *m, ao_thread *except, uint32_t *idp, ao_thread *target)
{
    *idp = 0;
    uint32_t id = ++g_hold_seq;
    if (!id)
        id = ++g_hold_seq;
    if (!hold_mark(m, except, id))
        return target ? -LX_EAGAIN : 0;
    if (target && target->fork_hold != id) {
        fork_release(id);
        return -LX_EAGAIN;
    }
    uint64_t start = k_now_ns(), patience = target ? HOLD_INJECT_NS : HOLD_CODE_NS;
    for (;;) {
        if (k_frozen || k_now_ns() - start > patience) {
            fork_release(id);
            return -LX_EAGAIN;
        }
        if (target) {
            int alive = 0;
            for (ao_thread *o = k_live; o && !alive; o = o->live_next)
                alive = o == target;
            if (!alive || target->fork_hold != id || (target->fork_parked && !target->parked_in_guest)) {
                fork_release(id);
                return -LX_EAGAIN;
            }
        }
        hold_mark(m, except, id);
        ao_thread *busy = NULL;
        for (ao_thread *o = k_live; o; o = o->live_next) {
            if (o->fork_hold != id)
                continue;
            int still = held_still(o);
            if (still < 0) {
                fork_release(id);
                return -LX_EAGAIN;
            }
            if (!still)
                busy = o;
        }
        if (!busy)
            break;
        kcond_wait(park_cv(), 2000000);
    }
    *idp = id;
    return 0;
}

/* The process is over: release what it holds and leave a zombie. Its
 * memory goes at once only when no other thread of it is live (above). */
void task_exit(task *t, int status)
{
    if (t->state != TASK_RUNNING)
        return;
    t->state = TASK_ZOMBIE;
    t->exit_status = status;
    fdt_put(t->fdt);
    t->fdt = NULL;
    if (!t->fork_parent && !t->vfork)
        k_retire_mm(t->mm, t, k_current());
    t->mm = NULL;
    vn_put(t->cwd);
    t->cwd = NULL;
    k_signal_task_exit(t);   /* PR_SET_PDEATHSIG, orphaned groups, pidfds (ksignal.c) */
    /* Orphans go to init; without one (it is gone too), nobody reaps them. */
    task *init = k_init_task && k_init_task != t && k_init_task->state == TASK_RUNNING ? k_init_task : NULL;
    for (task *c = k_tasks; c; c = c->next)
        if (c->parent == t) {
            c->parent = init;
            c->ppid = init ? init->pid : 0;
            c->exit_signal = LX_SIGCHLD;   /* (Linux's reparent_leader: init's plain wait4 must see it) */
            if (c->state == TASK_ZOMBIE) {
                if (init)
                    kcond_broadcast(&init->wait_cv);
                else
                    c->state = TASK_DEAD;
            }
        }
    if (t == k_init_task) {
        k_init_exit = status;
        k_init_done = 1;
        kcond_broadcast(&k_init_cv);
    }
    notify_parent(t);
}

static void clear_child_tid(ao_thread *th)
{
    if (!th->clear_tid)
        return;
    uint32_t zero = 0;
    if (!copy_to_user(th->clear_tid, &zero, 4))
        k_futex_wake_counted((uint32_t *)(uintptr_t)th->clear_tid, 1 << 30);
    th->clear_tid = 0;
}

/* The fork child th is running as gave up its parent's memory (it exited
 * or called execve): th becomes the parent again, returning from fork. */
static void back_to_parent(ao_thread *th, task *child)
{
    task *parent = child->fork_parent;
    if (child->fork_snap) {
        mm_restore(parent->mm, child->fork_snap);
        child->fork_snap = NULL;
    }
    /* The memory is the parent's again: the threads held for the child go
     * on. */
    fork_release(child->fork_hold);
    child->fork_hold = 0;
    /* The thread's own signal state is the parent's again (ksignal.c):
     * what the child left of its own goes; the CPU time it used goes with
     * it. */
    k_signal_fork_end(th, child);
    k_signal_thread_free(th);
    th->task = parent;
    th->tid = child->fork_tid;
    th->clear_tid = child->fork_clear_tid;
    th->sig_pending = child->fork_sig_pending;
    th->sig_queue = child->fork_sig_queue;
    child->fork_sig_queue = NULL;
    child->fork_sig_pending = 0;
    th->sigmask = child->fork_sigmask;
    th->restore_sigmask = 0;
    th->ss_sp = child->fork_ss_sp;
    th->ss_size = child->fork_ss_size;
    th->ss_flags = child->fork_ss_flags;
    th->sud_mode = child->fork_sud_mode;
    th->sud_selector = child->fork_sud_selector;
    th->sud_off = child->fork_sud_off;
    th->sud_len = child->fork_sud_len;
    th->restart_kind = K_RESTART_NONE;   /* (the child's call in progress is not the parent's) */
    th->sig_redo = 0;
    /* What clone writes to the parent's memory, written now that it is the
     * parent's own again (mm_restore would have undone it). */
    uint32_t cpid = (uint32_t)child->pid;
    if (child->fork_ptid_at)
        copy_to_user(child->fork_ptid_at, &cpid, 4);
    if (child->fork_pidfd_at)
        copy_to_user(child->fork_pidfd_at, &child->fork_pidfd, 4);
    child->fork_ptid_at = child->fork_pidfd_at = 0;
    th->regs = child->fork_regs;
    th->regs.x[0] = (uint64_t)child->pid;
    th->resume_kind = AO_RESUME_STUB;
    th->resume_stub = child->fork_stub;
    child->fork_parent = NULL;
    child->vfork = 0;
}

/* Is th the thread the fork child t runs on, its parent's (sys_clone gave
 * it the child's pid for its id)? Any other thread of t is one t started. */
int k_on_parents_thread(const ao_thread *th, const task *t)
{
    return t->fork_parent && th->tid == t->pid;
}

/* execve in a fork child, from the thread it runs on (k_execve refuses the
 * others): first its own threads stop (fork_child_stop_others), then the new
 * program gets a host thread of its own and th goes back to the parent.
 * Without a thread (memory is short, or the game's thread limit is reached)
 * the program ends at once (SIGKILL, as the parent sees it): a process with
 * no thread would never end, and the quit would wait for it. */
uint32_t k_fork_child_stop(ao_thread *th) { return fork_child_stop_others(th, th->task); }

void k_fork_child_detach(ao_thread *th, mm *nm, const ao_regs *regs, uint32_t stop)
{
    task *child = th->task;
    ao_thread *c = k_thread_alloc();
    child->mm = nm;
    child->nthreads = 1;
    if (c) {
        c->regs = *regs;
        c->resume_kind = AO_RESUME_JUMP;
        c->tid = child->pid;
        /* Its mask and its own pending signals stay across execve. */
        c->sigmask = th->sigmask;
        c->sig_pending = th->sig_pending;
        c->sig_queue = th->sig_queue;
        th->sig_queue = NULL;
        th->sig_pending = 0;
    }
    back_to_parent(th, child);
    fork_child_let_go(stop);
    if (!c || k_thread_start(c, child)) {
        klog("pid %d (%s): no thread for the new program; it ends", child->pid, child->comm);
        k_thread_free(c);
        child->nthreads = 0;
        task_exit(child, LX_SIGKILL);
    }
}

/* The fork child running on th, its parent's thread, ends with a wait
 * status: its own threads stop where they are, it becomes a zombie, the
 * parent gets its memory and its thread back (returning from fork with the
 * child's pid), and the stopped threads end. */
static long fork_child_exit(ao_thread *th, task *child, int status)
{
    if (child->group_exiting)
        status = child->group_status;   /* another of its threads called exit_group first */
    uint32_t stop = fork_child_stop_others(th, child);
    task_exit(child, status);
    back_to_parent(th, child);
    fork_child_let_go(stop);
    return (long)th->regs.x[0];
}

long sys_exit(ao_thread *th, int code)
{
    task *t = th->task;
    clear_child_tid(th);
    /* The thread a fork child runs on is its parent's: it cannot end alone,
     * so the child ends with it, as it would with exit_group. */
    if (k_on_parents_thread(th, t))
        return fork_child_exit(th, t, (code & 0xff) << 8);
    /* Any other thread just ends, a fork child's own too: a daemon that
     * forked without execve goes on when one of its workers exits. */
    if (--t->nthreads <= 0)
        task_exit(t, (code & 0xff) << 8);
    k_thread_exit(th);
}

/* Ends the whole process with a wait status (an exit code << 8, or a signal). */
long k_exit_group(ao_thread *th, int status)
{
    task *t = th->task;
    clear_child_tid(th);
    if (t->fork_parent) {
        if (!k_on_parents_thread(th, t)) {
            /* A thread the fork child started (abort() or exit() in a
             * worker): only the thread the child runs on can give its
             * parent the thread back. That thread ends the child at its
             * next call, with this status (k_check_fatal), and any wait of
             * it ends now; this thread goes at once, touching nothing. */
            if (!t->group_exiting) {
                t->group_exiting = 1;
                t->group_status = status;
            }
            t->sigpending |= 1ULL << (LX_SIGKILL - 1);
            kcond_broadcast(&t->wait_cv);
            k_poll_wake();
            kcond_broadcast(park_cv());
            t->nthreads--;
            k_thread_exit(th);
        }
        return fork_child_exit(th, t, status);
    }
    task_exit(t, status);
    t->nthreads = 0;
    k_thread_exit(th);
}

long sys_exit_group(ao_thread *th, int code) { return k_exit_group(th, (code & 0xff) << 8); }

/* ---- clone ------------------------------------------------------------- */

/* A system call's stub saves x16, x17 and x30 in the 24 bytes below the
 * guest's sp, where Linux's svc writes nothing. Code that keeps data there
 * across an svc is rare, as a signal may land there any time, but Go's
 * runtime·clone does it with every signal blocked: it leaves the child's
 * m, g and function (and a magic word) just below the new thread's stack
 * top, and the child reads them after its first call (gettid). So for a
 * thread started on a stack of its own, while it makes calls with its sp
 * still at that top, what was there is put back after each call, and the
 * thread resumes by a jump (its registers come from its context; x16 and
 * x17 are not kept, as at a function's entry). Called at the end of a
 * system call (not of an asynchronous entry, which must keep them). */
void k_fresh_stack(ao_thread *th)
{
    if (th->regs.sp != th->fresh_sp || th->resume_kind != AO_RESUME_STUB || th->resume_stub != th->stub_ret ||
        copy_to_user(th->fresh_sp - 32, th->fresh_red, sizeof(th->fresh_red))) {
        th->fresh_sp = 0;   /* it moved on (or has a frame to run): nothing more to keep */
        return;
    }
    th->resume_kind = AO_RESUME_JUMP;
}

long sys_clone(ao_thread *th, uint64_t flags, uint64_t newsp, uint64_t ptid, uint64_t tls, uint64_t ctid)
{
    /* No namespaces here yet (the isolation design's W1 stop-gap): every
     * CLONE_NEW* flag is refused with EPERM, as sys.c's unshare does. A
     * plain fork in their place let bubblewrap go on, and hang; refused, it
     * says "Creating new namespace failed", which glycin takes as "no
     * sandbox here". (CLONE_NEWTIME, 0x80, is clone3's and unshare's only:
     * in clone's flags that bit is the exit signal's.) */
    if (flags & 0x7e020000ULL)
        return -LX_EPERM;
    task *t = th->task;
    /* clone has one pointer for both (clone3 has two). */
    if ((flags & LX_CLONE_PIDFD) && ((flags & LX_CLONE_PARENT_SETTID) || (flags & LX_CLONE_THREAD)))
        return -LX_EINVAL;
    if (flags & LX_CLONE_THREAD) {
        if (!(flags & LX_CLONE_VM) || !(flags & LX_CLONE_SIGHAND))
            return -LX_EINVAL;
        ao_thread *c = k_thread_alloc();
        if (!c)
            return -LX_EAGAIN;
        c->regs = th->regs;
        c->regs.x[0] = 0;
        if (newsp)
            c->regs.sp = newsp;
        if (flags & LX_CLONE_SETTLS)
            c->regs.tpidr = tls;
        /* On a stack of its own, the thread starts with a jump to the
         * instruction after the svc, which writes nothing below its sp: the
         * stub epilogue's way would leave x16, x17 and x30 just below it
         * for the epilogue to take back, where Go's runtime·clone keeps
         * what its child reads first (Linux writes nothing there). x16
         * and x17 are not kept, as at a function's entry. */
        c->resume_kind = newsp ? AO_RESUME_JUMP : AO_RESUME_STUB;
        c->resume_stub = th->stub_ret;
        if (newsp && !copy_from_user(c->fresh_red, newsp - 32, sizeof(c->fresh_red)))
            c->fresh_sp = newsp;   /* (k_fresh_stack: kept across its first calls) */
        c->tid = k_new_tid();
        c->sigmask = th->sigmask;
        snprintf(c->comm, sizeof(c->comm), "%s", k_thread_name(th));
        if (flags & LX_CLONE_CHILD_CLEARTID)
            c->clear_tid = ctid;
        uint32_t tid = (uint32_t)c->tid;
        if (flags & LX_CLONE_PARENT_SETTID)
            copy_to_user(ptid, &tid, 4);
        if (flags & LX_CLONE_CHILD_SETTID)
            copy_to_user(ctid, &tid, 4);
        t->nthreads++;
        if (k_thread_start(c, t)) {
            t->nthreads--;
            k_thread_free(c);
            return -LX_EAGAIN;
        }
        return c->tid;
    }

    /* A new process: fork, or vfork with CLONE_VM. A fork's child runs in
     * this memory until it calls execve or exits, when its copy is put
     * back: the other threads in it are held from before the copy is taken
     * (above). Whatever can fail comes before task_new, so that a failed
     * fork leaves no process without a thread. */
    uint32_t hold = 0;
    snapshot *snap = NULL;
    if (!(flags & LX_CLONE_VM)) {
        long r = fork_hold_others(th, t->mm, &hold);
        if (r)
            return r;
    }
    /* The file table before the copy of the memory: that copy can take
     * most of what the loader has left. */
    fdtable *fdt = (flags & LX_CLONE_FILES) ? (t->fdt->refs++, t->fdt) : fdt_copy(t->fdt);
    if (!fdt) {
        fork_release(hold);
        return -LX_ENOMEM;
    }
    if (!(flags & LX_CLONE_VM)) {
        snap = mm_snapshot(t->mm, th->regs.sp);
        if (!snap) {
            fdt_put(fdt);
            fork_release(hold);
            klog("pid %d (%s): fork: no memory for the copy of its writable memory", t->pid, t->comm);
            return -LX_ENOMEM;
        }
    }
    /* CLONE_PIDFD: in this table, not the child's (copied above), for the
     * pid task_new gives next (nothing else runs meanwhile: k_lock). */
    int pidfd = (flags & LX_CLONE_PIDFD) ? k_pidfd_new(t, g_next_pid, 0) : 0;
    task *c = pidfd >= 0 ? task_new(t) : NULL;
    if (!c) {
        if (pidfd > 0)
            sys_close(t, pidfd);
        fdt_put(fdt);
        mm_snapshot_free(t->mm, snap);
        fork_release(hold);
        return pidfd < 0 ? pidfd : -LX_ENOMEM;
    }
    c->fdt = fdt;
    c->mm = t->mm;
    c->nthreads = 1;
    snprintf(c->comm, sizeof(c->comm), "%s", k_thread_name(th));   /* (the forking thread's, as on Linux) */
    c->fork_parent = t;
    c->fork_snap = snap;
    c->fork_hold = hold;
    c->fork_regs = th->regs;
    c->fork_stub = th->stub_ret;
    c->fork_tid = th->tid;
    c->fork_clear_tid = th->clear_tid;
    /* Signals (ksignal.c): what it sends its parent when it ends; and this
     * thread's own state, which the child does not inherit (no pending
     * signal, no Syscall User Dispatch) or may change (its mask, its
     * altstack), kept for when the thread is the parent's again. */
    c->exit_signal = (int)(flags & LX_CSIGNAL);
    c->fork_sigmask = th->sigmask;
    c->fork_sig_pending = th->sig_pending;
    c->fork_sig_queue = th->sig_queue;
    th->sig_queue = NULL;
    th->sig_pending = 0;
    c->fork_ss_sp = th->ss_sp;
    c->fork_ss_size = th->ss_size;
    c->fork_ss_flags = th->ss_flags;
    c->fork_sud_mode = th->sud_mode;
    c->fork_sud_selector = th->sud_selector;
    c->fork_sud_off = th->sud_off;
    c->fork_sud_len = th->sud_len;
    th->sud_mode = 0;
    k_signal_fork(th, c);
    if (flags & LX_CLONE_VM)
        c->vfork = 1;    /* memory really shared: nothing to copy back, nobody held */
    uint32_t pid = (uint32_t)c->pid;
    /* CLONE_PARENT_SETTID and CLONE_PIDFD write to the parent's memory: at
     * once when it is shared (CLONE_VM), else once the parent's copy is
     * back (back_to_parent), which would undo a write made now. */
    if (flags & LX_CLONE_VM) {
        if (flags & LX_CLONE_PARENT_SETTID)
            copy_to_user(ptid, &pid, 4);
        if (flags & LX_CLONE_PIDFD)
            copy_to_user(ptid, &pidfd, 4);
    } else {
        c->fork_ptid_at = (flags & LX_CLONE_PARENT_SETTID) ? ptid : 0;
        c->fork_pidfd_at = (flags & LX_CLONE_PIDFD) ? ptid : 0;
        c->fork_pidfd = pidfd;
    }
    /* From here this host thread runs the child. */
    th->task = c;
    th->tid = c->pid;
    th->clear_tid = (flags & LX_CLONE_CHILD_CLEARTID) ? ctid : 0;
    if (flags & LX_CLONE_CHILD_SETTID)
        copy_to_user(ctid, &pid, 4);
    if (newsp) {
        th->regs.sp = newsp;
        th->resume_kind = AO_RESUME_JUMP;   /* (nothing written below a new stack: see above) */
    }
    if (flags & LX_CLONE_SETTLS)
        th->regs.tpidr = tls;
    return 0;
}

/* ---- wait ---------------------------------------------------------------- */

static int matches(task *self, task *c, int pid)
{
    if (c->parent != self || c->state == TASK_DEAD)
        return 0;
    if (pid > 0)
        return c->pid == pid;
    if (pid == -1)
        return 1;
    if (pid == 0)
        return c->pgid == self->pgid;
    return c->pgid == -pid;
}

/* Linux's eligible_child: a "clone" child, one whose exit signal is not
 * SIGCHLD (clone without CSIGNAL: Qt's forkfd makes its QProcess children
 * so, with a pidfd and no signal), is waited for only with __WCLONE, and
 * __WCLONE waits for those only; __WALL for both. A plain waitpid(-1) of
 * some other part of the program cannot take such a child from the code
 * that waits for it with its pidfd. */
static int wait_kind_ok(const task *c, int options)
{
    if (options & LX_WALL)
        return 1;
    return (c->exit_signal != LX_SIGCHLD) == !!(options & (int)LX_WCLONE);
}

long sys_wait4(ao_thread *th, int pid, uint64_t ustatus, int options, uint64_t urusage)
{
    task *self = th->task;
    if (options & ~(LX_WNOHANG | LX_WUNTRACED | LX_WCONTINUED | LX_WNOTHREAD | (int)LX_WCLONE | LX_WALL))
        return -LX_EINVAL;
    for (;;) {
        int any = 0;
        for (task *c = k_tasks; c; c = c->next) {
            if (!matches(self, c, pid) || !wait_kind_ok(c, options))
                continue;
            any = 1;
            /* A stop (WUNTRACED) or a continue (WCONTINUED) not reported
             * yet (ksignal.c's job control). */
            if (c->state == TASK_RUNNING && c->jc_report &&
                ((c->jc_report == 1 && (options & LX_WUNTRACED)) || (c->jc_report == 2 && (options & LX_WCONTINUED)))) {
                int st = c->jc_report == 1 ? ((c->jc_sig & 0xff) << 8) | 0x7f : 0xffff;
                if (ustatus && copy_to_user(ustatus, &st, 4))
                    return -LX_EFAULT;
                c->jc_report = 0;
                return c->pid;
            }
            if (c->state != TASK_ZOMBIE)
                continue;
            int status = c->exit_status;
            if (ustatus && copy_to_user(ustatus, &status, 4))
                return -LX_EFAULT;
            if (urusage) {
                lx_rusage ru;
                k_child_rusage(c, &ru);   /* (its CPU time: ksignal.c) */
                copy_to_user(urusage, &ru, sizeof(ru));
            }
            c->state = TASK_DEAD;
            k_signal_reaped(self, c);
            return c->pid;
        }
        if (!any)
            return -LX_ECHILD;
        if (options & LX_WNOHANG)
            return 0;
        /* A signal ends the wait (restarted after an SA_RESTART handler),
         * SIGKILL too, even when the child it waits for never changes. */
        if (k_signal_interrupts(th))
            return -LX_ERESTARTSYS;
        kcond_wait(&self->wait_cv, 1000000000LL);
    }
}

/* waitid's choice of children: P_ALL, P_PID (and P_PIDFD's), P_PGID. */
static int wmatch(task *self, task *c, int idtype, int id)
{
    if (c->parent != self || c->state == TASK_DEAD)
        return 0;
    if (idtype == LX_P_PID)
        return c->pid == id;
    if (idtype == LX_P_PGID)
        return c->pgid == (id ? id : self->pgid);
    return 1;
}

/* waitid: as wait4, with what it found in a siginfo of which Linux writes
 * six fields (all zero when nothing was found, an error included). */
#define WAIT_EAGAIN 0x08000000   /* (an option bit Linux leaves free: see P_PIDFD below) */
long sys_waitid(ao_thread *th, int idtype, int id, uint64_t uinfo, int options, uint64_t urusage)
{
    task *self = th->task;
    if (options & ~(LX_WNOHANG | LX_WNOWAIT | LX_WEXITED | LX_WSTOPPED | LX_WCONTINUED | LX_WNOTHREAD | (int)LX_WCLONE |
                    LX_WALL))
        return -LX_EINVAL;
    if (!(options & (LX_WEXITED | LX_WSTOPPED | LX_WCONTINUED)))
        return -LX_EINVAL;
    switch (idtype) {
    case LX_P_ALL:
        break;
    case LX_P_PID:
        if (id <= 0)
            return -LX_EINVAL;
        break;
    case LX_P_PGID:
        if (id < 0)
            return -LX_EINVAL;
        break;
    case LX_P_PIDFD: {
        if (id < 0)
            return -LX_EINVAL;
        int nb = 0;
        int pid = k_pidfd_pid(self, id, &nb);
        if (pid < 0)
            return pid;
        idtype = LX_P_PID;
        id = pid;
        /* A non-blocking pidfd: EAGAIN while its child has not changed
         * (WNOHANG still says 0). */
        if (nb && !(options & LX_WNOHANG))
            options |= LX_WNOHANG | WAIT_EAGAIN;
        break;
    }
    default:
        return -LX_EINVAL;
    }
    int32_t f[6] = {0, 0, 0, 0, 0, 0};   /* si_signo, si_errno, si_code, si_pid, si_uid, si_status */
    long r;
    for (;;) {
        int any = 0;
        task *found = NULL;
        for (task *c = k_tasks; c && !found; c = c->next) {
            if (!wmatch(self, c, idtype, id) || !wait_kind_ok(c, options))
                continue;
            any = 1;
            if (c->state == TASK_ZOMBIE && (options & LX_WEXITED)) {
                int st = c->exit_status;
                f[2] = (st & 0x7f) ? ((st & 0x80) ? LX_CLD_DUMPED : LX_CLD_KILLED) : LX_CLD_EXITED;
                f[5] = (st & 0x7f) ? (st & 0x7f) : ((st >> 8) & 0xff);
                if (!(options & LX_WNOWAIT)) {
                    c->state = TASK_DEAD;
                    k_signal_reaped(self, c);
                }
            } else if (c->state == TASK_RUNNING && c->jc_report == 1 && (options & LX_WSTOPPED)) {
                f[2] = LX_CLD_STOPPED;
                f[5] = c->jc_sig;
                if (!(options & LX_WNOWAIT))
                    c->jc_report = 0;
            } else if (c->state == TASK_RUNNING && c->jc_report == 2 && (options & LX_WCONTINUED)) {
                f[2] = LX_CLD_CONTINUED;
                f[5] = LX_SIGCONT;
                if (!(options & LX_WNOWAIT))
                    c->jc_report = 0;
            } else {
                continue;
            }
            f[0] = LX_SIGCHLD;
            f[3] = c->pid;
            f[4] = (int32_t)c->cred.uid;
            found = c;
        }
        if (found) {
            r = 0;
            if (urusage) {
                lx_rusage ru;
                k_child_rusage(found, &ru);
                if (copy_to_user(urusage, &ru, sizeof(ru)))
                    return -LX_EFAULT;
            }
            break;
        }
        if (!any) {
            r = -LX_ECHILD;
            break;
        }
        if (options & LX_WNOHANG) {
            r = (options & WAIT_EAGAIN) ? -LX_EAGAIN : 0;
            break;
        }
        if (k_signal_interrupts(th))
            return -LX_ERESTARTSYS;
        kcond_wait(&self->wait_cv, 1000000000LL);
    }
    if (uinfo) {
        static const int off[6] = {0, 4, 8, 16, 20, 24};
        for (int i = 0; i < 6; i++)
            if (copy_to_user(uinfo + (uint64_t)off[i], &f[i], 4))
                return -LX_EFAULT;
    }
    return r;
}

/* ---- signals ------------------------------------------------------------- */

/* Sends sig to a process (kill and its kind). Generation, delivery and
 * the default actions are ksignal.c's: a signal to the caller's own
 * process is taken as its call ends, one that ends it too. */
static long send_signal(ao_thread *th, task *target, int sig) { return k_send_signal(th, target, NULL, sig, NULL); }

/* A signal from the terminal (Ctrl-C) to a process group. */
long k_signal_pgrp(int pgrp, int sig)
{
    long r = -LX_ESRCH;
    for (task *t = k_tasks; t; t = t->next)
        if (t->state == TASK_RUNNING && t->pgid == pgrp)
            r = k_signal_from_terminal(t, sig);
    return r;
}

/* Shutdown: every Linux process is killed (SIGKILL: no handler can keep
 * it). Returns how many were still running. */
int k_kill_all(void)
{
    int n = 0;
    for (task *t = k_tasks; t; t = t->next)
        if (t->state == TASK_RUNNING) {
            send_signal(NULL, t, LX_SIGKILL);
            n++;
        }
    return n;
}

int k_running_tasks(void)
{
    int n = 0;
    for (task *t = k_tasks; t; t = t->next)
        n += t->state == TASK_RUNNING;
    return n;
}

long sys_kill(ao_thread *th, int pid, int sig)
{
    if (sig < 0 || sig > LX_NSIG)
        return -LX_EINVAL;
    if (pid > 0)
        return send_signal(th, task_by_pid(pid), sig);
    task *self = th->task;
    if (pid == -1) {
        /* Every process this one may signal, but init and itself; success
         * when there was any (the ones it may not signal are skipped). */
        long r = 0;
        int count = 0;
        for (task *t = k_tasks; t; t = t->next) {
            if (t->state != TASK_RUNNING || t->pid == 1 || t == self)
                continue;
            long x = send_signal(th, t, sig);
            count++;
            if (x != -LX_EPERM)
                r = x;
        }
        return count ? r : -LX_ESRCH;
    }
    /* A process group: success when any member got it, else the last error. */
    int pg = pid == 0 ? self->pgid : -pid;
    long r = -LX_ESRCH;
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING || t->pgid != pg || t == self)
            continue;   /* itself last, below */
        long x = send_signal(th, t, sig);
        if (r)
            r = x;
    }
    if (self->pgid == pg) {
        long x = send_signal(th, self, sig);
        /* A fork child the signal ended: th runs its parent again, and x is
         * the parent's return value from fork. */
        if (th->task != self)
            return x;
        return r ? x : 0;
    }
    return r;
}

/* The live thread tid (of process in, if not NULL). */
static ao_thread *thread_by_tid(int tid, task *in)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->tid == tid && !o->exiting && o->task && o->task->state == TASK_RUNNING && (!in || o->task == in))
            return o;
    return NULL;
}

/* tgkill and tkill: to that thread (thread-directed: it takes the signal
 * itself, whatever the others block). */
long sys_tgkill(ao_thread *th, int tgid, int tid, int sig)
{
    if (tgid <= 0 || tid <= 0 || sig < 0 || sig > LX_NSIG)
        return -LX_EINVAL;
    task *t = task_by_pid(tgid);
    ao_thread *to = t ? thread_by_tid(tid, t) : NULL;
    if (!to)
        return -LX_ESRCH;
    return k_send_signal(th, t, to, sig, NULL);
}

long sys_tkill(ao_thread *th, int tid, int sig)
{
    if (tid <= 0 || sig < 0 || sig > LX_NSIG)
        return -LX_EINVAL;
    ao_thread *to = thread_by_tid(tid, NULL);
    if (!to)
        return -LX_ESRCH;
    return k_send_signal(th, to->task, to, sig, NULL);
}

/* The signal whose default action will end t at its next system call
 * (k_check_fatal), or 0. Waits that stop for it use the same rule: one that
 * stopped for a signal left pending would fail again and again. */
int k_fatal_pending(const task *t)
{
    /* ksignal.c sets the SIGKILL bit for every signal that ends the process,
     * with its wait status in exit_status. */
    if (!t || !(t->sigpending & (1ULL << (LX_SIGKILL - 1))))
        return 0;
    return t->exit_status & 0xff ? t->exit_status & 0xff : LX_SIGKILL;
}

/* The default action of a signal that arrived from another process. */
void k_check_fatal(ao_thread *th)
{
    int sig = k_fatal_pending(th->task);
    if (sig)   /* (a fork child that another of its threads ended: that one's status) */
        k_exit_group(th, th->task->group_exiting ? th->task->group_status : sig);
}

long sys_rt_sigaction(ao_thread *th, int sig, uint64_t uact, uint64_t uold, size_t sz)
{
    if (sig < 1 || sig > LX_NSIG || sz != 8)
        return -LX_EINVAL;
    task *t = th->task;
    if (uold && copy_to_user(uold, &t->sigact[sig], sizeof(lx_sigaction)))
        return -LX_EFAULT;
    if (uact) {
        if (sig == LX_SIGKILL || sig == LX_SIGSTOP)
            return -LX_EINVAL;
        lx_sigaction a;
        if (copy_from_user(&a, uact, sizeof(a)))
            return -LX_EFAULT;
        a.mask &= ~((1ULL << (LX_SIGKILL - 1)) | (1ULL << (LX_SIGSTOP - 1)));
        t->sigact[sig] = a;
        /* Ignored now (SIG_IGN, or SIG_DFL of one whose default is to be
         * ignored): what is pending of it goes, every thread's too. */
        int dfl_ign = a.handler == LX_SIG_DFL && (sig == LX_SIGCHLD || sig == LX_SIGCONT || sig == LX_SIGURG ||
                                                  sig == LX_SIGWINCH);
        if (a.handler == LX_SIG_IGN || dfl_ign)
            k_signal_discard(t, sig);   /* its queued siginfo too (ksignal.c) */
    }
    return 0;
}

long sys_rt_sigprocmask(ao_thread *th, int how, uint64_t uset, uint64_t uold, size_t sz)
{
    if (sz != 8)
        return -LX_EINVAL;
    if (uold && copy_to_user(uold, &th->sigmask, 8))
        return -LX_EFAULT;
    if (uset) {
        uint64_t s;
        if (copy_from_user(&s, uset, 8))
            return -LX_EFAULT;
        s &= ~((1ULL << (LX_SIGKILL - 1)) | (1ULL << (LX_SIGSTOP - 1)));
        uint64_t was = th->sigmask;
        if (how == LX_SIG_BLOCK)
            th->sigmask |= s;
        else if (how == LX_SIG_UNBLOCK)
            th->sigmask &= ~s;
        else if (how == LX_SIG_SETMASK)
            th->sigmask = s;
        else
            return -LX_EINVAL;
        k_signal_blocked(th, th->sigmask & ~was);   /* another thread takes them now (ksignal.c) */
    }
    return 0;
}

/* ---- futex --------------------------------------------------------------- */

/* Every real wake-up (FUTEX_WAKE, a requeue, CLONE_CHILD_CLEARTID) counts in
 * its word's bucket. A waiter that wakes with the count unchanged was woken
 * by a signal (k_sig_wake) or for nothing: it restarts or waits again, and
 * never mistakes a real wake-up for an interruption (which would lose it).
 * The console's svcWaitForAddress cannot say why it woke; this does not
 * need it to. */
static uint32_t g_fx_gen[256];
static uint32_t *fx_gen(uint64_t uaddr) { return &g_fx_gen[(uaddr >> 2) & 255]; }

int k_futex_wake_counted(uint32_t *p, int n)
{
    (*fx_gen((uint64_t)(uintptr_t)p))++;
    return k_futex_wake(p, n);
}

long sys_futex(ao_thread *th, uint64_t uaddr, int op, uint32_t val, uint64_t utimeout, uint64_t uaddr2, uint32_t val3)
{
    (void)uaddr2;
    (void)val3;
    int cmd = op & LX_FUTEX_CMD_MASK;
    if ((uaddr & 3) || mm_check(th->task->mm, uaddr, 4, 0))
        return -LX_EFAULT;
    uint32_t *p = (uint32_t *)(uintptr_t)uaddr;
    switch (cmd) {
    case LX_FUTEX_WAIT:
    case LX_FUTEX_WAIT_BITSET: {
        int64_t timeout = -1;
        if (utimeout) {
            lx_timespec ts;
            if (copy_from_user(&ts, utimeout, sizeof(ts)))
                return -LX_EFAULT;
            int64_t ns = ts.tv_sec * 1000000000LL + ts.tv_nsec;
            if (cmd == LX_FUTEX_WAIT_BITSET) { /* absolute */
                int64_t now = (op & LX_FUTEX_CLOCK_REALTIME) ? (int64_t)k_realtime_ns() : (int64_t)k_now_ns();
                ns -= now;
                if (ns < 0)
                    ns = 0;
            }
            timeout = ns;
        }
        /* In slices of 200 ms, so that a fatal signal is seen. A restart
         * with no handler run (ksignal.c) goes on to the same end. */
        uint64_t end = timeout >= 0 ? k_now_ns() + (uint64_t)timeout : 0;
        if (th->restart_kind == K_RESTART_FUTEX && timeout >= 0)
            end = th->restart_deadline;
        th->restart_kind = K_RESTART_NONE;
        for (;;) {
            int64_t slice = 200000000;
            if (timeout >= 0) {
                uint64_t now = k_now_ns();
                if (now >= end)
                    return -LX_ETIMEDOUT;
                if ((int64_t)(end - now) < slice)
                    slice = (int64_t)(end - now);
            }
            /* A signal ends the wait as on Linux: restarted, or EINTR after a
             * handler without SA_RESTART; always EINTR after a handler with
             * a timeout (ERESTART_RESTARTBLOCK). */
            if (k_signal_interrupts(th)) {
                if (timeout < 0)
                    return -LX_ERESTARTSYS;
                th->restart_kind = K_RESTART_FUTEX;
                th->restart_deadline = end;
                return -LX_ERESTART_RESTARTBLOCK;
            }
            uint32_t gen = *fx_gen(uaddr);
            /* It only reads the word meanwhile, and goes back through
             * ao_dispatch's end: a fork's hold need not wait for it. */
            th->unlocked_safe = 1;
            th->futex_addr = uaddr;
            ao_unlock(&k_lock);
            int r = k_futex_wait(p, val, slice);
            ao_lock(&k_lock);
            th->futex_addr = 0;
            th->unlocked_safe = 0;
            k_jc_park(th);   /* (a stopped process's waiter goes no further) */
            if (r == 0 && *fx_gen(uaddr) == gen)
                continue;   /* no FUTEX_WAKE: a signal (seen above) or nothing */
            if (r != -LX_ETIMEDOUT)
                return r;
        }
    }
    case LX_FUTEX_WAKE:
    case LX_FUTEX_WAKE_BITSET:
        return k_futex_wake_counted(p, (int)val);
    case LX_FUTEX_REQUEUE:
    case LX_FUTEX_CMP_REQUEUE:
        if (cmd == LX_FUTEX_CMP_REQUEUE && __atomic_load_n(p, __ATOMIC_SEQ_CST) != val3)
            return -LX_EAGAIN;
        /* Waking everyone is a correct, if slower, requeue. */
        return k_futex_wake_counted(p, 1 << 30);
    }
    return -LX_ENOSYS;
}
