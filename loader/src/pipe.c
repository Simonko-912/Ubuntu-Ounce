/* SPDX-License-Identifier: MIT
 *
 * Pipes, eventfd, and poll/select over the files that can wait (pipes,
 * eventfds, sockets, the console).
 *
 * A pipe's buffer grows instead of blocking the writer (up to 64 MiB):
 * with fork run as vfork (proc.c), a child that writes into a pipe before
 * execve must never wait for its parent to read.
 */
#include "kernel.h"
#include "syscalls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PIPE_MAX (64u << 20)

typedef struct kpipe {
    uint8_t *buf;
    size_t head, len, cap;
    int readers, writers;
    kcond_t cv;
} kpipe;

/* Every waiter in poll/select sleeps here and is woken on any change. */
static kcond_t g_poll_cv;
static int g_poll_init;

void k_poll_init(void)
{
    if (!g_poll_init) {
        kcond_init(&g_poll_cv);
        g_poll_init = 1;
    }
}

static void poll_wake(void)
{
    if (g_poll_init)
        kcond_broadcast(&g_poll_cv);
}

void k_poll_wake(void) { poll_wake(); }

int k_poll_sleep(int64_t timeout_ns)
{
    k_poll_init();
    return kcond_wait(&g_poll_cv, timeout_ns);
}

static const fops pipe_fops;

/* A fork child runs before its parent (proc.c), so it must not wait for a
 * file that only its suspended ancestors can write: they cannot run until
 * it calls execve or exits.
 *   - bash's job control does this with a pipe (its pgrp_pipe: the child
 *     reads until the parent closes the other end): for the child, the
 *     ancestors' write ends are as good as closed (pipe_read: end of file);
 *   - Qt's forkfd (every QProcess start) with an eventfd: the child reads
 *     it until the parent, back from fork, writes it (ev_read: the read
 *     returns at once).
 * The file is (ops, priv): the pipe or eventfd any of whose descriptors
 * may write it. The child itself is no writer while it waits here, unless
 * it has threads of its own that might write meanwhile (a fork child that
 * never runs execve may start some: Kate's daemon()). */
static int only_suspended_writers(const fops *ops, const void *priv)
{
    task *self = k_task();
    if (!self || !self->fork_parent)
        return 0;
    int any = 0;
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING || !t->fdt || (t == self && self->nthreads <= 1))
            continue;
        int holds = 0;
        for (int i = 0; i < K_MAX_FDS && !holds; i++) {
            kfile *f = t->fdt->fd[i];
            holds = f && f->ops == ops && f->priv == priv && (f->flags & LX_O_ACCMODE) != LX_O_RDONLY;
        }
        if (!holds)
            continue;
        int ancestor = 0;
        for (task *a = self->fork_parent; a && !ancestor; a = a->fork_parent)
            ancestor = a == t;
        if (!ancestor)
            return 0;
        any = 1;
    }
    return any;
}

static long pipe_read(kfile *f, void *buf, size_t len)
{
    kpipe *p = f->priv;
    while (!p->len) {
        if (!p->writers || only_suspended_writers(&pipe_fops, p))
            return 0;
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        /* In slices, so that a kill (shutdown, Ctrl-C) reaches a reader. */
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;   /* (a signal: restarted after an SA_RESTART handler) */
        kcond_wait(&p->cv, 200000000);
    }
    size_t n = len < p->len ? len : p->len;
    memcpy(buf, p->buf + p->head, n);
    p->head += n;
    p->len -= n;
    if (!p->len)
        p->head = 0;
    kcond_broadcast(&p->cv);
    poll_wake();
    return (long)n;
}

static long pipe_write(kfile *f, const void *buf, size_t len)
{
    kpipe *p = f->priv;
    if (!p->readers)
        return -LX_EPIPE;
    if (p->head + p->len + len > p->cap) {
        if (p->head) {
            memmove(p->buf, p->buf + p->head, p->len);
            p->head = 0;
        }
        if (p->len + len > p->cap) {
            if (p->len + len > PIPE_MAX)
                return f->flags & LX_O_NONBLOCK ? -LX_EAGAIN : -LX_ENOSPC;
            size_t cap = p->cap ? p->cap : 65536;
            while (cap < p->len + len)
                cap *= 2;
            uint8_t *b = realloc(p->buf, cap);
            if (!b)
                return -LX_ENOMEM;
            p->buf = b;
            p->cap = cap;
        }
    }
    memcpy(p->buf + p->head + p->len, buf, len);
    p->len += len;
    kcond_broadcast(&p->cv);
    poll_wake();
    return (long)len;
}

