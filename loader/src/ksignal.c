/* SPDX-License-Identifier: MIT
 *
 * Signals: Linux's, delivered to the guest's own handlers.
 *
 * State, under k_lock as everything in the kernel: a process's dispositions
 * (task.sigact), its process-directed pending set and siginfo queue
 * (task.sigpending, task.sigq); each thread's mask, its thread-directed
 * pending set and queue, its alternate stack (ao_thread). A standard
 * signal is pending at most once per target; real-time ones queue in
 * order, up to MAX_QUEUED a process.
 *
 * Generation (k_send_signal) is Linux's send_signal: the permission check,
 * SIGKILL and any fatal signal nobody handles or blocks taking the whole
 * process down at once, SIGCONT and the stop signals cancelling each other,
 * an ignored signal dropped unless blocked, pid 1's rules, and the choice
 * of a thread for a process-directed signal (complete). The set a thread
 * waits for in rt_sigtimedwait counts as blocked there (Linux's
 * real_blocked: blocks), so that the call gets it.
 *
 * Delivery is at the end of every system call (ao_dispatch calls
 * k_signal_deliver), as arm64's do_signal runs on the way back to user
 * space: a pending signal the thread does not block is taken, and its
 * default action runs (ignore, stop, end the process) or its handler does:
 * Linux's arm64 rt_sigframe goes on the guest's stack and the thread
 * resumes at the handler. A call that a signal interrupted returns one of
 * Linux's internal restart codes (ERESTARTSYS and the others); delivery
 * turns it into EINTR or a restart call by call, as Linux does. A handler
 * returns through rt_sigreturn: its sa_restorer, or ao_sigreturn_tramp
 * (entry.S), the loader's stand-in for the vDSO's __kernel_rt_sigreturn:
 * glibc sets no SA_RESTORER on arm64 and relies on the vDSO, which the
 * loader does not give.
 *
 * A thread that makes no system call (a busy loop) gets its signal
 * asynchronously, by "trap injection" (its section below): its next
 * instruction becomes a branch into the loader while every other thread of
 * its memory is held, and goes back once it is in. Every register comes
 * back exact. It is on by default on the PC and behind a setting on the
 * console (inject_setting).
 *
 * Job control: a stop signal stops the whole process (threads in the
 * loader park, threads in their own code are held by the platform) until
 * SIGCONT; its parent learns of both (SIGCHLD, wait4, waitid). The
 * terminals (tty_tcp.c's console, from TCP and from the screen's VT 1;
 * pty.c; the PC's own, kplat_host.c) signal their foreground group
 * (Ctrl-C, Ctrl-\, Ctrl-Z, a new size, a hangup) and stop a background
 * reader or writer (k_tty_job_check).
 *
 * The signal service thread does what no guest thread's call does: it
 * fires the timers (ITIMER_REAL, ITIMER_VIRTUAL and ITIMER_PROF, and
 * timer_create's) and injects.
 *
 * What no handler can ever see: a signal raised by a real hardware fault
 * (a bad access, an undefined instruction). On the console any fault ends
 * the game. brk, hlt, hvc and smc are patched (image.c) and do reach one.
 */
#include "kernel.h"
#include "syscalls.h"
#include "backend.h"
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- settings ------------------------------------------------------------
 * The choices design:signals leaves to the user, each in one place. */

/* How long a thread running its own code may keep a signal waiting before
 * its code is interrupted (trap injection): it may well make a call by
 * itself meanwhile, which costs nothing. Longer: fewer injections, a slower
 * Ctrl-C of a busy loop. */
#define ASYNC_GRACE_NS 2000000ULL

/* The wait status of a process ended by a signal whose default action
 * dumps core (SIGQUIT, SIGSEGV, SIGABRT...): no core file is ever written,
 * so no 0x80 "core dumped" flag, as Linux gives with RLIMIT_CORE 0. Set
 * 0x80 to have it anyway. */
#define CORE_FLAG 0

/* pid 1 and a signal it has no handler for: Linux's init ignores the ones
 * processes send it. Here the terminal's own (Ctrl-C, Ctrl-\) still end it,
 * so that a program started as init= can be stopped from the keyboard; 0
 * follows Linux exactly. */
#define INIT_TAKES_TERMINAL_SIGNALS 1

#undef BIT
#define BIT(s) (1ULL << ((s) - 1))
#define KILLSTOP (BIT(LX_SIGKILL) | BIT(LX_SIGSTOP))
/* The ones Linux takes first: a fault's, which its handler must see before
 * anything else. */
#define SYNC_MASK \
    (BIT(LX_SIGSEGV) | BIT(LX_SIGBUS) | BIT(LX_SIGILL) | BIT(LX_SIGTRAP) | BIT(LX_SIGFPE) | BIT(LX_SIGSYS))
#define STOP_MASK (BIT(LX_SIGSTOP) | BIT(LX_SIGTSTP) | BIT(LX_SIGTTIN) | BIT(LX_SIGTTOU))
#define MAX_QUEUED 4096                 /* RLIMIT_SIGPENDING */
#define INJECT_WATCH_NS 50000000ULL     /* an injected thread not in by then is looked at */
#define INJECT_GIVE_UP_NS 1000000000ULL /* ...and given up on after this */
#define B_RANGE (128ULL << 20)          /* a branch's reach */
/* siginfo._pad, which Linux leaves zero: the kernel's own mark on a signal
 * from a terminal (k_signal_pgrp), cleared before a program sees it. */
#define FROM_TERMINAL 0x7474

typedef struct ksigq {
    struct ksigq *next;
    lx_siginfo info;
} ksigq;

enum { ACT_TERM, ACT_CORE, ACT_IGN, ACT_STOP, ACT_CONT };

static int default_action(int sig)
{
    switch (sig) {
    case LX_SIGCHLD: case LX_SIGURG: case LX_SIGWINCH: return ACT_IGN;
    case LX_SIGCONT: return ACT_CONT;
    case LX_SIGSTOP: case LX_SIGTSTP: case LX_SIGTTIN: case LX_SIGTTOU: return ACT_STOP;
    case LX_SIGQUIT: case LX_SIGILL: case LX_SIGTRAP: case LX_SIGABRT: case LX_SIGBUS: case LX_SIGFPE:
    case LX_SIGSEGV: case LX_SIGXCPU: case LX_SIGXFSZ: case LX_SIGSYS: return ACT_CORE;
    }
    return ACT_TERM;
}

static kcond_t g_sig_cv;        /* sigsuspend, sigtimedwait, signalfd, job-control parking */
static kcond_t g_svc_cv;        /* the signal service thread's sleep */
static int g_ready;
static int g_inject;            /* asynchronous delivery is on (inject_setting) */
static int g_debug;             /* AO_SIGDEBUG: what injection does, in the log */

static int is_live(const ao_thread *th)
{
    for (const ao_thread *o = k_live; o; o = o->live_next)
        if (o == th)
            return 1;
    return 0;
}

/* The memory th's code runs in: its process's, or what it was left running
 * when its process called execve or ended (k_retire_mm). */
static mm *runs_in(const ao_thread *th)
{
    return th->old_mm ? (mm *)th->old_mm : th->task ? th->task->mm : NULL;
}

/* ---- queues -------------------------------------------------------------- */

static void q_push(ksigq **head, const lx_siginfo *info)
{
    ksigq *e = malloc(sizeof(*e));
    if (!e)
        return;   /* the pending bit says it is there: it is taken with a bare siginfo */
    e->info = *info;
    e->next = NULL;
    while (*head)
        head = &(*head)->next;
    *head = e;
}

/* Takes the first entry for sig off *head: 1 if there was one. *more: another
 * entry for sig stays. */
static int q_take(ksigq **head, int sig, lx_siginfo *out, int *more)
{
    *more = 0;
    int got = 0;
    for (ksigq **pp = head; *pp;) {
        ksigq *e = *pp;
        if (e->info.si_signo != sig) {
            pp = &e->next;
            continue;
        }
        if (got) {
            *more = 1;
            break;
        }
        *out = e->info;
        *pp = e->next;
        free(e);
        got = 1;
    }
    return got;
}

/* Drops the entries of the signals in mask; t's count goes down with them. */
static void q_drop(ksigq **head, uint64_t mask, task *t)
{
    for (ksigq **pp = head; *pp;) {
        ksigq *e = *pp;
        if (mask & BIT(e->info.si_signo)) {
            *pp = e->next;
            free(e);
            if (t && t->nqueued)
                t->nqueued--;
        } else {
            pp = &e->next;
        }
    }
}

static void q_free(ksigq **head, task *t) { q_drop(head, ~0ULL, t); }

/* What mask holds is no longer pending anywhere in t. */
static void drop_everywhere(task *t, uint64_t mask)
{
    t->sigpending &= ~mask;
    q_drop(&t->sigq, mask, t);
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t) {
            o->sig_pending &= ~mask;
            q_drop(&o->sig_queue, mask, t);
        }
}

static void retarget(ao_thread *th, uint64_t which);

void k_signal_thread_free(ao_thread *th)
{
    q_free(&th->sig_queue, th->task);
    th->sig_pending = 0;
    /* The process-directed signals it may have been woken for go to
     * another of its threads (Linux's retarget_shared_pending at exit). */
    retarget(th, ~th->sigmask);
}

void k_signal_discard(task *t, int sig)
{
    drop_everywhere(t, BIT(sig));
}

/* ---- the threads that take a signal ------------------------------------------ */

static int wants(const ao_thread *th, int sig) { return !(th->sigmask & BIT(sig)); }

/* Blocked as Linux's sig_ignored and complete_signal see it: in the mask,
 * or in the set rt_sigtimedwait waits for (its real_blocked). The waiter
 * unblocks that set so that its signals choose it and wake it (wants), but
 * such a signal is still never dropped as ignored, and never takes the
 * fast paths that end or stop the whole process: it is queued, for the
 * waiter to take. */
static int blocks(const ao_thread *th, int sig) { return !wants(th, sig) || (th->sigwait_set & BIT(sig)); }

/* Running its own code: not in a call, not on its way in or out. */
static int in_own_code(const ao_thread *th)
{
    return !__atomic_load_n(&th->in_kernel, __ATOMIC_SEQ_CST) && !th->waiting_on && !th->in_call &&
           !__atomic_load_n(&th->in_driver, __ATOMIC_SEQ_CST);
}

/* The process's main thread (its tid is the pid), if it is live. */
static ao_thread *leader(task *t)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && o->tid == t->pid && !o->exiting)
            return o;
    return NULL;
}

/* Does every thread of t block sig (blocks)? */
static int all_block(task *t, int sig)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && !o->exiting && !blocks(o, sig))
            return 0;
    return 1;
}

/* The thread Linux's complete_signal looks at for a process-directed sig:
 * the main thread if it does not block sig, else another that does not.
 * NULL: every thread blocks it. */
static ao_thread *first_taker(task *t, int sig)
{
    ao_thread *l = leader(t);
    if (l && wants(l, sig))
        return l;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && !o->exiting && wants(o, sig))
            return o;
    return NULL;
}

void k_sig_wake(ao_thread *th)
{
    if (th->waiting_on)
        kcond_broadcast((kcond_t *)th->waiting_on);
    if (th->futex_addr)
        k_futex_wake((uint32_t *)(uintptr_t)th->futex_addr, 1 << 30);   /* (the others wait again: proc.c) */
    k_poll_wake();
}

static void svc_kick(void)
{
    if (g_ready)
        kcond_broadcast(&g_svc_cv);
}

/* th is to take a signal: woken if it waits; given a moment to come to the
 * loader by itself if it runs its own code, then interrupted. */
static void notify(ao_thread *th)
{
    if (in_own_code(th)) {
        if (!th->async_due)
            th->async_due = k_now_ns() + ASYNC_GRACE_NS;
        svc_kick();
    } else {
        k_sig_wake(th);
    }
}

/* complete_signal: the thread of t that takes a process-directed sig. The
 * sender if it is t's and does not block it (it takes it as its call
 * ends), else one in rt_sigtimedwait for it, else one that waits (woken
 * at once), else one that runs its own code; never skip. */
static void complete_but(task *t, int sig, ao_thread *sender, ao_thread *skip)
{
    if (sender && sender->task == t && wants(sender, sig))
        return;
    ao_thread *pick = NULL;
    for (ao_thread *o = k_live; o && !pick; o = o->live_next)
        if (o->task == t && o != skip && !o->exiting && (o->sigwait_set & BIT(sig)))
            pick = o;
    for (ao_thread *o = k_live; o && !pick; o = o->live_next)
        if (o->task == t && o != skip && !o->exiting && wants(o, sig) && !in_own_code(o))
            pick = o;
    for (ao_thread *o = k_live; o && !pick; o = o->live_next)
        if (o->task == t && o != skip && !o->exiting && wants(o, sig))
            pick = o;
    if (pick)
        notify(pick);
}

static void complete(task *t, int sig, ao_thread *sender) { complete_but(t, sig, sender, NULL); }

/* th no longer takes the process-directed signals in which (it blocks them
 * now, or it ends): the ones pending go to another thread that does. */
static void retarget(ao_thread *th, uint64_t which)
{
    task *t = th->task;
    if (!t || t->state != TASK_RUNNING)
        return;
    uint64_t pend = t->sigpending & which & ~BIT(LX_SIGKILL);
    while (pend) {
        int sig = __builtin_ctzll(pend) + 1;
        pend &= pend - 1;
        complete_but(t, sig, NULL, th);
    }
}