static int pipe_poll(kfile *f)
{
    kpipe *p = f->priv;
    int r = 0;
    if ((f->flags & LX_O_ACCMODE) == LX_O_RDONLY) {
        if (p->len)
            r |= LX_POLLIN;
        if (!p->writers)
            r |= LX_POLLHUP;
    } else {
        r |= p->readers ? LX_POLLOUT : LX_POLLERR;
    }
    return r;
}

static long pipe_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    kpipe *p = f->priv;
    if (req == LX_FIONREAD) {
        int n = (int)p->len;
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    return -LX_ENOTTY;
}

static void pipe_close(kfile *f)
{
    kpipe *p = f->priv;
    if ((f->flags & LX_O_ACCMODE) == LX_O_RDONLY)
        p->readers--;
    else
        p->writers--;
    kcond_broadcast(&p->cv);
    poll_wake();
    if (!p->readers && !p->writers) {
        free(p->buf);
        free(p);
    }
}

static const fops pipe_fops = {
    .read = pipe_read,
    .write = pipe_write,
    .ioctl = pipe_ioctl,
    .poll = pipe_poll,
    .close = pipe_close,
};

long sys_pipe2(task *T, uint64_t ufds, int flags)
{
    if (flags & ~(LX_O_CLOEXEC | LX_O_NONBLOCK | 0x4000 /* O_DIRECT */))
        return -LX_EINVAL;
    kpipe *p = calloc(1, sizeof(*p));
    kcond_init(&p->cv);
    p->readers = p->writers = 1;
    int extra = flags & LX_O_NONBLOCK;
    kfile *r = kfile_new(&pipe_fops, LX_O_RDONLY | extra);
    kfile *w = kfile_new(&pipe_fops, LX_O_WRONLY | extra);
    r->priv = w->priv = p;
    snprintf(r->path, sizeof(r->path), "pipe:[%lu]", (unsigned long)((uintptr_t)p >> 4) & 0xffffff);
    memcpy(w->path, r->path, sizeof(w->path));
    int fr = fd_install(T, r, 0, flags & LX_O_CLOEXEC);
    if (fr < 0) {
        kfile_put(w);
        return fr;
    }
    int fw = fd_install(T, w, 0, flags & LX_O_CLOEXEC);
    if (fw < 0) {
        sys_close(T, fr);
        return fw;
    }
    int fds[2] = {fr, fw};
    if (copy_to_user(ufds, fds, sizeof(fds))) {
        sys_close(T, fr);
        sys_close(T, fw);
        return -LX_EFAULT;
    }
    return 0;
}

/* ---- eventfd ----------------------------------------------------------- */

typedef struct {
    uint64_t count;
    int semaphore;
} kevent;

static const fops event_fops;

static long ev_read(kfile *f, void *buf, size_t len)
{
    kevent *e = f->priv;
    if (len < 8)
        return -LX_EINVAL;
    while (!e->count) {
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        /* Qt's fork handshake (forkfd): the child waits here until its
         * parent, back from fork, writes the eventfd, and the parent cannot
         * run before the child calls execve or exits. The child gets a
         * count of 1 at once (forkfd's child ignores the value); the
         * parent's write later only raises a count nobody reads. */
        if (only_suspended_writers(&event_fops, e)) {
            uint64_t one = 1;
            memcpy(buf, &one, 8);
            return 8;
        }
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;
        k_poll_sleep(200000000);
    }
    uint64_t v = e->semaphore ? 1 : e->count;
    e->count -= v;
    memcpy(buf, &v, 8);
    poll_wake();
    return 8;
}

static long ev_write(kfile *f, const void *buf, size_t len)
{
    kevent *e = f->priv;
    uint64_t v;
    if (len < 8)
        return -LX_EINVAL;
    memcpy(&v, buf, 8);
    if (v == ~0ULL)
        return -LX_EINVAL;
    while (e->count + v < e->count || e->count + v == ~0ULL) {   /* it would overflow */
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;
        k_poll_sleep(200000000);
    }
    e->count += v;
    poll_wake();
    return 8;
}

static int ev_poll(kfile *f)
{
    kevent *e = f->priv;
    return (e->count ? LX_POLLIN : 0) | (e->count < ~0ULL - 1 ? LX_POLLOUT : 0);
}

static void ev_close(kfile *f) { free(f->priv); }

static const fops event_fops = {
    .read = ev_read,
    .write = ev_write,
    .poll = ev_poll,
    .close = ev_close,
};

long sys_eventfd2(task *T, unsigned initval, int flags)
{
    if (flags & ~(LX_EFD_SEMAPHORE | LX_EFD_NONBLOCK | LX_EFD_CLOEXEC))
        return -LX_EINVAL;
    kevent *e = calloc(1, sizeof(*e));
    if (!e)
        return -LX_ENOMEM;
    e->count = initval;
    e->semaphore = flags & LX_EFD_SEMAPHORE;
    kfile *f = kfile_new(&event_fops, LX_O_RDWR | (flags & LX_EFD_NONBLOCK));
    f->priv = e;
    snprintf(f->path, sizeof(f->path), "anon_inode:[eventfd]");
    return fd_install(T, f, 0, flags & LX_EFD_CLOEXEC);
}

/* ---- timerfd ----------------------------------------------------------- */

/* A timer as a file (timerfd_create): readable once it has expired, and a
 * read gives how many times it has since the last one. Expirations are
 * counted when someone looks (a read, a poll), from the clock. The poll,
 * select and epoll waits below sleep no longer than until the soonest
 * armed timer (timer_slice), so they see one expire on time. Rust's async
 * I/O (glycin, zbus) uses one for its timeouts. */
typedef struct ktimer {
    int clock;              /* CLOCK_REALTIME, or a monotonic one */
    uint64_t next;          /* when it expires next, on its clock; 0: disarmed */
    uint64_t interval;      /* ns; 0: once */
    uint64_t ticks;         /* expirations not read yet */
    struct ktimer *prev_t, *next_t;
} ktimer;

static ktimer *g_timers;    /* every timerfd (k_lock) */

/* (lx_itimerspec: lx_abi.h) */

static uint64_t tm_now(const ktimer *t) { return t->clock == 0 || t->clock == 8 ? k_realtime_ns() : k_now_ns(); }

static void tm_update(ktimer *t)
{
    if (!t->next)
        return;
    uint64_t now = tm_now(t);
    if (now < t->next)
        return;
    if (t->interval) {
        uint64_t n = (now - t->next) / t->interval + 1;
        t->ticks += n;
        t->next += n * t->interval;
    } else {
        t->ticks++;
        t->next = 0;
    }
}

/* How long a wait of `left` ns (< 0: none) may sleep before the soonest
 * armed timer expires. */
static int64_t timer_slice(int64_t left)
{
    for (ktimer *t = g_timers; t; t = t->next_t) {
        if (!t->next)
            continue;
        uint64_t now = tm_now(t);
        int64_t d = t->next > now ? (int64_t)(t->next - now) : 0;
        if (left < 0 || d < left)
            left = d;
    }
    return left;
}

static long tm_read(kfile *f, void *buf, size_t len)
{
    ktimer *t = f->priv;
    if (len < 8)
        return -LX_EINVAL;
    for (;;) {
        tm_update(t);
        if (t->ticks)
            break;
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;
        k_poll_sleep(timer_slice(200000000));
    }
    memcpy(buf, &t->ticks, 8);
    t->ticks = 0;
    return 8;
}

static int tm_poll(kfile *f)
{
    ktimer *t = f->priv;
    tm_update(t);
    return t->ticks ? LX_POLLIN : 0;
}

static void tm_close(kfile *f)
{
    ktimer *t = f->priv;
    if (t->prev_t)
        t->prev_t->next_t = t->next_t;
    else
        g_timers = t->next_t;
    if (t->next_t)
        t->next_t->prev_t = t->prev_t;
    free(t);
}

static const fops timer_fops = {
    .read = tm_read,
    .poll = tm_poll,
    .close = tm_close,
};

long sys_timerfd_create(task *T, int clock, int flags)
{
    if (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9)
        return -LX_EINVAL;   /* REALTIME, MONOTONIC, BOOTTIME and the two _ALARM */
    if (flags & ~(LX_O_NONBLOCK | LX_O_CLOEXEC))
        return -LX_EINVAL;
    ktimer *t = calloc(1, sizeof(*t));
    if (!t)
        return -LX_ENOMEM;
    t->clock = clock;
    t->next_t = g_timers;
    if (g_timers)
        g_timers->prev_t = t;
    g_timers = t;
    kfile *f = kfile_new(&timer_fops, LX_O_RDONLY | (flags & LX_O_NONBLOCK));
    f->priv = t;
    snprintf(f->path, sizeof(f->path), "anon_inode:[timerfd]");
    return fd_install(T, f, 0, flags & LX_O_CLOEXEC);
}