void k_signal_blocked(ao_thread *th, uint64_t newly) { retarget(th, newly); }

/* ---- job control ------------------------------------------------------------
 * A stop stops the whole process: its threads in the loader park where
 * they are (k_jc_park: at the end of a call, and in any wait, so that a
 * stopped reader takes no input meant for the foreground), and its threads
 * in their own code are held by the platform (the console pauses them:
 * jc_paused; the PC's hold signal parks them). */

/* Linux's will_become_orphaned_pgrp, without its exception for children of
 * init: here the console's login shell is pid 1, and its jobs' groups
 * would all count as orphaned (no Ctrl-Z at all). A group is orphaned when
 * none of its members has a parent in another group of the same session. */
int k_pgrp_orphaned(int pgrp)
{
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING || t->pgid != pgrp)
            continue;
        task *p = t->parent;
        if (p && p->state == TASK_RUNNING && p->pgid != pgrp && p->sid == t->sid)
            return 0;
    }
    return 1;
}

static int pgrp_has_stopped(int pgrp)
{
    for (task *t = k_tasks; t; t = t->next)
        if (t->state == TASK_RUNNING && t->pgid == pgrp && t->jc_stopped)
            return 1;
    return 0;
}

/* c stopped, went on, or ended: its parent hears of it (SIGCHLD, unless it
 * asked not to for stops: SA_NOCLDSTOP), and its waits look again. */
void k_signal_child(task *c, int code, int status)
{
    task *p = c->parent;
    if (!p || p->state != TASK_RUNNING)
        return;
    int quiet = (code == LX_CLD_STOPPED || code == LX_CLD_CONTINUED) && (p->sigact[LX_SIGCHLD].flags & LX_SA_NOCLDSTOP);
    if (!quiet) {
        lx_siginfo si;
        memset(&si, 0, sizeof(si));
        si.si_signo = LX_SIGCHLD;
        si.si_code = code;
        si.u.chld.pid = c->pid;
        si.u.chld.uid = c->cred.uid;
        si.u.chld.status = status;
        k_send_signal(NULL, p, NULL, LX_SIGCHLD, &si);
    }
    kcond_broadcast(&p->wait_cv);
}

static void group_stop(task *t, int sig)
{
    if (t->jc_stopped)
        return;
    t->jc_stopped = 1;
    t->jc_sig = sig;
    t->jc_report = 1;
    for (ao_thread *o = k_live; o; o = o->live_next) {
        if (o->task != t || o->exiting)
            continue;
        if (in_own_code(o)) {
            if (kplat_hold(o) == 1)
                o->jc_paused = 1;   /* the console paused it: k_jc_unhold lets it go */
        } else {
            k_sig_wake(o);
        }
    }
    k_signal_child(t, LX_CLD_STOPPED, sig);
}

static void group_continue(task *t)
{
    if (!t->jc_stopped)
        return;
    t->jc_stopped = 0;
    t->jc_report = 2;
    kcond_broadcast(&g_sig_cv);
    k_jc_unhold(t);
    k_signal_child(t, LX_CLD_CONTINUED, LX_SIGCONT);
}

void k_jc_park(ao_thread *th)
{
    if (th->jc_parking)
        return;
    th->jc_parking = 1;
    while (th->task && th->task->jc_stopped && !k_should_die(th->task) && !k_frozen && !th->old_mm)
        kcond_wait(&g_sig_cv, 200000000);
    th->jc_parking = 0;
}

/* ---- generation --------------------------------------------------------------- */

/* May the process th runs signal target? Its own process, root
 * (CAP_KILL), a real or effective uid equal to the target's real or saved
 * one, or SIGCONT within the session, as on Linux. The kernel's own
 * signals (th NULL) always may. */
static int may_signal(ao_thread *th, task *target, int sig)
{
    if (!th || th->task == target)
        return 1;
    const kcred *c = &th->task->cred, *tc = &target->cred;
    if (c->euid == 0 || c->euid == tc->suid || c->euid == tc->uid || c->uid == tc->suid || c->uid == tc->uid)
        return 1;
    return sig == LX_SIGCONT && th->task->sid == target->sid;
}

/* Ignored as it stands: SIG_IGN, or SIG_DFL with an action of ignore. */
static int ignored(task *t, int sig)
{
    uint64_t h = t->sigact[sig].handler;
    int act = default_action(sig);
    return h == LX_SIG_IGN || (h == LX_SIG_DFL && (act == ACT_IGN || act == ACT_CONT));
}

/* Linux's SIGNAL_UNKILLABLE for pid 1: a signal it has no handler for (and
 * does not block) is dropped, but the loader's own SIGKILL (the quit) and,
 * by the setting above, the terminal's signals that end a process. A
 * signal forced on it with no handler (a trap, Syscall User Dispatch's
 * SIGSYS: force_sig) clears the rule for good, as Linux's
 * force_sig_info_to_task does: pid 1 ends like any process, and does not
 * run on past its trap. */
static int init_drops(task *t, ao_thread *th, int sig, const lx_siginfo *si, int blocked)
{
    if (t->pid != 1 || t->init_killable || t->sigact[sig].handler != LX_SIG_DFL || blocked)
        return 0;
    if (!th && sig == LX_SIGKILL)
        return 0;
    int act = default_action(sig);
    if (INIT_TAKES_TERMINAL_SIGNALS && si->_pad == FROM_TERMINAL && (act == ACT_TERM || act == ACT_CORE))
        return 0;
    return 1;
}

/* A fatal signal: the whole process goes, as with SIGKILL (Linux's fast
 * path for a fatal signal that nobody blocks or handles). Its threads wake
 * wherever they wait, and the ones running their own code are interrupted. */
static void make_fatal(task *t, int sig)
{
    t->sigpending |= BIT(LX_SIGKILL);
    t->exit_status = sig | (default_action(sig) == ACT_CORE ? CORE_FLAG : 0);
    if (t->jc_stopped) {
        t->jc_stopped = 0;
        k_jc_unhold(t);
    }
    kcond_broadcast(&g_sig_cv);
    kcond_broadcast(&t->wait_cv);
    k_fork_wake();
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && !o->exiting)
            notify(o);
    k_poll_wake();
}

long k_send_signal(ao_thread *th, task *target, ao_thread *to, int sig, const lx_siginfo *info)
{
    if (sig < 0 || sig > LX_NSIG)
        return -LX_EINVAL;
    if (!target || target->state == TASK_DEAD)
        return -LX_ESRCH;
    if (!may_signal(th, target, sig))
        return -LX_EPERM;
    if (sig == 0 || target->state != TASK_RUNNING)
        return 0;   /* (a zombie still has its pid: kill succeeds, and does nothing) */
    lx_siginfo si;
    if (info) {
        si = *info;
    } else {
        memset(&si, 0, sizeof(si));
        si.si_code = to && th ? LX_SI_TKILL : th ? LX_SI_USER : LX_SI_KERNEL;
        if (th) {
            si.u.kill.pid = th->task->pid;
            si.u.kill.uid = th->task->cred.uid;
        }
    }
    si.si_signo = sig;
    /* Blocked as Linux's sig_ignored sees it: by the target thread, or for a
     * process by its main thread (or by every thread, without one); a set
     * rt_sigtimedwait waits for counts as blocked (blocks). */
    int blocked;
    if (to) {
        blocked = blocks(to, sig);
    } else {
        ao_thread *l = leader(target);
        blocked = l ? blocks(l, sig) : all_block(target, sig);
    }
    if (init_drops(target, th, sig, &si, blocked))
        return 0;
    if (sig == LX_SIGKILL) {
        make_fatal(target, LX_SIGKILL);
        return 0;
    }
    /* SIGCONT goes on at once and drops the pending stops; a stop drops a
     * pending SIGCONT (prepare_signal). */
    if (sig == LX_SIGCONT) {
        drop_everywhere(target, STOP_MASK);
        group_continue(target);
    } else if (STOP_MASK & BIT(sig)) {
        drop_everywhere(target, BIT(LX_SIGCONT));
    }
    if (ignored(target, sig) && !blocked)
        return 0;
    /* The fast paths below are for a thread that takes the signal with
     * its default action; one in rt_sigtimedwait for it takes it from the
     * queue instead (complete_signal's real_blocked test). */
    ao_thread *taker = to ? (wants(to, sig) ? to : NULL) : first_taker(target, sig);
    if (target->sigact[sig].handler == LX_SIG_DFL && taker && !(taker->sigwait_set & BIT(sig))) {
        int act = default_action(sig);
        if (act == ACT_STOP) {
            /* A terminal's stop for an orphaned group is dropped, so that
             * no process stops with nobody left to continue it. A fork
             * child runs on its parent's thread until execve, and would
             * stop the parent with it: its stop waits for its execve. */
            if (sig != LX_SIGSTOP && k_pgrp_orphaned(target->pgid))
                return 0;
            if (!target->fork_parent) {
                group_stop(target, sig);
                return 0;
            }
        } else if (act == ACT_TERM || act == ACT_CORE) {
            make_fatal(target, sig);
            return 0;
        }
    }
    uint64_t *set = to ? &to->sig_pending : &target->sigpending;
    ksigq **q = to ? &to->sig_queue : &target->sigq;
    if (sig < LX_SIGRTMIN && (*set & BIT(sig)))
        return 0;   /* a standard signal is pending once */
    if (sig >= LX_SIGRTMIN && target->nqueued >= MAX_QUEUED)
        return -LX_EAGAIN;
    q_push(q, &si);
    target->nqueued++;
    *set |= BIT(sig);
    if (to)
        notify(to);
    else
        complete(target, sig, th);
    /* sigtimedwait and signalfd readers (who block it) look again, and
     * so do polls of a signalfd. */
    kcond_broadcast(&g_sig_cv);
    kcond_broadcast(&target->wait_cv);
    k_poll_wake();
    return 0;
}

void k_raise(task *target, int sig)
{
    ao_thread *th = k_current();
    lx_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_signo = sig;
    si.si_code = LX_SI_USER;   /* as Linux's send_sig(sig, current, 0) gives it */
    if (th && th->task) {
        si.u.kill.pid = th->task->pid;
        si.u.kill.uid = th->task->cred.uid;
    }
    k_send_signal(NULL, target, th && th->task == target ? th : NULL, sig, &si);
}

/* The terminal's signals (proc.c's k_signal_pgrp calls this): SI_KERNEL,
 * with the kernel's mark that pid 1's rule looks for. */
long k_signal_from_terminal(task *t, int sig)
{
    lx_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_signo = sig;
    si.si_code = LX_SI_KERNEL;
    si._pad = FROM_TERMINAL;
    return k_send_signal(NULL, t, NULL, sig, &si);
}

/* Linux's force_sig (force_sig_info_to_task): a signal the thread's own
 * instruction raised cannot be blocked or ignored away: a blocked or
 * ignored one becomes unblocked and SIG_DFL first (a blocked handler is
 * not run: the process ends, as it would loop on its trap otherwise). With
 * no handler to run it ends the process, pid 1 too (init_drops). */
static void force_sig(ao_thread *th, int sig, lx_siginfo *si)
{
    task *t = th->task;
    lx_sigaction *ka = &t->sigact[sig];
    if (ka->handler == LX_SIG_IGN || (th->sigmask & BIT(sig))) {
        th->sigmask &= ~BIT(sig);
        ka->handler = LX_SIG_DFL;
    }
    if (ka->handler == LX_SIG_DFL)
        t->init_killable = 1;
    si->si_signo = sig;
    k_send_signal(NULL, t, th, sig, si);
}

/* What th would take now: not blocked, and not a stop deferred for a fork
 * child (its stops wait for its execve). */
static uint64_t deliverable(ao_thread *th)
{
    task *t = th->task;
    uint64_t avail = (th->sig_pending | t->sigpending) & ~th->sigmask & ~BIT(LX_SIGKILL);
    if (t->fork_parent)
        avail &= ~STOP_MASK;
    return avail;
}

int k_signal_interrupts(ao_thread *th)
{
    task *t = th ? th->task : NULL;
    if (!t)
        return 0;
    return k_should_die(t) || deliverable(th) != 0;
}

/* ---- delivery -------------------------------------------------------------------- */

typedef struct ksigtimer ksigtimer;
static void timer_taken(task *t, lx_siginfo *info);

/* Takes a signal in allowed off th's queues (its own first, then its
 * process's; the fault signals first, then the lowest number): its number,
 * or 0. */
static int dequeue(ao_thread *th, uint64_t allowed, lx_siginfo *out)
{
    task *t = th->task;
    for (int pass = 0; pass < 2; pass++) {
        uint64_t *set = pass ? &t->sigpending : &th->sig_pending;
        ksigq **q = pass ? &t->sigq : &th->sig_queue;
        uint64_t avail = *set & allowed & ~BIT(LX_SIGKILL);
        if (!avail)
            continue;
        uint64_t pick = (avail & SYNC_MASK) ? (avail & SYNC_MASK) : avail;
        int sig = __builtin_ctzll(pick) + 1;
        int more = 0;
        if (q_take(q, sig, out, &more)) {
            if (t->nqueued)
                t->nqueued--;
        } else {
            memset(out, 0, sizeof(*out));
            out->si_signo = sig;
        }
        if (!more)
            *set &= ~BIT(sig);
        if (out->si_code == LX_SI_TIMER)
            timer_taken(t, out);
        return sig;
    }
    return 0;
}