static ktimer *timer_of(task *T, int fd, kfile **out)
{
    kfile *f = fd_get(T, fd);
    if (f && f->ops != &timer_fops) {
        kfile_put(f);
        f = NULL;
    }
    *out = f;
    return f ? f->priv : NULL;
}

static uint64_t ts_ns(const lx_timespec *ts) { return (uint64_t)ts->tv_sec * 1000000000ULL + (uint64_t)ts->tv_nsec; }

static void ns_ts(uint64_t ns, lx_timespec *ts)
{
    ts->tv_sec = (int64_t)(ns / 1000000000ULL);
    ts->tv_nsec = (int64_t)(ns % 1000000000ULL);
}

static void tm_current(ktimer *t, lx_itimerspec *cur)
{
    tm_update(t);
    uint64_t now = tm_now(t);
    ns_ts(t->interval, &cur->it_interval);
    ns_ts(t->next && t->next > now ? t->next - now : (t->next ? 1 : 0), &cur->it_value);
}

long sys_timerfd_settime(task *T, int fd, int flags, uint64_t unew, uint64_t uold)
{
    kfile *f;
    ktimer *t = timer_of(T, fd, &f);
    if (!t)
        return f ? -LX_EINVAL : -LX_EBADF;
    lx_itimerspec nv, old;
    long r = 0;
    if (flags & ~3)   /* TFD_TIMER_ABSTIME 1, TFD_TIMER_CANCEL_ON_SET 2 (no clock is ever set here) */
        r = -LX_EINVAL;
    else if (copy_from_user(&nv, unew, sizeof(nv)))
        r = -LX_EFAULT;
    else if (nv.it_value.tv_nsec < 0 || nv.it_value.tv_nsec >= 1000000000 || nv.it_interval.tv_nsec < 0 ||
             nv.it_interval.tv_nsec >= 1000000000 || nv.it_value.tv_sec < 0 || nv.it_interval.tv_sec < 0)
        r = -LX_EINVAL;
    if (!r) {
        tm_current(t, &old);
        uint64_t v = ts_ns(&nv.it_value);
        t->ticks = 0;
        t->interval = ts_ns(&nv.it_interval);
        if (!v)
            t->next = 0;
        else
            t->next = (flags & 1) ? (v ? v : 1) : tm_now(t) + v;
        poll_wake();   /* waiters look at the soonest deadline again */
        if (uold && copy_to_user(uold, &old, sizeof(old)))
            r = -LX_EFAULT;
    }
    kfile_put(f);
    return r;
}

long sys_timerfd_gettime(task *T, int fd, uint64_t ucur)
{
    kfile *f;
    ktimer *t = timer_of(T, fd, &f);
    if (!t)
        return f ? -LX_EINVAL : -LX_EBADF;
    lx_itimerspec cur;
    tm_current(t, &cur);
    long r = copy_to_user(ucur, &cur, sizeof(cur)) ? -LX_EFAULT : 0;
    kfile_put(f);
    return r;
}

/* ---- poll ---------------------------------------------------------------- */

static int file_ready(kfile *f) { return f->ops && f->ops->poll ? f->ops->poll(f) : LX_POLLIN | LX_POLLOUT; }

/* What f has of events now; when none, tell f that a poll will wait for
 * them (sockets: the network watcher starts watching). */
static int file_check(kfile *f, int events)
{
    int r = file_ready(f);
    if (!(r & (events | LX_POLLERR | LX_POLLHUP | LX_POLLNVAL)) && f->ops && f->ops->poll_arm)
        f->ops->poll_arm(f, events);
    return r;
}

long sys_ppoll(ao_thread *th, uint64_t ufds, unsigned nfds, uint64_t uts, int is_ms)
{
    k_poll_init();
    if (nfds > 4096)
        return -LX_EINVAL;
    lx_pollfd *fds = malloc(sizeof(lx_pollfd) * (nfds ? nfds : 1));
    if (nfds && copy_from_user(fds, ufds, sizeof(lx_pollfd) * nfds)) {
        free(fds);
        return -LX_EFAULT;
    }
    int64_t timeout = -1;
    if (is_ms) {
        timeout = (int64_t)uts < 0 ? -1 : (int64_t)uts * 1000000LL;
    } else if (uts) {
        lx_timespec ts;
        if (copy_from_user(&ts, uts, sizeof(ts))) {
            free(fds);
            return -LX_EFAULT;
        }
        timeout = ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }
    uint64_t deadline = timeout >= 0 ? k_now_ns() + (uint64_t)timeout : 0;
    int n;
    for (;;) {
        n = 0;
        for (unsigned i = 0; i < nfds; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0)
                continue;
            kfile *f = fd_get(th->task, fds[i].fd);
            if (!f) {
                fds[i].revents = LX_POLLNVAL;
                n++;
                continue;
            }
            int r = file_check(f, fds[i].events);
            kfile_put(f);
            fds[i].revents = (int16_t)(r & (fds[i].events | LX_POLLERR | LX_POLLHUP | LX_POLLNVAL));
            if (fds[i].revents)
                n++;
        }
        if (n || timeout == 0)
            break;
        if (k_signal_interrupts(th)) {
            n = -LX_ERESTARTNOHAND;   /* (made again when no handler runs: ksignal.c) */
            break;
        }
        int64_t left = -1;
        if (timeout > 0) {
            uint64_t now = k_now_ns();
            if (now >= deadline)
                break;
            left = (int64_t)(deadline - now);
        }
        /* Wake at least every 50 ms: the console's input is polled. */
        kcond_wait(&g_poll_cv, timer_slice(left < 0 || left > 50000000 ? 50000000 : left));
    }
    if (n >= 0 && nfds && copy_to_user(ufds, fds, sizeof(lx_pollfd) * nfds))
        n = -LX_EFAULT;
    free(fds);
    /* Linux's ppoll leaves the time not slept in its timeout: a call made
     * again after a signal waits only that long. */
    if (!is_ms && uts && timeout > 0) {
        uint64_t now = k_now_ns();
        uint64_t left = deadline > now ? deadline - now : 0;
        lx_timespec rem = {(int64_t)(left / 1000000000ULL), (int64_t)(left % 1000000000ULL)};
        if (copy_to_user(uts, &rem, sizeof(rem)) && n == -LX_ERESTARTNOHAND)
            n = -LX_EINTR;
    }
    return n;
}

long sys_pselect6(ao_thread *th, int nfds, uint64_t ur, uint64_t uw, uint64_t ue, uint64_t uts)
{
    if (nfds < 0 || nfds > 1024)
        return -LX_EINVAL;
    uint64_t rs[16] = {0}, ws[16] = {0}, es[16] = {0};
    size_t bytes = (size_t)((nfds + 63) / 64) * 8;
    if ((ur && copy_from_user(rs, ur, bytes)) || (uw && copy_from_user(ws, uw, bytes)) ||
        (ue && copy_from_user(es, ue, bytes)))
        return -LX_EFAULT;
    lx_pollfd pf[1024];
    int map[1024], k = 0;
    for (int fd = 0; fd < nfds; fd++) {
        int ev = 0;
        if (rs[fd / 64] >> (fd % 64) & 1)
            ev |= LX_POLLIN;
        if (ws[fd / 64] >> (fd % 64) & 1)
            ev |= LX_POLLOUT;
        if (es[fd / 64] >> (fd % 64) & 1)
            ev |= LX_POLLPRI;
        if (ev) {
            pf[k] = (lx_pollfd){fd, (int16_t)ev, 0};
            map[k++] = fd;
        }
    }
    /* Poll on a kernel copy: give ppoll a guest-free path. */
    lx_timespec ts;
    int64_t timeout_ms = -1;
    if (uts) {
        if (copy_from_user(&ts, uts, sizeof(ts)))
            return -LX_EFAULT;
        timeout_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    }
    extern long k_poll_kernel(ao_thread * th, lx_pollfd * fds, unsigned n, int64_t timeout_ms);
    uint64_t t0 = k_now_ns();
    long n = k_poll_kernel(th, pf, (unsigned)k, timeout_ms);
    /* Linux's pselect6 leaves the time not slept in its timeout (as
     * ppoll): a call made again after a signal waits only that long. */
    if (uts && (ts.tv_sec || ts.tv_nsec)) {
        uint64_t all = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec, spent = k_now_ns() - t0;
        uint64_t left = all > spent ? all - spent : 0;
        lx_timespec rem = {(int64_t)(left / 1000000000ULL), (int64_t)(left % 1000000000ULL)};
        if (copy_to_user(uts, &rem, sizeof(rem)) && n == -LX_ERESTARTNOHAND)
            n = -LX_EINTR;
    }
    if (n < 0)
        return n;
    memset(rs, 0, sizeof(rs));
    memset(ws, 0, sizeof(ws));
    memset(es, 0, sizeof(es));
    int count = 0;
    for (int i = 0; i < k; i++) {
        int fd = map[i];
        if (pf[i].revents & (LX_POLLIN | LX_POLLHUP | LX_POLLERR)) {
            if (pf[i].events & LX_POLLIN) {
                rs[fd / 64] |= 1ULL << (fd % 64);
                count++;
            }
        }
        if ((pf[i].revents & (LX_POLLOUT | LX_POLLERR)) && (pf[i].events & LX_POLLOUT)) {
            ws[fd / 64] |= 1ULL << (fd % 64);
            count++;
        }
    }
    if ((ur && copy_to_user(ur, rs, bytes)) || (uw && copy_to_user(uw, ws, bytes)) ||
        (ue && copy_to_user(ue, es, bytes)))
        return -LX_EFAULT;
    return count;
}