/* The alternate stack, as Linux's on_sig_stack, sas_ss_flags and sigsp have
 * it. With SS_AUTODISARM a thread is never on it: the next signal starts at
 * its top again. */
static int on_altstack(const ao_thread *th, uint64_t sp)
{
    if (th->ss_flags & LX_SS_AUTODISARM)
        return 0;
    return th->ss_size && sp > th->ss_sp && sp - th->ss_sp <= th->ss_size;
}

static uint32_t sas_flags(const ao_thread *th, uint64_t sp)
{
    if (!th->ss_size)
        return LX_SS_DISABLE;
    return on_altstack(th, sp) ? LX_SS_ONSTACK : 0;
}

/* The flags as set (what uc_stack says), SS_DISABLE before any. */
static uint32_t ss_flags_set(const ao_thread *th)
{
    return th->ss_size || th->ss_flags ? th->ss_flags : LX_SS_DISABLE;
}

static void altstack_reset(ao_thread *th)
{
    th->ss_sp = th->ss_size = 0;
    th->ss_flags = LX_SS_DISABLE;
}

/* Builds the frame for sig's handler ka on th's stack and points th at the
 * handler: Linux's arm64 setup_rt_frame. -1 when the stack cannot take it
 * (the process then gets SIGSEGV). */
static int setup_frame(ao_thread *th, int sig, const lx_siginfo *info, lx_sigaction *ka)
{
    uint64_t sp = th->regs.sp;
    if ((ka->flags & LX_SA_ONSTACK) && !sas_flags(th, sp))
        sp = th->ss_sp + th->ss_size;
    uint64_t top = sp;
    uint64_t next = (sp - 16) & ~15ULL;   /* the frame record {x29, x30} */
    uint64_t frame = next - sizeof(lx_rt_sigframe);
    if (frame > top || mm_check(th->task->mm, frame, top - frame, 1))
        return -1;
    /* (k_lock is held from here to the copy: one buffer does) */
    static lx_rt_sigframe f;
    memset(&f, 0, sizeof(f));
    f.info = *info;
    f.info._pad = 0;
    f.uc.uc_stack.ss_sp = th->ss_sp;
    f.uc.uc_stack.ss_size = th->ss_size;
    f.uc.uc_stack.ss_flags = (int32_t)ss_flags_set(th);
    f.uc.uc_sigmask = th->restore_sigmask ? th->saved_sigmask : th->sigmask;
    lx_sigcontext *mc = &f.uc.uc_mcontext;
    memcpy(mc->regs, th->regs.x, sizeof(mc->regs));
    mc->sp = th->regs.sp;
    mc->pc = th->regs.pc;
    mc->pstate = th->regs.nzcv & 0xf0000000ULL;
    lx_fpsimd_context *fp = (lx_fpsimd_context *)mc->reserved;
    fp->head.magic = LX_FPSIMD_MAGIC;
    fp->head.size = sizeof(*fp);
    fp->fpsr = (uint32_t)th->regs.fpsr;
    fp->fpcr = (uint32_t)th->regs.fpcr;
    memcpy(fp->vregs, th->regs.v, sizeof(fp->vregs));
    /* (the end marker after it: zero, from the memset) */
    uint64_t rec[2] = {th->regs.x[29], th->regs.x[30]};
    if (copy_to_user(frame, &f, sizeof(f)) || copy_to_user(next, rec, sizeof(rec)))
        return -1;
    /* Linux sets x1 and x2 with or without SA_SIGINFO. */
    th->regs.x[0] = (uint64_t)sig;
    th->regs.x[1] = frame + __builtin_offsetof(lx_rt_sigframe, info);
    th->regs.x[2] = frame + __builtin_offsetof(lx_rt_sigframe, uc);
    th->regs.sp = frame;
    th->regs.x[29] = next;
    th->regs.x[30] = (ka->flags & LX_SA_RESTORER) && ka->restorer ? ka->restorer
                                                                 : (uint64_t)(uintptr_t)&ao_sigreturn_tramp;
    th->regs.pc = ka->handler;
    th->resume_kind = AO_RESUME_JUMP;   /* (x16 and x17 are scratch at a function's entry) */
    /* signal_delivered: the handler's mask, SA_RESETHAND, SS_AUTODISARM */
    th->sigmask |= ka->mask;
    if (!(ka->flags & LX_SA_NODEFER))
        th->sigmask |= BIT(sig);
    th->sigmask &= ~KILLSTOP;
    th->restore_sigmask = 0;
    if (ka->flags & LX_SA_RESETHAND)
        ka->handler = LX_SIG_DFL;   /* (only the handler: sigaction still reads the flags back, as on Linux) */
    if (th->ss_flags & LX_SS_AUTODISARM)
        altstack_reset(th);
    return 0;
}

static int is_restart(long r)
{
    return r == -LX_ERESTARTSYS || r == -LX_ERESTARTNOINTR || r == -LX_ERESTARTNOHAND || r == -LX_ERESTART_RESTARTBLOCK;
}

/* ERESTART_RESTARTBLOCK's call goes on to the same end when no handler
 * runs (th->restart_kind says which: the sleeps, futex), and a handler
 * makes it EINTR, with nanosleep's rem filled in. */
static void restart_block_eintr(ao_thread *th)
{
    if (th->restart_kind == K_RESTART_SLEEP && th->restart_rem) {
        uint64_t now = k_now_ns();
        uint64_t left = th->restart_deadline > now ? th->restart_deadline - now : 0;
        lx_timespec ts = {(int64_t)(left / 1000000000ULL), (int64_t)(left % 1000000000ULL)};
        copy_to_user(th->restart_rem, &ts, sizeof(ts));
    }
    th->restart_kind = K_RESTART_NONE;
}

/* The process is to end: k_check_fatal ends it. 1 when this thread went
 * back to a fork parent meanwhile (it is the parent's again). */
static int end_now(ao_thread *th)
{
    task *was = th->task;
    k_check_fatal(th);
    return th->task != was;
}

int k_signal_deliver(ao_thread *th, int syscall, long r)
{
    /* Its process ended or ran execve while it was in its call: nothing to
     * deliver or restart (ao_dispatch ends the thread). */
    if (!th->task || th->task->state != TASK_RUNNING || th->old_mm)
        return 0;
    int restart = syscall && is_restart(r);
    /* The mask of sigsuspend, ppoll and the others is the old one again,
     * unless the call was interrupted: then it stays for the handler, whose
     * frame keeps the old one (restore_saved_sigmask_unless). */
    if (th->restore_sigmask && !(syscall && th->sigmask_keep && r == th->sigmask_keep)) {
        th->sigmask = th->saved_sigmask;
        th->restore_sigmask = 0;
    }
    int delivered = 0;
    for (;;) {
        task *t = th->task;
        k_jc_park(th);
        if (k_should_die(t)) {
            if (end_now(th))
                return 0;
            break;
        }
        if (!deliverable(th))
            break;
        lx_siginfo info;
        int sig = dequeue(th, ~th->sigmask & ~(t->fork_parent ? STOP_MASK : 0), &info);
        if (!sig)
            break;
        int from_terminal = info._pad == FROM_TERMINAL;
        info._pad = 0;
        lx_sigaction *ka = &t->sigact[sig];
        if (ka->handler == LX_SIG_IGN)
            continue;
        if (ka->handler == LX_SIG_DFL) {
            int act = default_action(sig);
            if (act == ACT_IGN || act == ACT_CONT)
                continue;
            /* pid 1: generation dropped what it could; this one was
             * blocked when it came. */
            if (t->pid == 1 && !t->init_killable &&
                (act == ACT_STOP || !(INIT_TAKES_TERMINAL_SIGNALS && from_terminal)))
                continue;
            if (act == ACT_STOP) {
                if (sig != LX_SIGSTOP && k_pgrp_orphaned(t->pgid))
                    continue;
                group_stop(t, sig);
                continue;   /* it parks at the top of the loop */
            }
            t->exit_status = sig | (act == ACT_CORE ? CORE_FLAG : 0);
            t->sigpending |= BIT(LX_SIGKILL);
            if (end_now(th))
                return 0;
            break;
        }
        if (restart) {
            /* arm64's do_signal, as a handler is about to run */
            if (r == -LX_ERESTARTNOHAND || r == -LX_ERESTART_RESTARTBLOCK ||
                (r == -LX_ERESTARTSYS && !(ka->flags & LX_SA_RESTART))) {
                if (r == -LX_ERESTART_RESTARTBLOCK)
                    restart_block_eintr(th);
                th->regs.x[0] = (uint64_t)-LX_EINTR;
            } else {
                th->regs.x[0] = th->orig_x0;
                th->regs.pc -= 4;   /* the svc again, once the handler has returned */
            }
            restart = 0;
        }
        if (th->sig_redo) {
            /* rt_sigreturn put the thread back on an svc whose call is to
             * be made again (an SA_RESTART handler's return: choose_resume),
             * and a signal its handler blocked, or another of the same,
             * is to be taken first. On Linux the restored pc is the svc
             * itself: this handler's frame keeps it, with the restored x0,
             * and the call is made once the handler has returned (its
             * rt_sigreturn finds the svc again). Not now, with the
             * handler's registers in place of the call's. */
            th->sig_redo = 0;
            th->regs.pc -= 4;
        }
        if (setup_frame(th, sig, &info, ka)) {
            klog("pid %d (%s): no room on its stack for a frame for signal %d: SIGSEGV", t->pid, t->comm, sig);
            t->exit_status = LX_SIGSEGV | CORE_FLAG;
            t->sigpending |= BIT(LX_SIGKILL);
            if (end_now(th))
                return 0;
            break;
        }
        delivered = 1;
    }
    if (th->task && th->restore_sigmask && !delivered) {
        th->sigmask = th->saved_sigmask;
        th->restore_sigmask = 0;
    }
    if (restart) {
        /* No handler ran: the call goes on, in the loader, from where it
         * was (ERESTART_RESTARTBLOCK: to the same end, restart_kind). */
        th->regs.x[0] = th->orig_x0;
        return 1;
    }
    return 0;
}

/* ---- rt_sigreturn ------------------------------------------------------------------ */

static long bad_frame(ao_thread *th, const char *why)
{
    task *t = th->task;
    klog("pid %d (%s): rt_sigreturn: %s: SIGSEGV", t->pid, t->comm, why);
    t->exit_status = LX_SIGSEGV | CORE_FLAG;
    t->sigpending |= BIT(LX_SIGKILL);
    return 0;
}

static int slot_for(ao_image *img, uint64_t pc, uint64_t *slot);
static void code_lost(mm *m, ao_thread *self);

/* Where the restored pc is, and how to go there with every register. */
static void choose_resume(ao_thread *th, int *redo)
{
    uint64_t pc = th->regs.pc;
    task *t = th->task;
    ao_image *img = t->mm ? mm_image_at(t->mm, pc) : NULL;
    *redo = 0;
    if (img) {
        /* After an svc (the common case: the handler interrupted a call):
         * that call's stub epilogue, which restores x16, x17 and x30 too. */
        const ao_site *s = ao_image_site_by_return(img, pc);
        if (s) {
            th->resume_kind = AO_RESUME_STUB;
            th->resume_stub = s->stub + AO_STUB_EPILOGUE;
            return;
        }
        /* An svc itself (a restart after an SA_RESTART handler): the call
         * runs again at once, in the loader, with the restored registers. */
        s = ao_image_site_at(img, pc);
        if (s && s->kind == AO_SITE_SVC) {
            th->resume_kind = AO_RESUME_STUB;
            th->resume_stub = s->stub + AO_STUB_EPILOGUE;
            th->regs.pc = pc + 4;
            *redo = 1;
            return;
        }
        /* After a trap instruction (a handler stepped over it): its stub's
         * epilogue goes on at the next instruction. */
        s = ao_image_site_at(img, pc - 4);
        if (s && s->kind == AO_SITE_TRAP) {
            th->resume_kind = AO_RESUME_STUB;
            th->resume_stub = s->stub + AO_STUB_EPILOGUE;
            return;
        }
        /* Anywhere else in its code (an asynchronous signal's handler
         * returning, or a handler that moved the pc: Go's preemption,
         * coroutine libraries): an injection slot whose epilogue branches
         * there, written (if none is yet) with the other threads held.
         * Writing one unmaps and maps again a single page of code, which
         * the console's probe has to confirm first: it is asynchronous
         * delivery's to do, and with that off (signal_inject=0, the
         * console's default) the resume is a jump, as below. */
        if (ao_image_is_code(img, pc) && !(pc & 3)) {
            uint64_t slot = 0;
            for (unsigned i = 0; i < img->inj_n && !slot; i++)
                if (img->inj_target[i] == pc)
                    slot = img->inj_slot[i];   /* (one written before: nothing to write) */
            if (!slot && g_inject) {
                uint32_t id = 0;
                if (k_hold_mm(t->mm, th, &id, NULL) == 0) {
                    if (slot_for(img, pc, &slot) == AO_CODE_LOST) {
                        code_lost(t->mm, th);   /* (the hold stays: nothing goes back to that code) */
                        th->resume_kind = AO_RESUME_JUMP;
                        return;   /* (its process ends as this call returns) */
                    }
                    k_hold_release(id);
                }
            } else if (!slot) {
                static int told;
                if (!told) {
                    told = 1;
                    klog("signals: a handler's return to a pc of its own is a jump, x16 and x17 not kept: "
                         "no slot is written while asynchronous delivery is off (reported once)");
                }
            }
            if (slot) {
                th->resume_kind = AO_RESUME_STUB;
                th->resume_stub = slot + AO_STUB_EPILOGUE;
                return;
            }
        }
    }
    /* Elsewhere: a jump, which loses x16 and x17. */
    if (g_debug)
        klog("pid %d: rt_sigreturn to %#llx with a jump (x16 and x17 not kept)", t->pid, (unsigned long long)pc);
    th->resume_kind = AO_RESUME_JUMP;
}