/* poll over a kernel array (select). */
long k_poll_kernel(ao_thread *th, lx_pollfd *fds, unsigned nfds, int64_t timeout_ms)
{
    k_poll_init();
    uint64_t deadline = timeout_ms >= 0 ? k_now_ns() + (uint64_t)timeout_ms * 1000000ULL : 0;
    for (;;) {
        int n = 0;
        for (unsigned i = 0; i < nfds; i++) {
            kfile *f = fd_get(th->task, fds[i].fd);
            if (!f) {
                return -LX_EBADF;
            }
            int r = file_check(f, fds[i].events);
            kfile_put(f);
            fds[i].revents = (int16_t)(r & (fds[i].events | LX_POLLERR | LX_POLLHUP));
            if (fds[i].revents)
                n++;
        }
        if (n || timeout_ms == 0)
            return n;
        if (k_signal_interrupts(th))
            return -LX_ERESTARTNOHAND;   /* (made again when no handler runs: ksignal.c) */
        int64_t left = -1;
        if (timeout_ms > 0) {
            uint64_t now = k_now_ns();
            if (now >= deadline)
                return 0;
            left = (int64_t)(deadline - now);
        }
        kcond_wait(&g_poll_cv, timer_slice(left < 0 || left > 50000000 ? 50000000 : left));
    }
}

/* ---- epoll ---------------------------------------------------------------- *
 * A set of registrations (a descriptor and its file), checked the way poll
 * checks its descriptors. An item holds a reference to its file; one whose
 * descriptor no longer names that file in the caller's table is dropped,
 * which is what closing the descriptor does on Linux (unless it was dup'd).
 *
 * Level-triggered, as on Linux. EPOLLET reports POLLOUT, POLLHUP, POLLERR
 * and POLLRDHUP when they become true, not again while they stay true, and
 * input whenever there is some: no edge is missed and, at worst, a wakeup
 * comes that a Linux kernel would not give (programs that use EPOLLET read
 * until EAGAIN). EPOLLONESHOT disables an item after one report, until
 * EPOLL_CTL_MOD. */

typedef struct epitem {
    struct epitem *next;
    int fd;
    kfile *file;
    uint32_t events;
    uint64_t data;
    uint32_t seen;      /* EPOLLET: the edge-reported bits true at the last check */
    int disabled;       /* EPOLLONESHOT fired */
} epitem;

typedef struct {
    epitem *items;
    int depth;          /* checks in progress through this set (an epoll in an epoll) */
} kepoll;

#define EP_EDGE (LX_POLLOUT | LX_POLLWRNORM | LX_POLLHUP | LX_POLLERR | LX_POLLRDHUP)
#define EP_FLAGS (LX_EPOLLET | LX_EPOLLONESHOT | LX_EPOLLEXCLUSIVE | LX_EPOLLWAKEUP)

static const fops epoll_fops;

/* What an item has ready now. arm: tell its file that a wait will follow;
 * commit: EPOLLET's record of what was true is updated (an epoll_wait). */