static long sys_rt_sigreturn(ao_thread *th, int *redo)
{
    *redo = 0;
    uint64_t frame = th->regs.sp;
    if (frame & 15)
        return bad_frame(th, "misaligned frame");
    static lx_rt_sigframe f;   /* (k_lock held) */
    if (copy_from_user(&f, frame, sizeof(f)))
        return bad_frame(th, "frame not readable");
    lx_sigcontext *mc = &f.uc.uc_mcontext;
    const lx_fpsimd_context *fp = (const lx_fpsimd_context *)mc->reserved;
    if (fp->head.magic != LX_FPSIMD_MAGIC || fp->head.size != sizeof(*fp))
        return bad_frame(th, "no fpsimd_context");
    th->sigmask = f.uc.uc_sigmask & ~KILLSTOP;
    memcpy(th->regs.x, mc->regs, sizeof(mc->regs));
    th->regs.sp = mc->sp;
    th->regs.pc = mc->pc;
    th->regs.nzcv = mc->pstate & 0xf0000000ULL;
    th->regs.fpsr = fp->fpsr;
    th->regs.fpcr = fp->fpcr;
    memcpy(th->regs.v, fp->vregs, sizeof(th->regs.v));
    /* restore_altstack: what the frame says, as sigaltstack would take it
     * (not while on the altstack; errors ignored) */
    const lx_stack *ss = &f.uc.uc_stack;
    if (!on_altstack(th, th->regs.sp)) {
        uint32_t mode = (uint32_t)ss->ss_flags & ~LX_SS_AUTODISARM;
        if (mode == LX_SS_DISABLE) {
            th->ss_sp = th->ss_size = 0;
            th->ss_flags = (uint32_t)ss->ss_flags;
        } else if ((mode == 0 || mode == LX_SS_ONSTACK) && ss->ss_size >= LX_MINSIGSTKSZ) {
            th->ss_sp = ss->ss_sp;
            th->ss_size = ss->ss_size;
            th->ss_flags = (uint32_t)ss->ss_flags;
        }
    }
    choose_resume(th, redo);
    return (long)th->regs.x[0];
}

/* ---- the calls ------------------------------------------------------------------------- */

static long sys_sigaltstack(ao_thread *th, uint64_t uss, uint64_t uoss)
{
    uint64_t sp = th->regs.sp;
    if (uoss) {
        lx_stack o = {th->ss_sp, (int32_t)(sas_flags(th, sp) | (th->ss_flags & LX_SS_AUTODISARM)), 0, th->ss_size};
        if (copy_to_user(uoss, &o, sizeof(o)))
            return -LX_EFAULT;
    }
    if (uss) {
        lx_stack n;
        if (copy_from_user(&n, uss, sizeof(n)))
            return -LX_EFAULT;
        if (on_altstack(th, sp))
            return -LX_EPERM;
        uint32_t mode = (uint32_t)n.ss_flags & ~LX_SS_AUTODISARM;
        if (mode != 0 && mode != LX_SS_DISABLE && mode != LX_SS_ONSTACK)
            return -LX_EINVAL;
        if (mode == LX_SS_DISABLE) {
            th->ss_sp = th->ss_size = 0;
        } else {
            if (n.ss_size < LX_MINSIGSTKSZ)
                return -LX_ENOMEM;
            th->ss_sp = n.ss_sp;
            th->ss_size = n.ss_size;
        }
        th->ss_flags = (uint32_t)n.ss_flags;
    }
    return 0;
}

static long sys_rt_sigsuspend(ao_thread *th, uint64_t umask, size_t sz)
{
    uint64_t m;
    if (sz != 8)
        return -LX_EINVAL;
    if (copy_from_user(&m, umask, 8))
        return -LX_EFAULT;
    th->saved_sigmask = th->sigmask;
    th->restore_sigmask = 1;
    th->sigmask_keep = -LX_ERESTARTNOHAND;
    th->sigmask = m & ~KILLSTOP;
    while (!k_signal_interrupts(th))
        kcond_wait(&g_sig_cv, 200000000);
    return -LX_ERESTARTNOHAND;
}

long k_sig_wait_mask(ao_thread *th, uint64_t umask, size_t sz, long keep)
{
    if (!umask)
        return 0;
    if (sz != 8)
        return -LX_EINVAL;
    uint64_t m;
    if (copy_from_user(&m, umask, 8))
        return -LX_EFAULT;
    th->saved_sigmask = th->sigmask;
    th->restore_sigmask = 1;
    th->sigmask_keep = (int)keep;
    th->sigmask = m & ~KILLSTOP;
    return 0;
}

/* rt_sigtimedwait: the set is unblocked while it waits, so that its signals
 * choose this thread and wake it, and kept in sigwait_set (Linux's
 * real_blocked), so that generation still counts them as blocked: one
 * whose default is to end, stop or be ignored is queued for this call, not
 * acted on (blocks). */
static long sys_rt_sigtimedwait(ao_thread *th, uint64_t uset, uint64_t uinfo, uint64_t uts, size_t sz)
{
    uint64_t set;
    if (sz != 8)
        return -LX_EINVAL;
    if (copy_from_user(&set, uset, 8))
        return -LX_EFAULT;
    set &= ~KILLSTOP;
    int64_t timeout = -1;
    if (uts) {
        lx_timespec ts;
        if (copy_from_user(&ts, uts, sizeof(ts)))
            return -LX_EFAULT;
        if (ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000 || ts.tv_sec < 0)
            return -LX_EINVAL;
        timeout = ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }
    uint64_t end = timeout >= 0 ? k_now_ns() + (uint64_t)timeout : 0;
    uint64_t real = th->sigmask;
    long r;
    for (;;) {
        lx_siginfo info;
        int sig = dequeue(th, set, &info);
        if (sig) {
            info._pad = 0;
            r = uinfo && copy_to_user(uinfo, &info, sizeof(info)) ? -LX_EFAULT : sig;
            break;
        }
        th->sigmask = real & ~set;
        th->sigwait_set = set;   /* (every way out below clears it) */
        if (k_should_die(th->task) || ((th->sig_pending | th->task->sigpending) & ~real & ~set & ~BIT(LX_SIGKILL))) {
            r = -LX_EINTR;
            break;
        }
        uint64_t now = k_now_ns();
        if (timeout >= 0 && now >= end) {
            r = -LX_EAGAIN;
            break;
        }
        int64_t left = timeout >= 0 ? (int64_t)(end - now) : 200000000;
        kcond_wait(&g_sig_cv, left > 200000000 ? 200000000 : left);
    }
    th->sigmask = real;
    th->sigwait_set = 0;
    return r;
}

/* rt_sigqueueinfo and rt_tgsigqueueinfo (thread): nobody may pass for the
 * kernel (si_code >= 0) or for tkill, unless it aims at itself (Linux
 * compares the caller's own id). */
static long sys_sigqueue(ao_thread *th, int tgid, int tid, int sig, uint64_t uinfo, int thread)
{
    lx_siginfo si;
    if (thread && (tgid <= 0 || tid <= 0))
        return -LX_EINVAL;
    if (copy_from_user(&si, uinfo, sizeof(si)))
        return -LX_EFAULT;
    if ((si.si_code >= 0 || si.si_code == LX_SI_TKILL) && th->tid != (thread ? tid : tgid))
        return -LX_EPERM;
    si._pad = 0;
    task *t = task_by_pid(tgid);
    if (!t)
        return -LX_ESRCH;
    ao_thread *to = NULL;
    if (thread) {
        for (ao_thread *o = k_live; o && !to; o = o->live_next)
            if (o->tid == tid && o->task == t && !o->exiting)
                to = o;
        if (!to)
            return -LX_ESRCH;
    }
    return k_send_signal(th, t, to, sig, &si);
}

/* ---- timers: ITIMER_REAL and timer_create's, fired by the service ---------------------- */

struct ksigtimer {
    struct ksigtimer *next;
    int id, signo, notify, tid, clock;
    uint64_t value;              /* sigev_value */
    uint64_t next_ns, interval;  /* the next expiry (monotonic, or CPU time; 0: disarmed), the interval */
    int queued;                  /* its signal waits in a queue: a new expiry is an overrun */
    int overrun, last_overrun;   /* overruns since then; what timer_getoverrun says */
    int cpu;                     /* on CPU time: its process's, or (cpu_tid) its creator thread's */
    int cpu_tid;
};

static uint64_t clock_now(int clock) { return clock == LX_CLOCK_REALTIME ? k_realtime_ns() : k_now_ns(); }

/* ---- CPU time ------------------------------------------------------------------------------
 * A thread's CPU time is its platform thread's (kplat_thread_cpu_ns: the
 * console's svcGetInfo ThreadTickCount, the PC's per-thread CPU clock); a
 * guest thread is a platform thread of its own from its start. A
 * process's is what its ended threads used (task.cpu_ns) and what its live
 * ones have; a reaped child's, its own and its children's, goes to its
 * parent (task.cpu_children_ns), as on Linux. Nothing is told apart: it
 * all counts as user time, none as system time. A fork child runs on its
 * parent's thread until its execve, and its time there counts as the
 * parent's. When the platform cannot tell (NO_CPU), the CPU clocks run on
 * monotonic time and ITIMER_VIRTUAL and ITIMER_PROF never fire, as before
 * they were measured. */
#define NO_CPU UINT64_MAX
#define CPU_POLL_NS 10000000ULL   /* how often the service looks at the timers that run on CPU time */

/* The platform thread's CPU time, less what fork children used of it. */
static uint64_t own_cpu(ao_thread *th)
{
    uint64_t c = kplat_thread_cpu_ns(th);
    return c == NO_CPU ? NO_CPU : c - th->cpu_lent;
}

/* Is task t a fork child running on th, its parent's thread? */
static int borrows(const task *t, const ao_thread *th) { return t && t->fork_parent && th->tid == t->pid; }

/* The thread's CPU clock (CLOCK_THREAD_CPUTIME_ID): for a fork child on
 * its parent's thread, what it used since its fork. */
static uint64_t thread_cpu(ao_thread *th)
{
    uint64_t c = kplat_thread_cpu_ns(th);
    if (c == NO_CPU)
        return NO_CPU;
    task *t = th->task;
    if (borrows(t, th))
        return c - t->fork_cpu_at - (th->cpu_lent - t->fork_lent_at);
    return c - th->cpu_lent;
}

/* The process whose time th's counts as now: the parent of the fork child
 * that runs on it (until that child ends: k_signal_fork_end). */
static task *cpu_owner(ao_thread *th)
{
    task *t = th->task;
    while (borrows(t, th))
        t = t->fork_parent;
    return t;
}

static uint64_t task_cpu(task *t)
{
    uint64_t sum = t->cpu_ns;
    for (ao_thread *o = k_live; o; o = o->live_next) {
        if (o->exiting)
            continue;
        uint64_t c;
        if (cpu_owner(o) == t)
            c = own_cpu(o);
        else if (o->task == t && borrows(t, o))
            c = thread_cpu(o);   /* (a fork child's: counted for its parent too until it ends) */
        else
            continue;
        if (c == NO_CPU)
            return NO_CPU;
        sum += c;
    }
    return sum;
}

void k_signal_thread_gone(ao_thread *th)
{
    if (th->live && th->task) {
        uint64_t c = own_cpu(th);
        task *t = cpu_owner(th);
        if (c != NO_CPU && t)
            t->cpu_ns += c;
    }
    k_signal_thread_free(th);
}

void k_signal_fork(ao_thread *th, task *c)
{
    uint64_t now = kplat_thread_cpu_ns(th);
    c->fork_cpu_at = now == NO_CPU ? 0 : now;
    c->fork_lent_at = th->cpu_lent;
}

void k_signal_fork_end(ao_thread *th, task *c)
{
    uint64_t used = thread_cpu(th);   /* (th->task is c still) */
    if (used == NO_CPU || th->task != c)
        return;
    c->cpu_ns += used;
    th->cpu_lent += used;
}

void k_signal_reaped(task *parent, task *c)
{
    if (parent)
        parent->cpu_children_ns += c->cpu_ns + c->cpu_children_ns;
}

void k_child_rusage(task *c, lx_rusage *ru)
{
    memset(ru, 0, sizeof(*ru));
    uint64_t ns = c->cpu_ns + c->cpu_children_ns;
    ru->ru_utime.tv_sec = (int64_t)(ns / 1000000000ULL);
    ru->ru_utime.tv_usec = (int64_t)(ns % 1000000000ULL / 1000);
}

void k_task_times(task *t, uint64_t *self_ticks, uint64_t *children_ticks)
{
    uint64_t c = task_cpu(t);
    *self_ticks = c == NO_CPU ? 0 : c / 10000000ULL;
    *children_ticks = t->cpu_children_ns / 10000000ULL;
}

static ao_thread *thread_of(task *t, int tid)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->task == t && o->tid == tid && !o->exiting)
            return o;
    return NULL;
}

/* A CPU clock's time now: CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
 * or Linux's encoding of another one (clock_getcpuclockid,
 * pthread_getcpuclockid: ~pid << 3, 4 for a thread, then PROF 0, VIRT 1 or
 * SCHED 2, all the same here). 0 or -EINVAL. */
static long cpu_clock_now(ao_thread *th, int clk, uint64_t *ns)
{
    task *t = th->task;
    uint64_t v;
    if (clk == LX_CLOCK_PROCESS_CPUTIME_ID) {
        v = task_cpu(t);
    } else if (clk == LX_CLOCK_THREAD_CPUTIME_ID) {
        v = thread_cpu(th);
    } else {
        if ((clk & 3) == 3)
            return -LX_EINVAL;
        int id = ~(clk >> 3);
        if (clk & 4) {   /* a thread of the caller's process */
            ao_thread *o = id ? thread_of(t, id) : th;
            if (!o)
                return -LX_EINVAL;
            v = thread_cpu(o);
        } else {
            task *p = id ? task_by_pid(id) : t;
            if (!p)
                return -LX_EINVAL;
            v = task_cpu(p);
        }
    }
    *ns = v == NO_CPU ? k_now_ns() : v;
    return 0;
}

static long sys_getrusage(ao_thread *th, int who, uint64_t uru)
{
    uint64_t ns;
    if (who == 0)            /* RUSAGE_SELF */
        ns = task_cpu(th->task);
    else if (who == -1)      /* RUSAGE_CHILDREN */
        ns = th->task->cpu_children_ns;
    else if (who == 1)       /* RUSAGE_THREAD */
        ns = thread_cpu(th);
    else
        return -LX_EINVAL;
    lx_rusage ru;
    memset(&ru, 0, sizeof(ru));
    if (ns != NO_CPU) {
        ru.ru_utime.tv_sec = (int64_t)(ns / 1000000000ULL);
        ru.ru_utime.tv_usec = (int64_t)(ns % 1000000000ULL / 1000);
    }
    return copy_to_user(uru, &ru, sizeof(ru)) ? -LX_EFAULT : 0;
}

static long sys_times(ao_thread *th, uint64_t ubuf)
{
    if (ubuf) {
        uint64_t self, children;
        k_task_times(th->task, &self, &children);
        int64_t tms[4] = {(int64_t)self, 0, (int64_t)children, 0};   /* utime, stime, cutime, cstime */
        if (copy_to_user(ubuf, tms, sizeof(tms)))
            return -LX_EFAULT;
    }
    return (long)(k_now_ns() / 10000000ULL);
}

/* What a timer on CPU time measures now: its thread's or its process's. */
static uint64_t timer_cpu(task *t, const ksigtimer *k)
{
    if (!k->cpu_tid)
        return task_cpu(t);
    ao_thread *o = thread_of(t, k->cpu_tid);
    return o ? thread_cpu(o) : NO_CPU;   /* (its thread is gone: it never fires) */
}

/* ITIMER_VIRTUAL and ITIMER_PROF: the process's CPU time reached one, its
 * signal goes (both count the same time here: none is system time). */
static void cpu_itimer_fire(task *t, uint64_t cpu, uint64_t *next, uint64_t interval, int sig)
{
    if (!*next || cpu < *next)
        return;
    if (interval) {
        while (*next <= cpu)
            *next += interval;
    } else {
        *next = 0;
    }
    k_send_signal(NULL, t, NULL, sig, NULL);
}

static uint64_t ts_ns(const lx_timespec *t) { return (uint64_t)t->tv_sec * 1000000000ULL + (uint64_t)t->tv_nsec; }
static lx_timespec ns_ts(uint64_t ns)
{
    return (lx_timespec){(int64_t)(ns / 1000000000ULL), (int64_t)(ns % 1000000000ULL)};
}

static ksigtimer *timer_of(task *t, int id)
{
    for (ksigtimer *k = t->timers; k; k = k->next)
        if (k->id == id)
            return k;
    return NULL;
}

/* A timer's signal was taken: the overruns it gathered go with it. */
static void timer_taken(task *t, lx_siginfo *info)
{
    ksigtimer *k = timer_of(t, info->u.timer.tid);
    if (!k)
        return;
    k->queued = 0;
    k->last_overrun = k->overrun;
    k->overrun = 0;
    info->u.timer.overrun = k->last_overrun;
}

static long sys_setitimer(ao_thread *th, int which, uint64_t unew, uint64_t uold)
{
    task *t = th->task;
    if (which < LX_ITIMER_REAL || which > LX_ITIMER_PROF)
        return -LX_EINVAL;
    lx_itimerval n;
    if (unew) {
        if (copy_from_user(&n, unew, sizeof(n)))
            return -LX_EFAULT;
        if (n.it_value.tv_usec < 0 || n.it_value.tv_usec >= 1000000 || n.it_interval.tv_usec < 0 ||
            n.it_interval.tv_usec >= 1000000 || n.it_value.tv_sec < 0 || n.it_interval.tv_sec < 0)
            return -LX_EINVAL;
    }
    if (which != LX_ITIMER_REAL) {
        /* ITIMER_VIRTUAL and ITIMER_PROF: on the process's CPU time (never
         * fired when the platform cannot tell it). */
        uint64_t *next = which == LX_ITIMER_VIRTUAL ? &t->itvirt_next : &t->itprof_next;
        uint64_t *ival = which == LX_ITIMER_VIRTUAL ? &t->itvirt_interval : &t->itprof_interval;
        uint64_t cpu = task_cpu(t);
        if (uold) {
            lx_itimerval o;
            memset(&o, 0, sizeof(o));
            if (*next && cpu != NO_CPU) {
                uint64_t left = *next > cpu ? *next - cpu : 1000;
                uint64_t us = (left + 999) / 1000;
                o.it_value.tv_sec = (int64_t)(us / 1000000ULL);
                o.it_value.tv_usec = (int64_t)(us % 1000000ULL);
            }
            o.it_interval.tv_sec = (int64_t)(*ival / 1000000000ULL);
            o.it_interval.tv_usec = (int64_t)(*ival % 1000000000ULL / 1000);
            if (copy_to_user(uold, &o, sizeof(o)))
                return -LX_EFAULT;
        }
        if (unew) {
            uint64_t v = (uint64_t)n.it_value.tv_sec * 1000000000ULL + (uint64_t)n.it_value.tv_usec * 1000ULL;
            *ival = (uint64_t)n.it_interval.tv_sec * 1000000000ULL + (uint64_t)n.it_interval.tv_usec * 1000ULL;
            *next = v && cpu != NO_CPU ? cpu + v : 0;
            svc_kick();
        }
        return 0;
    }
    if (uold) {
        lx_itimerval o;
        memset(&o, 0, sizeof(o));
        uint64_t now = k_now_ns();
        if (t->itreal_next) {
            /* (rounded up to the µs: a timer that is due still reads as set) */
            uint64_t left = t->itreal_next > now ? t->itreal_next - now : 1000;
            uint64_t us = (left + 999) / 1000;
            o.it_value.tv_sec = (int64_t)(us / 1000000ULL);
            o.it_value.tv_usec = (int64_t)(us % 1000000ULL);
        }
        o.it_interval.tv_sec = (int64_t)(t->itreal_interval / 1000000000ULL);
        o.it_interval.tv_usec = (int64_t)(t->itreal_interval % 1000000000ULL / 1000);
        if (copy_to_user(uold, &o, sizeof(o)))
            return -LX_EFAULT;
    }
    if (unew) {
        uint64_t v = (uint64_t)n.it_value.tv_sec * 1000000000ULL + (uint64_t)n.it_value.tv_usec * 1000ULL;
        uint64_t iv = (uint64_t)n.it_interval.tv_sec * 1000000000ULL + (uint64_t)n.it_interval.tv_usec * 1000ULL;
        t->itreal_next = v ? k_now_ns() + v : 0;
        t->itreal_interval = iv;
        svc_kick();
    }
    return 0;
}

static long sys_getitimer(ao_thread *th, int which, uint64_t uold)
{
    if (which < LX_ITIMER_REAL || which > LX_ITIMER_PROF)
        return -LX_EINVAL;
    return sys_setitimer(th, which, 0, uold);
}

static long sys_timer_create(ao_thread *th, int clock, uint64_t usev, uint64_t uid)
{
    task *t = th->task;
    switch (clock) {
    case LX_CLOCK_REALTIME: case LX_CLOCK_MONOTONIC: case LX_CLOCK_BOOTTIME:
    case LX_CLOCK_PROCESS_CPUTIME_ID: case LX_CLOCK_THREAD_CPUTIME_ID:
        break;
    default:
        return -LX_EINVAL;
    }
    lx_sigevent sev;
    if (usev) {
        if (copy_from_user(&sev, usev, sizeof(sev)))
            return -LX_EFAULT;
    } else {
        memset(&sev, 0, sizeof(sev));
        sev.sigev_signo = LX_SIGALRM;
        sev.sigev_notify = LX_SIGEV_SIGNAL;
    }
    int how = sev.sigev_notify & ~LX_SIGEV_THREAD_ID;
    if ((sev.sigev_notify & LX_SIGEV_THREAD_ID) && how != LX_SIGEV_SIGNAL)
        return -LX_EINVAL;
    if (how != LX_SIGEV_NONE && how != LX_SIGEV_SIGNAL && how != LX_SIGEV_THREAD)
        return -LX_EINVAL;
    if (how != LX_SIGEV_NONE && (sev.sigev_signo < 1 || sev.sigev_signo > LX_NSIG))
        return -LX_EINVAL;
    if (sev.sigev_notify & LX_SIGEV_THREAD_ID) {
        int found = 0;
        for (ao_thread *o = k_live; o && !found; o = o->live_next)
            found = o->tid == sev.sigev_tid && o->task == t && !o->exiting;
        if (!found)
            return -LX_EINVAL;
    }
    int id = 0;
    while (timer_of(t, id))
        id++;
    if (copy_to_user(uid, &id, 4))
        return -LX_EFAULT;
    ksigtimer *k = calloc(1, sizeof(*k));
    if (!k)
        return -LX_EAGAIN;
    k->id = id;
    k->signo = sev.sigev_signo;
    k->notify = sev.sigev_notify;
    k->tid = sev.sigev_tid;
    k->clock = clock;
    /* On CPU time when the platform tells it (else monotonic time) */
    k->cpu = (clock == LX_CLOCK_PROCESS_CPUTIME_ID || clock == LX_CLOCK_THREAD_CPUTIME_ID) && thread_cpu(th) != NO_CPU;
    k->cpu_tid = k->cpu && clock == LX_CLOCK_THREAD_CPUTIME_ID ? th->tid : 0;
    k->value = usev ? sev.sigev_value : (uint64_t)id;
    k->next = t->timers;
    t->timers = k;
    return 0;
}

/* What k's clock reads now: monotonic time, or CPU time for one on it. */
static uint64_t timer_base(task *t, const ksigtimer *k) { return k->cpu ? timer_cpu(t, k) : k_now_ns(); }

static void timer_current(task *t, ksigtimer *k, lx_itimerspec *o)
{
    memset(o, 0, sizeof(*o));
    uint64_t now = timer_base(t, k);
    if (k->next_ns && now != NO_CPU)
        o->it_value = ns_ts(k->next_ns > now ? k->next_ns - now : 1);
    o->it_interval = ns_ts(k->interval);
}

static long sys_timer_settime(ao_thread *th, int id, int flags, uint64_t unew, uint64_t uold)
{
    ksigtimer *k = timer_of(th->task, id);
    if (!k)
        return -LX_EINVAL;
    lx_itimerspec n;
    if (copy_from_user(&n, unew, sizeof(n)))
        return -LX_EFAULT;
    if (n.it_value.tv_nsec < 0 || n.it_value.tv_nsec >= 1000000000 || n.it_interval.tv_nsec < 0 ||
        n.it_interval.tv_nsec >= 1000000000 || n.it_value.tv_sec < 0 || n.it_interval.tv_sec < 0)
        return -LX_EINVAL;
    if (uold) {
        lx_itimerspec o;
        timer_current(th->task, k, &o);
        if (copy_to_user(uold, &o, sizeof(o)))
            return -LX_EFAULT;
    }
    uint64_t now = timer_base(th->task, k);
    uint64_t v = ts_ns(&n.it_value);
    if (v && (flags & LX_TIMER_ABSTIME)) {
        uint64_t cn = k->cpu ? now : clock_now(k->clock);
        v = v > cn ? v - cn : 1;
    }
    k->next_ns = v && now != NO_CPU ? now + v : 0;
    k->interval = ts_ns(&n.it_interval);
    k->overrun = 0;
    svc_kick();
    return 0;
}