static uint32_t ep_check(epitem *it, int arm, int commit)
{
    int want = (int)(it->events & ~EP_FLAGS);
    int r = arm ? file_check(it->file, want) : file_ready(it->file);
    uint32_t ev = (uint32_t)r & ((uint32_t)want | LX_POLLERR | LX_POLLHUP);
    if (it->events & LX_EPOLLET) {
        uint32_t edge = ev & EP_EDGE;
        uint32_t fresh = edge & ~it->seen;
        if (commit)
            it->seen = edge;
        ev = (ev & ~(uint32_t)EP_EDGE) | fresh;
    }
    return ev;
}

static void ep_free(epitem *it)
{
    kfile_put(it->file);
    free(it);
}

static int epoll_poll(kfile *f)
{
    kepoll *ep = f->priv;
    if (ep->depth > 4)
        return 0;
    ep->depth++;
    int r = 0;
    for (epitem *it = ep->items; it && !r; it = it->next)
        if (!it->disabled && ep_check(it, 0, 0))
            r = LX_POLLIN | LX_POLLRDNORM;
    ep->depth--;
    return r;
}

static void epoll_poll_arm(kfile *f, int events)
{
    (void)events;
    kepoll *ep = f->priv;
    if (ep->depth > 4)
        return;
    ep->depth++;
    for (epitem *it = ep->items; it; it = it->next)
        if (!it->disabled)
            ep_check(it, 1, 0);
    ep->depth--;
}

static void epoll_close(kfile *f)
{
    kepoll *ep = f->priv;
    while (ep->items) {
        epitem *it = ep->items;
        ep->items = it->next;
        ep_free(it);
    }
    free(ep);
}

static const fops epoll_fops = {
    .poll = epoll_poll,
    .close = epoll_close,
    .poll_arm = epoll_poll_arm,
};

/* Does the set in f reach target (directly or through nested sets)? */
static int ep_reaches(kfile *f, kfile *target, int depth)
{
    if (f == target)
        return 1;
    if (f->ops != &epoll_fops || depth > 5)
        return depth > 5;
    for (epitem *it = ((kepoll *)f->priv)->items; it; it = it->next)
        if (ep_reaches(it->file, target, depth + 1))
            return 1;
    return 0;
}

long sys_epoll_create1(task *T, int flags)
{
    if (flags & ~LX_EPOLL_CLOEXEC)
        return -LX_EINVAL;
    kepoll *ep = calloc(1, sizeof(*ep));
    if (!ep)
        return -LX_ENOMEM;
    kfile *f = kfile_new(&epoll_fops, LX_O_RDWR);
    f->priv = ep;
    snprintf(f->path, sizeof(f->path), "anon_inode:[eventpoll]");
    return fd_install(T, f, 0, flags & LX_EPOLL_CLOEXEC);
}

long sys_epoll_ctl(task *T, int epfd, int op, int fd, uint64_t uev)
{
    lx_epoll_event e;
    memset(&e, 0, sizeof(e));
    if (op != LX_EPOLL_CTL_DEL && copy_from_user(&e, uev, sizeof(e)))
        return -LX_EFAULT;
    kfile *ef = fd_get(T, epfd);
    if (!ef)
        return -LX_EBADF;
    kfile *tf = fd_get(T, fd);
    if (!tf) {
        kfile_put(ef);
        return -LX_EBADF;
    }
    long r = 0;
    if (ef->ops != &epoll_fops || ef == tf) {
        r = -LX_EINVAL;
    } else if (tf->vn && (LX_S_ISREG(tf->vn->mode) || LX_S_ISDIR(tf->vn->mode))) {
        r = -LX_EPERM;   /* files on disk are always ready: Linux refuses them */
    } else {
        kepoll *ep = ef->priv;
        epitem **pp = &ep->items, **found = NULL;
        while (*pp) {
            epitem *it = *pp;
            if (it->fd == fd && it->file != tf) {
                *pp = it->next;   /* the descriptor was closed and reused */
                ep_free(it);
                continue;
            }
            if (it->fd == fd)
                found = pp;
            pp = &it->next;
        }
        switch (op) {
        case LX_EPOLL_CTL_ADD:
            if (found) {
                r = -LX_EEXIST;
            } else if (tf->ops == &epoll_fops && ep_reaches(tf, ef, 0)) {
                r = -LX_ELOOP;
            } else {
                epitem *it = calloc(1, sizeof(*it));
                if (!it) {
                    r = -LX_ENOMEM;
                    break;
                }
                it->fd = fd;
                it->file = kfile_get(tf);
                it->events = e.events;
                it->data = e.data;
                *pp = it;   /* the end of the list */
            }
            break;
        case LX_EPOLL_CTL_MOD:
            if (!found) {
                r = -LX_ENOENT;
            } else {
                (*found)->events = e.events;
                (*found)->data = e.data;
                (*found)->disabled = 0;
                (*found)->seen = 0;
            }
            break;
        case LX_EPOLL_CTL_DEL:
            if (!found) {
                r = -LX_ENOENT;
            } else {
                epitem *it = *found;
                *found = it->next;
                ep_free(it);
            }
            break;
        default:
            r = -LX_EINVAL;
        }
    }
    kfile_put(tf);
    kfile_put(ef);
    if (!r)
        poll_wake();   /* a waiter may have something to report now */
    return r;
}