static long sys_timer_gettime(ao_thread *th, int id, uint64_t ucur)
{
    ksigtimer *k = timer_of(th->task, id);
    if (!k)
        return -LX_EINVAL;
    lx_itimerspec o;
    timer_current(th->task, k, &o);
    return copy_to_user(ucur, &o, sizeof(o)) ? -LX_EFAULT : 0;
}

static void timers_free(task *t)
{
    while (t->timers) {
        ksigtimer *k = t->timers;
        t->timers = k->next;
        free(k);
    }
}

static long sys_timer_delete(ao_thread *th, int id)
{
    for (ksigtimer **pp = &th->task->timers; *pp; pp = &(*pp)->next)
        if ((*pp)->id == id) {
            ksigtimer *k = *pp;
            *pp = k->next;
            free(k);
            return 0;
        }
    return -LX_EINVAL;
}

/* One timer expired: its signal is queued, unless the one before still
 * waits (then it is an overrun, as on Linux). */
static void timer_fire(task *t, ksigtimer *k)
{
    if ((k->notify & ~LX_SIGEV_THREAD_ID) == LX_SIGEV_NONE)
        return;
    if (k->queued) {
        if (k->overrun < 0x7fffffff)
            k->overrun++;
        return;
    }
    lx_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_code = LX_SI_TIMER;
    si.u.timer.tid = k->id;
    si.u.timer.value = k->value;
    ao_thread *to = NULL;
    if (k->notify & LX_SIGEV_THREAD_ID)
        for (ao_thread *o = k_live; o && !to; o = o->live_next)
            if (o->tid == k->tid && o->task == t && !o->exiting)
                to = o;
    int n = t->nqueued;
    k_send_signal(NULL, t, to, k->signo, &si);
    /* Queued, unless it was dropped (ignored), or a standard signal of
     * that number was pending already. */
    k->queued = t->nqueued > n;
}

static void timers_fire(uint64_t now, uint64_t *next_due)
{
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING)
            continue;
        if (t->itreal_next && now >= t->itreal_next) {
            t->itreal_next = t->itreal_interval ? now + t->itreal_interval : 0;
            k_send_signal(NULL, t, NULL, LX_SIGALRM, NULL);
        }
        if (t->itreal_next && t->itreal_next < *next_due)
            *next_due = t->itreal_next;
        /* The ones on CPU time are looked at every CPU_POLL_NS while armed:
         * nothing says when a process's CPU time will reach them. */
        if (t->itvirt_next || t->itprof_next) {
            uint64_t cpu = task_cpu(t);
            if (cpu != NO_CPU) {
                cpu_itimer_fire(t, cpu, &t->itvirt_next, t->itvirt_interval, LX_SIGVTALRM);
                cpu_itimer_fire(t, cpu, &t->itprof_next, t->itprof_interval, LX_SIGPROF);
            }
            if ((t->itvirt_next || t->itprof_next) && now + CPU_POLL_NS < *next_due)
                *next_due = now + CPU_POLL_NS;
        }
        for (ksigtimer *k = t->timers; k; k = k->next) {
            if (!k->next_ns)
                continue;
            uint64_t cur = k->cpu ? timer_cpu(t, k) : now;
            if (cur == NO_CPU)
                continue;
            if (cur >= k->next_ns) {
                if (k->interval) {
                    /* Expiries missed while nobody looked are overruns. */
                    uint64_t missed = (cur - k->next_ns) / k->interval;
                    k->next_ns += (missed + 1) * k->interval;
                    if (missed && k->queued)
                        k->overrun += (int)(missed > 0x7fffffff ? 0x7fffffff : missed);
                } else {
                    k->next_ns = 0;
                }
                timer_fire(t, k);
            }
            uint64_t due = k->cpu ? now + CPU_POLL_NS : k->next_ns;
            if (k->next_ns && due < *next_due)
                *next_due = due;
        }
    }
}

/* ---- signalfd ------------------------------------------------------------------------------ */

typedef struct {
    uint64_t mask;
} ksfd;

static const fops sfd_fops;

/* Linux's signalfd_copyinfo: a siginfo as a signalfd_siginfo (128 bytes),
 * field by field as siginfo_layout says. */
static void to_sfd(const lx_siginfo *si, uint8_t *o)
{
    memset(o, 0, 128);
#define PUT(off, v)                         \
    do {                                    \
        __typeof__(v) _v = (v);             \
        memcpy(o + (off), &_v, sizeof(_v)); \
    } while (0)
    PUT(0, (uint32_t)si->si_signo);
    PUT(4, (int32_t)si->si_errno);
    PUT(8, (int32_t)si->si_code);
    int sig = si->si_signo, code = si->si_code;
    if (code == LX_SI_TIMER) {
        PUT(24, (uint32_t)si->u.timer.tid);
        PUT(32, (uint32_t)si->u.timer.overrun);
        PUT(44, (int32_t)si->u.timer.value);
        PUT(48, (uint64_t)si->u.timer.value);
    } else if (code < 0) {   /* SI_QUEUE, SI_TKILL and the rest: SIL_RT */
        PUT(12, (uint32_t)si->u.rt.pid);
        PUT(16, (uint32_t)si->u.rt.uid);
        PUT(44, (int32_t)si->u.rt.value);
        PUT(48, (uint64_t)si->u.rt.value);
    } else if (code == LX_SI_USER || code == LX_SI_KERNEL) {
        PUT(12, (uint32_t)si->u.kill.pid);
        PUT(16, (uint32_t)si->u.kill.uid);
    } else if (sig == LX_SIGCHLD) {
        PUT(12, (uint32_t)si->u.chld.pid);
        PUT(16, (uint32_t)si->u.chld.uid);
        PUT(40, (int32_t)si->u.chld.status);
        PUT(56, (uint64_t)si->u.chld.utime);
        PUT(64, (uint64_t)si->u.chld.stime);
    } else if (sig == LX_SIGSYS && code == LX_SYS_USER_DISPATCH) {
        PUT(84, (int32_t)si->u.sys.syscall);
        PUT(88, (uint64_t)si->u.sys.call_addr);
        PUT(96, (uint32_t)si->u.sys.arch);
    } else if (sig == LX_SIGSEGV || sig == LX_SIGBUS || sig == LX_SIGILL || sig == LX_SIGTRAP || sig == LX_SIGFPE) {
        PUT(72, (uint64_t)si->u.fault.addr);
    }
#undef PUT
}

static long sfd_read(kfile *f, void *buf, size_t len)
{
    ksfd *s = f->priv;
    ao_thread *th = k_current();
    if (!th || len < 128)
        return -LX_EINVAL;
    size_t done = 0;
    for (;;) {
        lx_siginfo si;
        while (done + 128 <= len && dequeue(th, s->mask, &si)) {
            to_sfd(&si, (uint8_t *)buf + done);
            done += 128;
        }
        if (done)
            return (long)done;
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (k_signal_interrupts(th))
            return -LX_ERESTARTSYS;
        kcond_wait(&g_sig_cv, 200000000);
    }
}

/* Ready for the caller: what it would take (its own and its process's). */
static int sfd_poll(kfile *f)
{
    ksfd *s = f->priv;
    ao_thread *th = k_current();
    task *t = th ? th->task : NULL;
    return t && ((th->sig_pending | t->sigpending) & s->mask) ? LX_POLLIN | LX_POLLRDNORM : 0;
}

static void sfd_close(kfile *f) { free(f->priv); }

static const fops sfd_fops = {.read = sfd_read, .poll = sfd_poll, .close = sfd_close};

static long sys_signalfd4(ao_thread *th, int fd, uint64_t umask, size_t sz, int flags)
{
    uint64_t m;
    if (sz != 8 || (flags & ~(LX_O_NONBLOCK | LX_O_CLOEXEC)))
        return -LX_EINVAL;
    if (copy_from_user(&m, umask, 8))
        return -LX_EFAULT;
    m &= ~KILLSTOP;
    if (fd != -1) {
        kfile *f = fd_get(th->task, fd);
        if (!f)
            return -LX_EBADF;
        if (f->ops != &sfd_fops) {
            kfile_put(f);
            return -LX_EINVAL;
        }
        ((ksfd *)f->priv)->mask = m;
        kfile_put(f);
        k_poll_wake();
        return fd;
    }
    ksfd *s = calloc(1, sizeof(*s));
    if (!s)
        return -LX_ENOMEM;
    s->mask = m;
    kfile *f = kfile_new(&sfd_fops, LX_O_RDWR | (flags & LX_O_NONBLOCK));
    f->priv = s;
    snprintf(f->path, sizeof(f->path), "anon_inode:[signalfd]");
    return fd_install(th->task, f, 0, flags & LX_O_CLOEXEC);
}

/* ---- traps and Syscall User Dispatch --------------------------------------------------------- */

void k_signal_trap(ao_thread *th, uint64_t pc, int sig)
{
    if (!pc) {
        /* A trap whose own address is not known (one of an image's traps
         * that share a stub, where image.c gives them one): no frame could
         * give a handler its pc, and its return would land in the stub, so
         * none runs. The process ends by sig, as with no handler, pid 1
         * too (a forced signal). */
        task *t = th->task;
        t->init_killable = 1;
        make_fatal(t, sig);
        k_signal_deliver(th, 0, 0);
        return;
    }
    lx_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_code = sig == LX_SIGTRAP ? LX_TRAP_BRKPT : LX_ILL_ILLOPC;
    si.u.fault.addr = pc;
    th->regs.pc = pc;   /* the frame's pc is the trap instruction, as Linux reports it */
    force_sig(th, sig, &si);
    k_signal_deliver(th, 0, 0);
}

/* PR_SET_SYSCALL_USER_DISPATCH: a call made from outside [off, off + len)
 * while the selector byte says BLOCK is not run; the thread gets SIGSYS
 * (SYS_USER_DISPATCH) instead, at the instruction after the svc, with x0
 * as it was. The loader's own rt_sigreturn trampoline is exempt, as the
 * vDSO's is on x86. */
static long sys_sud(ao_thread *th, uint64_t mode, uint64_t off, uint64_t len, uint64_t sel)
{
    switch (mode) {
    case LX_PR_SYS_DISPATCH_OFF:
        if (off || len || sel)
            return -LX_EINVAL;
        th->sud_mode = 0;
        th->sud_off = th->sud_len = th->sud_selector = 0;
        return 0;
    case LX_PR_SYS_DISPATCH_ON:
        if (off && off + len <= off)
            return -LX_EINVAL;
        break;
    case LX_PR_SYS_DISPATCH_INCLUSIVE_ON:
        if (!len || off + len <= off)
            return -LX_EINVAL;
        /* The range given is the blocked one: the check takes the
         * complement (it allows wrapping around). */
        off = off + len;
        len = -len;
        break;
    default:
        return -LX_EINVAL;
    }
    if (sel && mm_check(th->task->mm, sel, 1, 0))
        return -LX_EFAULT;
    th->sud_mode = 1;
    th->sud_off = off;
    th->sud_len = len;
    th->sud_selector = sel;
    return 0;
}

int k_signal_sud(ao_thread *th)
{
    uint64_t pc = th->regs.pc;   /* the svc's address + 4, Linux's instruction_pointer at a call */
    if (!th->sud_mode || pc - th->sud_off < th->sud_len || pc == (uint64_t)(uintptr_t)&ao_sigreturn_tramp)
        return 0;
    task *t = th->task;
    if (th->sud_selector) {
        uint8_t state;
        if (copy_from_user(&state, th->sud_selector, 1)) {
            t->exit_status = LX_SIGSEGV | CORE_FLAG;
            t->sigpending |= BIT(LX_SIGKILL);
            return 1;
        }
        if (state == LX_SYSCALL_DISPATCH_FILTER_ALLOW)
            return 0;
        if (state != LX_SYSCALL_DISPATCH_FILTER_BLOCK) {
            t->exit_status = LX_SIGSYS | CORE_FLAG;
            t->sigpending |= BIT(LX_SIGKILL);
            return 1;
        }
    }
    lx_siginfo si;
    memset(&si, 0, sizeof(si));
    si.si_code = LX_SYS_USER_DISPATCH;
    si.u.sys.call_addr = pc;
    si.u.sys.syscall = (int32_t)th->regs.x[8];
    si.u.sys.arch = LX_AUDIT_ARCH_AARCH64;
    force_sig(th, LX_SIGSYS, &si);
    return 1;
}

/* ---- terminals --------------------------------------------------------------------------------- */

long k_tty_job_check(int sid, int fg, int sig)
{
    ao_thread *th = k_current();
    task *self = th ? th->task : NULL;
    if (!self || !sid || self->sid != sid || self->no_ctty || fg <= 0 || self->pgid == fg)
        return 0;   /* not its controlling terminal, or it is in the foreground */
    if ((th->sigmask & BIT(sig)) || self->sigact[sig].handler == LX_SIG_IGN)
        return sig == LX_SIGTTIN ? -LX_EIO : 0;
    if (k_pgrp_orphaned(self->pgid))
        return -LX_EIO;
    k_signal_pgrp(self->pgid, sig);
    /* The call is made again once the signal has done its work: the group
     * stopped (and was continued), or the handler ran. A process the
     * signal cannot stop is not to wait for it: a fork child, which runs on
     * its parent's thread until execve and keeps its stops until then (a
     * subshell's builtin echo, `(echo x) &`), or pid 1. Its read fails, as
     * for an orphaned group, and its write is made (the call would come
     * back here for ever, with k_lock held). */
    if (!self->jc_stopped && !k_signal_interrupts(th))
        return sig == LX_SIGTTIN ? -LX_EIO : 0;
    return -LX_ERESTARTSYS;
}

long k_tty_check_pgrp(int sid, int pg)
{
    task *self = k_task();
    if (!self)
        return 0;
    if (pg < 0)
        return -LX_EINVAL;
    if (!sid || self->sid != sid || self->no_ctty)
        return -LX_ENOTTY;
    /* Linux's session_of_pgrp: a member of the group, or else the process
     * with that id. */
    task *g = NULL;
    for (task *t = k_tasks; t && !g; t = t->next)
        if (t->state == TASK_RUNNING && t->pgid == pg)
            g = t;
    if (!g)
        g = task_by_pid(pg);
    if (!g || g->state != TASK_RUNNING)
        return -LX_ESRCH;
    return g->sid == self->sid ? 0 : -LX_EPERM;
}

/* Weak: where the loader keeps a controlling-terminal model of its own
 * (synth.c's k_console_sid, with TIOCSCTTY and TIOCNOTTY), that one is the
 * answer. */
__attribute__((weak)) int k_console_sid(void) { return k_init_task ? k_init_task->sid : 1; }

void k_tty_hangup(int fg)
{
    if (fg <= 0)
        return;
    k_signal_pgrp(fg, LX_SIGHUP);
    k_signal_pgrp(fg, LX_SIGCONT);
}

/* ---- processes ----------------------------------------------------------------------------------- */

void k_signal_exec(ao_thread *th)
{
    task *t = th->task;
    /* flush_signal_handlers: caught ones become SIG_DFL, ignored ones stay
     * ignored, and every action loses its flags and mask. */
    for (int i = 1; i <= LX_NSIG; i++) {
        lx_sigaction *a = &t->sigact[i];
        if (a->handler != LX_SIG_IGN)
            a->handler = LX_SIG_DFL;
        a->flags = 0;
        a->restorer = 0;
        a->mask = 0;
    }
    altstack_reset(th);
    th->sud_mode = 0;
    th->sud_off = th->sud_len = th->sud_selector = 0;
    timers_free(t);   /* POSIX timers go; ITIMER_REAL stays */
}

/* Called by task_exit with t a zombie, before its children go to init: their
 * PR_SET_PDEATHSIG, and the groups its end leaves orphaned with stopped
 * members, which get SIGHUP and SIGCONT so that they do not stay stopped
 * for ever (Linux's kill_orphaned_pgrp, for t's group and its children's). */
void k_signal_task_exit(task *t)
{
    timers_free(t);
    t->itreal_next = 0;
    for (task *c = k_tasks; c; c = c->next) {
        if (c->parent != t || c->state != TASK_RUNNING)
            continue;
        if (c->pdeath_signal) {
            lx_siginfo si;
            memset(&si, 0, sizeof(si));
            si.si_code = LX_SI_USER;
            si.u.kill.pid = t->pid;
            si.u.kill.uid = t->cred.uid;
            k_send_signal(NULL, c, NULL, c->pdeath_signal, &si);
        }
        if (c->pgid != t->pgid && c->sid == t->sid && k_pgrp_orphaned(c->pgid) && pgrp_has_stopped(c->pgid))
            k_tty_hangup(c->pgid);
    }
    task *p = t->parent;
    if (p && p->pgid != t->pgid && p->sid == t->sid && k_pgrp_orphaned(t->pgid) && pgrp_has_stopped(t->pgid))
        k_tty_hangup(t->pgid);
    k_poll_wake();   /* its pidfds poll ready now (pidfd.c) */
}

/* ---- asynchronous delivery: trap injection ---------------------------------------------------
 * A thread that runs its own code and keeps a signal waiting past
 * ASYNC_GRACE_NS (or whose process is to end) is interrupted:
 *   1. every thread of its memory is held (k_hold_mm, as for a fork), so
 *      that none runs a page while it is unmapped to be written; the
 *      platform says where the target's code stopped (paused_pc: the
 *      console's svcGetThreadContext3, the PC's hold signal);
 *   2. an injection slot of that image (image.c keeps a few, in reach of
 *      its code) gets a stub whose literal is pc | 2 and whose epilogue
 *      branches back to pc, and pc's instruction becomes a branch to it;
 *   3. only the target is let go: it enters ao_svc_entry through the slot,
 *      which saves every register itself; ao_dispatch sees pc & 2 and
 *      calls k_inject_entry first: the instruction goes back, the hold
 *      ends, and the thread is at pc, to resume through the slot's
 *      epilogue with every register as it was;
 *   4. k_signal_deliver then runs as after a call (no restart): a handler,
 *      a stop, or the end of the process.
 * A slot a thread will still return through (or stands in) is never
 * written over (slot_busy). The entry watchdog undoes an injection whose
 * thread does not come in, and turns injection off if the console's pc was
 * wrong. A thread inside the loader's own code (a stub, ao_resume) is not
 * injected: it takes its signal at its next call. A page that cannot be
 * mapped again after its write, or a branch that cannot be taken out,
 * gives up that memory's code for good (code_lost): its threads stay
 * held, its programs end. */

/* On by default on the PC. On the console it relies on what a probe must
 * confirm first (design:signals console_unknowns): that kaiHEN unmaps and
 * maps again one page of a larger code mapping, and that
 * svcGetThreadContext3 gives a paused thread's next instruction. Until
 * then it is off unless ubuntu-ounce.cfg says signal_inject=1. Off, a thread
 * takes its signals at its next system call, a program that makes no call
 * (a busy loop) ends only at the quit, and no code is written while a
 * program runs at all: a handler's return to a pc of its own choosing is a
 * jump (x16 and x17 not kept) instead of a slot (choose_resume).
 * AO_SIGNAL_INJECT=0 turns it off on the PC. */
static int inject_setting(void)
{
#ifdef AO_HOST
    const char *e = getenv("AO_SIGNAL_INJECT");
    return e ? atoi(e) != 0 : 1;
#else
    extern char ao_cfg_path[];
    int on = 0;
    FILE *f = fopen(ao_cfg_path, "r");
    if (!f)
        return 0;
    char line[160];
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "signal_inject=", 14))
            on = atoi(line + 14) != 0;
    fclose(f);
    return on;
#endif
}

/* The image whose own code (not its stubs) pc is in, in m. */
static ao_image *code_image(mm *m, uint64_t pc)
{
    ao_image *img = m ? mm_image_at(m, pc) : NULL;
    return img && ao_image_is_code(img, pc) ? img : NULL;
}

static uint64_t dist(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }

/* Is the slot at s in use? A thread will return through its epilogue, or
 * stands inside it, or an injection in flight branches to it. */
static int slot_busy(uint64_t s)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if ((o->resume_stub >= s && o->resume_stub < s + AO_STUB_SIZE) ||
            (o->stub_ret >= s && o->stub_ret < s + AO_STUB_SIZE) ||
            (o->paused_pc >= s && o->paused_pc < s + AO_STUB_SIZE) || (o->inject_state && o->inject_slot == s))
            return 1;
    return 0;
}

/* Code written while the program runs, every thread of its memory held
 * (ao_image_write_code's result); the log says what with AO_SIGDEBUG (the
 * tests count these). */
static int write_code(ao_image *img, uint64_t addr, const void *data, size_t len, const char *what)
{
    int r = ao_image_write_code(img, addr, data, len);
    if (g_debug)
        klog("signal: code written at %#llx (%s): %s", (unsigned long long)addr, what,
             !r ? "done" : r == AO_CODE_LOST ? "its page is lost" : "not written");
    return r;
}

/* ---- a code page lost ------------------------------------------------------------------------
 * ao_image_write_code unmapped a page of m's code and could not map it
 * again (AO_CODE_LOST), or an injected branch could not be taken out of
 * m's code again. No thread may run m's code any more: on the console an
 * instruction fetch from an unmapped page ends the game, and a stale
 * branch leads into a slot that may come to serve another pc. So:
 *   - every thread running in m but self is held for good (HOLD_FOREVER,
 *     taking over its hold: a fork child's end would let a fork's go):
 *     none goes back to m's code, the paused ones stay paused until the
 *     quit, and the parked ones (in the loader) end where they park once
 *     their process has ended (their old_mm);
 *   - no code is written again this session: asynchronous delivery goes
 *     off, and with it rt_sigreturn's slots;
 *   - every process running in m ends (SIGKILL): at once (task_exit gives
 *     the threads it leaves an old_mm), but self's own, and the fork
 *     parents it runs for, which end as self's call returns
 *     (k_check_fatal: a fork child gives the thread back to its parent
 *     first, and the parent's memory must still be there for that). */
#define HOLD_FOREVER 0xffffffffu   /* a hold nobody ends (proc.c's ids count up from 1) */

static void code_lost(mm *m, ao_thread *self)
{
    klog("signals: code of a running program could not be written back: asynchronous signal delivery off, "
         "and the programs that run that memory end (SIGKILL)");
    g_inject = 0;
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o != self && runs_in(o) == m)
            o->fork_hold = HOLD_FOREVER;
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING || t->mm != m)
            continue;
        make_fatal(t, LX_SIGKILL);
        int mine = 0;
        for (task *k = self ? self->task : NULL; k && !mine; k = k->fork_parent)
            mine = k == t;
        if (!mine) {
            task_exit(t, LX_SIGKILL);
            t->nthreads = 0;
        }
    }
}

/* img's injection slot that returns to pc: one written before, or one
 * written now (every thread of the memory is held). 0 with *slot; -1 when
 * there is none to be had (all in use, none within a branch's reach, or
 * its page could not be written: nothing changed), AO_CODE_LOST. */
static int slot_for(ao_image *img, uint64_t pc, uint64_t *slot)
{
    *slot = 0;
    for (unsigned i = 0; i < img->inj_n; i++)
        if (img->inj_target[i] == pc) {
            *slot = img->inj_slot[i];
            return 0;
        }
    for (unsigned n = 0; n < img->inj_n; n++) {
        unsigned k = (img->inj_next + n) % img->inj_n;
        uint64_t s = img->inj_slot[k];
        if (dist(s, pc) >= B_RANGE - AO_STUB_SIZE || slot_busy(s))
            continue;
        uint32_t stub[AO_STUB_SIZE / 4];
        ao_write_stub(stub, s, pc | 2, pc);
        img->inj_target[k] = 0;
        int r = write_code(img, s, stub, sizeof(stub), "a slot");
        if (r)
            return r;
        img->inj_target[k] = pc;
        img->inj_next = k + 1;
        *slot = s;
        return 0;
    }
    return -1;
}

/* The patched instruction goes back and the threads held for it go on: 0.
 * When it cannot go back, its memory's code is given up (code_lost: the
 * hold is kept for good): -1, and the caller lets no thread of it go
 * either (self: the one in the loader, if any). */
static int inject_undo(ao_thread *th, ao_thread *self)
{
    mm *m = runs_in(th);
    ao_image *img = code_image(m, th->inject_pc);
    int r = img ? write_code(img, th->inject_pc, &th->inject_insn, 4, "the instruction back") : -1;
    uint32_t id = th->inject_hold;
    th->inject_state = 0;
    th->inject_hold = 0;
    if (r) {
        klog("thread %d: the instruction at %#llx could not be put back", th->tid, (unsigned long long)th->inject_pc);
        code_lost(m, self);
        return -1;
    }
    k_hold_release(id);
    return 0;
}

/* Interrupts th, which runs its own code: 0 once it is let go towards its
 * patched instruction, -1 when it cannot be now (try later). */
static int inject(ao_thread *th)
{
    mm *m = runs_in(th);
    if (!m || th->inject_state || th->fork_hold)
        return -1;
    uint32_t id = 0;
    if (k_hold_mm(m, NULL, &id, th) || !id)
        return -1;
    /* k_lock was let go while the threads came to a stop: th may have
     * ended, or come to the loader by itself. */
    uint64_t pc = 0;
    int ok = 0, r = -1;
    if (is_live(th) && !th->exiting && !th->inject_state && (th->parked_in_guest || th->fork_paused)) {
        pc = th->paused_pc;
        ao_image *img = pc && !(pc & 3) ? code_image(m, pc) : NULL;
        uint64_t slot = 0;
        r = img ? slot_for(img, pc, &slot) : -1;
        if (!r) {
            uint32_t orig;
            memcpy(&orig, (const void *)(uintptr_t)pc, 4);
            uint32_t b = ao_enc_b(pc, slot);
            r = write_code(img, pc, &b, 4, "a branch to its slot");
            if (!r) {
                th->inject_state = 1;
                th->inject_pc = pc;
                th->inject_insn = orig;
                th->inject_slot = slot;
                th->inject_hold = id;
                th->inject_at = k_now_ns();
                ok = 1;
            }
        }
    }
    if (r == AO_CODE_LOST) {
        code_lost(m, NULL);   /* (the hold stays, for good) */
        return -1;
    }
    if (!ok) {
        if (g_debug)
            klog("signal: thread %d not injected (stopped at %#llx)", th->tid, (unsigned long long)pc);
        k_hold_release(id);
        return -1;
    }
    th->async_due = 0;
    th->inject_fails = 0;
    if (g_debug)
        klog("signal: thread %d of pid %d stopped at %#llx: injected (hold %u)", th->tid, th->task ? th->task->pid : 0,
             (unsigned long long)pc, id);
    k_hold_release_one(th);
    return 0;
}