static long ep_wait(ao_thread *th, int epfd, uint64_t uev, int maxevents, int64_t timeout_ns)
{
    task *T = th->task;
    if (maxevents <= 0 || maxevents > 65536)
        return -LX_EINVAL;
    kfile *f = fd_get(T, epfd);
    if (!f)
        return -LX_EBADF;
    if (f->ops != &epoll_fops) {
        kfile_put(f);
        return -LX_EINVAL;
    }
    lx_epoll_event *buf = malloc(sizeof(*buf) * (size_t)maxevents);
    if (!buf) {
        kfile_put(f);
        return -LX_ENOMEM;
    }
    kepoll *ep = f->priv;
    k_poll_init();
    uint64_t deadline = timeout_ns > 0 ? k_now_ns() + (uint64_t)timeout_ns : 0;
    long n;
    for (;;) {
        if (!T->fdt)
            return -LX_EINTR;   /* the process ended while this thread waited */
        n = 0;
        epitem *last = NULL;
        for (epitem **pp = &ep->items; *pp && n < maxevents;) {
            epitem *it = *pp;
            if (it->fd < 0 || it->fd >= K_MAX_FDS || T->fdt->fd[it->fd] != it->file) {
                *pp = it->next;   /* its descriptor was closed */
                ep_free(it);
                continue;
            }
            if (!it->disabled) {
                uint32_t ev = ep_check(it, 1, 1);
                if (ev) {
                    buf[n].events = ev;
                    buf[n].pad = 0;
                    buf[n].data = it->data;
                    n++;
                    last = it;
                    if (it->events & LX_EPOLLONESHOT)
                        it->disabled = 1;
                }
            }
            pp = &it->next;
        }
        if (n == maxevents && last && last->next) {
            /* The rest go first next time: none waits behind busy ones. */
            epitem *head = ep->items, *tail = last->next;
            while (tail->next)
                tail = tail->next;
            ep->items = last->next;
            last->next = NULL;
            tail->next = head;
        }
        if (n || timeout_ns == 0)
            break;
        if (k_signal_interrupts(th)) {
            n = -LX_EINTR;   /* (epoll_wait is never restarted) */
            break;
        }
        int64_t left = 50000000;   /* look again at least every 50 ms, as poll does */
        if (timeout_ns > 0) {
            uint64_t now = k_now_ns();
            if (now >= deadline)
                break;
            if ((int64_t)(deadline - now) < left)
                left = (int64_t)(deadline - now);
        }
        kcond_wait(&g_poll_cv, timer_slice(left));
    }
    if (n > 0 && copy_to_user(uev, buf, sizeof(*buf) * (size_t)n))
        n = -LX_EFAULT;
    free(buf);
    kfile_put(f);
    return n;
}

long sys_epoll_pwait(ao_thread *th, int epfd, uint64_t uev, int maxevents, int timeout_ms)
{
    return ep_wait(th, epfd, uev, maxevents, timeout_ms < 0 ? -1 : (int64_t)timeout_ms * 1000000LL);
}

long sys_epoll_pwait2(ao_thread *th, int epfd, uint64_t uev, int maxevents, uint64_t uts)
{
    int64_t timeout = -1;
    if (uts) {
        lx_timespec ts;
        if (copy_from_user(&ts, uts, sizeof(ts)))
            return -LX_EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000)
            return -LX_EINVAL;
        timeout = ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }
    return ep_wait(th, epfd, uev, maxevents, timeout);
}