void k_inject_entry(ao_thread *th)
{
    uint64_t pc = th->regs.pc & ~3ULL;
    th->regs.pc = pc;
    if (th->inject_state && th->inject_pc == pc)
        inject_undo(th, th);   /* (it fails only with th's process ending: ao_dispatch ends th next) */
    else if (g_debug)
        klog("signal: thread %d came in through the slot of %#llx with no injection of its own", th->tid,
             (unsigned long long)pc);
    th->resume_kind = AO_RESUME_STUB;
    th->resume_stub = th->stub_ret;   /* the slot's epilogue: back to pc */
}

/* Is pc in the loader's own code (the NRO's text)? (The PC never asks: its
 * kplat_hold pauses nobody, so the watchdog never looks there.) */
static int in_loader_text(uint64_t pc)
{
#ifdef AO_HOST
    (void)pc;
    return 0;
#else
    extern char __code_start[] __attribute__((visibility("hidden")));
    extern char __rodata_start[] __attribute__((visibility("hidden")));
    return pc >= (uintptr_t)__code_start && pc < (uintptr_t)__rodata_start;
#endif
}

/* The entry watchdog. A thread let go towards its patched instruction comes
 * in at once. One that has not after INJECT_WATCH_NS is looked at (the
 * console pauses it): still at its pc (not scheduled yet), inside its
 * slot, or past it in the loader's own code (ao_svc_entry saves its
 * registers before ao_dispatch sets in_kernel), it is on its way and is
 * given more time, up to INJECT_GIVE_UP_NS; anywhere else without coming
 * in, svcGetThreadContext3 gave a wrong pc, and patching such a pc could
 * end the game: the instruction goes back and injection is turned off.
 * (The PC's pc comes from the hold signal's own context and is never
 * wrong.) */
static void watch_injections(uint64_t now, uint64_t *next_due)
{
    for (ao_thread *th = k_live; th; th = th->live_next) {
        if (th->inject_state != 1 || __atomic_load_n(&th->in_kernel, __ATOMIC_SEQ_CST))
            continue;
        uint64_t look = th->inject_at + INJECT_WATCH_NS;
        if (now < look || kplat_hold(th) != 1) {
            if (now >= look)
                look = now + INJECT_WATCH_NS;
            if (look < *next_due)
                *next_due = look;
            continue;
        }
        uint64_t pc = th->paused_pc, s = th->inject_slot;
        int before = pc == th->inject_pc, inside = pc >= s && pc < s + AO_STUB_SIZE;
        int entering = in_loader_text(pc);
        if (inside || ((before || entering) && now - th->inject_at < INJECT_GIVE_UP_NS)) {
            kplat_unhold(th);
            if (now + INJECT_WATCH_NS < *next_due)
                *next_due = now + INJECT_WATCH_NS;
            continue;
        }
        klog("thread %d: patched at %#llx, found at %#llx: put back%s", th->tid, (unsigned long long)th->inject_pc,
             (unsigned long long)pc, before ? "" : "; asynchronous signal delivery off (wrong pc)");
        if (!before)
            g_inject = 0;
        /* (th is paused: its page may be written. When the instruction
         * cannot go back, th stays paused, held for good: code_lost.) */
        if (inject_undo(th, NULL) == 0)
            kplat_unhold(th);
        return;   /* k_lock may have been let go: the list may have changed */
    }
}

/* Is an injection in flight in m (its target not in yet)? One at a time. */
static int injecting_in(mm *m)
{
    for (ao_thread *o = k_live; o; o = o->live_next)
        if (o->inject_state && runs_in(o) == m)
            return 1;
    return 0;
}

static void async_scan(uint64_t now, uint64_t *next_due)
{
    for (ao_thread *th = k_live; th; th = th->live_next) {
        task *t = th->task;
        if (!t || th->exiting || th->inject_state)
            continue;
        /* Its signal, its process's end, or (execve ended its process's
         * other threads) the memory it runs is gone from its process. */
        int want = k_should_die(t) || th->old_mm || (deliverable(th) && !t->jc_stopped);
        if (!want || !in_own_code(th) || th->fork_hold) {
            th->async_due = 0;
            th->inject_fails = 0;
            continue;
        }
        if (!th->async_due)
            th->async_due = now + ASYNC_GRACE_NS;
        if (now < th->async_due || injecting_in(runs_in(th))) {
            uint64_t due = now < th->async_due ? th->async_due : now + 1000000ULL;
            if (due < *next_due)
                *next_due = due;
            continue;
        }
        if (inject(th)) {
            /* Not now (it was in the loader's own code, its image has no
             * free slot...): later, less often each time, since every try
             * holds its whole process. */
            int n = th->inject_fails < 8 ? ++th->inject_fails : 8;
            th->async_due = k_now_ns() + (ASYNC_GRACE_NS << n);
            if (th->async_due < *next_due)
                *next_due = th->async_due;
        }
        return;   /* one at a time: k_lock was let go, the list may have changed */
    }
}

/* ---- the signal service ------------------------------------------------------------------------ */

static void service(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    while (!k_stopping && !k_frozen) {
        uint64_t now = k_now_ns();
        uint64_t next_due = now + 50000000ULL;
        timers_fire(now, &next_due);
        if (g_inject) {
            watch_injections(now, &next_due);
            async_scan(now, &next_due);
        }
        now = k_now_ns();
        if (next_due > now)
            kcond_wait(&g_svc_cv, (int64_t)(next_due - now));
    }
    ao_unlock(&k_lock);
}

void k_signal_init(void)
{
    if (g_ready)
        return;
    kcond_init(&g_sig_cv);
    kcond_init(&g_svc_cv);
    g_inject = inject_setting();
    const char *d = getenv("AO_SIGDEBUG");
    g_debug = d && *d && *d != '0';
#ifndef AO_HOST
    /* (The console's log says which: a busy loop's Ctrl-C depends on it.) */
    klog("signals: asynchronous delivery (trap injection) %s",
         g_inject ? "on (signal_inject=1)" : "off (signal_inject=1 in ubuntu-ounce.cfg turns it on)");
#endif
    g_ready = 1;
    kplat_service_thread(service, NULL);
}

/* ---- the calls' table ------------------------------------------------------------------------- */

/* setpgid's rules (Linux's), checked before sys.c's setpgid does it: 0 to
 * go on. One is left out: EACCES for a child that has run execve. A fork
 * child here runs up to its execve before its parent goes on, so the
 * parent's half of the usual "both set it" would always fail. */
static long setpgid_check(task *T, int pid, int pgid)
{
    if (pgid < 0)
        return -LX_EINVAL;
    task *p = pid ? task_by_pid(pid) : T;
    if (!p || p->state != TASK_RUNNING)
        return -LX_ESRCH;
    if (!pgid)
        pgid = p->pid;
    if (p != T) {
        if (p->parent != T)
            return -LX_ESRCH;
        if (p->sid != T->sid)
            return -LX_EPERM;
    }
    if (p->sid == p->pid)
        return -LX_EPERM;   /* a session leader */
    if (pgid != p->pid) {
        /* A group of the caller's session (a zombie still counts as its member). */
        for (task *g = k_tasks; g; g = g->next)
            if (g->state != TASK_DEAD && g->pgid == pgid && g->sid == T->sid)
                return 0;
        return -LX_EPERM;
    }
    return 0;
}

long k_sys_signal(ao_thread *th, uint64_t nr, const uint64_t a[6], int *handled)
{
    *handled = 1;
    task *T = th->task;
    switch (nr) {
    case NR_rt_sigreturn: {
        int redo = 0;
        long r = sys_rt_sigreturn(th, &redo);
        th->sig_redo = redo;
        return r;
    }
    case NR_sigaltstack: return sys_sigaltstack(th, a[0], a[1]);
    case NR_rt_sigsuspend: return sys_rt_sigsuspend(th, a[0], a[1]);
    case NR_rt_sigtimedwait: return sys_rt_sigtimedwait(th, a[0], a[1], a[2], a[3]);
    case NR_rt_sigpending: {
        if (a[1] > 8)
            return -LX_EINVAL;
        uint64_t p = (th->sig_pending | T->sigpending) & th->sigmask;
        return copy_to_user(a[0], &p, a[1]) ? -LX_EFAULT : 0;
    }
    case 74: return sys_signalfd4(th, (int)a[0], a[1], a[2], (int)a[3]);                /* signalfd4 */
    case 138: return sys_sigqueue(th, (int)a[0], 0, (int)a[1], a[2], 0);                 /* rt_sigqueueinfo */
    case 240: return sys_sigqueue(th, (int)a[0], (int)a[1], (int)a[2], a[3], 1);         /* rt_tgsigqueueinfo */
    case NR_getitimer: return sys_getitimer(th, (int)a[0], a[1]);
    case NR_clock_gettime: {
        /* The CPU clocks (the others: sys.c) */
        int clk = (int)a[0];
        if (clk != LX_CLOCK_PROCESS_CPUTIME_ID && clk != LX_CLOCK_THREAD_CPUTIME_ID && clk >= 0)
            break;
        uint64_t ns;
        long r = cpu_clock_now(th, clk, &ns);
        if (r)
            return r;
        lx_timespec ts = ns_ts(ns);
        return copy_to_user(a[1], &ts, sizeof(ts)) ? -LX_EFAULT : 0;
    }
    case NR_getrusage: return sys_getrusage(th, (int)a[0], a[1]);
    case NR_times: return sys_times(th, a[0]);
    case NR_setitimer: return sys_setitimer(th, (int)a[0], a[1], a[2]);
    case 107: return sys_timer_create(th, (int)a[0], a[1], a[2]);
    case 108: return sys_timer_gettime(th, (int)a[0], a[1]);
    case 109: {                                                                          /* timer_getoverrun */
        ksigtimer *k = timer_of(T, (int)a[0]);
        return k ? k->last_overrun : -LX_EINVAL;
    }
    case 110: return sys_timer_settime(th, (int)a[0], (int)a[1], a[2], a[3]);
    case 111: return sys_timer_delete(th, (int)a[0]);
    case NR_prctl:
        switch ((int)a[0]) {
        case LX_PR_SET_PDEATHSIG:
            if (a[1] > LX_NSIG)
                return -LX_EINVAL;
            T->pdeath_signal = (int)a[1];
            return 0;
        case LX_PR_GET_PDEATHSIG: {
            int v = T->pdeath_signal;
            return copy_to_user(a[1], &v, 4) ? -LX_EFAULT : 0;
        }
        case LX_PR_SET_SYSCALL_USER_DISPATCH:
            return sys_sud(th, a[1], a[2], a[3], a[4]);
        }
        break;
    case NR_setpgid: {
        long r = setpgid_check(T, (int)a[0], (int)a[1]);
        if (r)
            return r;
        break;   /* sys.c sets it */
    }
    case NR_setsid:
        /* A process group's leader cannot start a session (a zombie still
         * holds its group). */
        for (task *g = k_tasks; g; g = g->next)
            if (g->state != TASK_DEAD && g->pgid == T->pid)
                return -LX_EPERM;
        break;   /* sys.c makes it */
    /* The signal mask that ppoll, pselect6 and epoll_pwait(2) wait with,
     * as sigsuspend's (k_sig_wait_mask); the wait itself is sys.c's. The
     * old mask comes back as the call returns, or after the handler that
     * interrupted it. */
    case NR_ppoll: {
        long r = k_sig_wait_mask(th, a[3], a[4], -LX_ERESTARTNOHAND);
        if (r)
            return r;
        break;
    }
    case NR_pselect6: {
        uint64_t ss[2] = {0, 0};   /* { const sigset_t *, size_t } */
        if (a[5] && copy_from_user(ss, a[5], sizeof(ss)))
            return -LX_EFAULT;
        long r = k_sig_wait_mask(th, ss[0], ss[1], -LX_ERESTARTNOHAND);
        if (r)
            return r;
        break;
    }
    case NR_epoll_pwait:
    case NR_epoll_pwait2: {
        long r = k_sig_wait_mask(th, a[4], a[5], -LX_EINTR);   /* (epoll_wait is never restarted) */
        if (r)
            return r;
        break;
    }
    }
    long r = k_sys_pidfd(th, nr, a, handled);
    if (*handled)
        return r;
    *handled = 0;
    return -LX_ENOSYS;
}

const char *k_signal_syscall_name(uint64_t nr)
{
    switch (nr) {
    case 74: return "signalfd4";
    case 95: return "waitid";
    case 102: return "getitimer";
    case 103: return "setitimer";
    case 107: return "timer_create";
    case 108: return "timer_gettime";
    case 109: return "timer_getoverrun";
    case 110: return "timer_settime";
    case 111: return "timer_delete";
    case 130: return "tkill";
    case 133: return "rt_sigsuspend";
    case 136: return "rt_sigpending";
    case 137: return "rt_sigtimedwait";
    case 138: return "rt_sigqueueinfo";
    case 139: return "rt_sigreturn";
    case 240: return "rt_tgsigqueueinfo";
    case 424: return "pidfd_send_signal";
    case 434: return "pidfd_open";
    }
    return NULL;
}
