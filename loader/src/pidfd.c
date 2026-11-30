/* SPDX-License-Identifier: MIT
 *
 * Process file descriptors (pidfds): a file that stands for a process, for
 * the programs that learn of a child's end without SIGCHLD: Qt's QProcess
 * (forkfd takes this path once waitid(P_PIDFD, INT_MAX) says EBADF), GLib's
 * child watches (pidfd_open first), systemd's tools.
 *
 *   - pidfd_open(pid, flags) and clone's CLONE_PIDFD (proc.c) make one,
 *     close-on-exec as on Linux;
 *   - it polls POLLIN once its process has ended (a zombie), and POLLHUP
 *     too once it has been reaped; task_exit wakes the pollers
 *     (k_signal_task_exit's k_poll_wake);
 *   - waitid(P_PIDFD, fd) waits for its process (proc.c), with WNOHANG
 *     when the file is non-blocking;
 *   - pidfd_send_signal(fd, sig, info, 0) signals it as kill does.
 * It keeps the pid, not the task: pids are never given out twice here
 * (proc.c counts them up), and a pid no process has any more was reaped.
 * read and write give EINVAL, as on Linux.
 */
#include "kernel.h"
#include "syscalls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int pid;
} kpidfd;

static const fops pidfd_fops;

/* Its process, a zombie too; NULL once reaped. */
static task *target_of(const kpidfd *p)
{
    for (task *t = k_tasks; t; t = t->next)
        if (t->pid == p->pid)
            return t->state == TASK_DEAD ? NULL : t;
    return NULL;
}

static long pfd_read(kfile *f, void *buf, size_t len)
{
    (void)f, (void)buf, (void)len;
    return -LX_EINVAL;
}

static long pfd_write(kfile *f, const void *buf, size_t len)
{
    (void)f, (void)buf, (void)len;
    return -LX_EINVAL;
}

static int pfd_poll(kfile *f)
{
    task *t = target_of(f->priv);
    if (!t)
        return LX_POLLIN | LX_POLLRDNORM | LX_POLLHUP;
    return t->state == TASK_ZOMBIE ? LX_POLLIN | LX_POLLRDNORM : 0;
}

static void pfd_close(kfile *f) { free(f->priv); }

static const fops pidfd_fops = {.read = pfd_read, .write = pfd_write, .poll = pfd_poll, .close = pfd_close};

int k_pidfd_new(task *self, int pid, int flags)
{
    kpidfd *p = calloc(1, sizeof(*p));
    if (!p)
        return -LX_ENOMEM;
    p->pid = pid;
    kfile *f = kfile_new(&pidfd_fops, LX_O_RDWR | (flags & LX_O_NONBLOCK));
    f->priv = p;
    snprintf(f->path, sizeof(f->path), "anon_inode:[pidfd]");
    return fd_install(self, f, 0, 1);
}

int k_pidfd_pid(task *self, int fd, int *nonblock)
{
    kfile *f = fd_get(self, fd);
    if (!f)
        return -LX_EBADF;
    int pid = f->ops == &pidfd_fops ? ((kpidfd *)f->priv)->pid : -LX_EBADF;
    *nonblock = (f->flags & LX_O_NONBLOCK) != 0;
    kfile_put(f);
    return pid;
}

static long sys_pidfd_open(ao_thread *th, int pid, unsigned flags)
{
    if (flags & ~(unsigned)LX_PIDFD_NONBLOCK)
        return -LX_EINVAL;
    if (pid <= 0)
        return -LX_EINVAL;
    if (!task_by_pid(pid)) {
        /* a thread's id, not a process's: EINVAL, as Linux without
         * PIDFD_THREAD */
        for (ao_thread *o = k_live; o; o = o->live_next)
            if (o->tid == pid)
                return -LX_EINVAL;
        return -LX_ESRCH;
    }
    return k_pidfd_new(th->task, pid, (int)flags);
}

static long sys_pidfd_send_signal(ao_thread *th, int fd, int sig, uint64_t uinfo, unsigned flags)
{
    if (flags)
        return -LX_EINVAL;
    int nb;
    int pid = k_pidfd_pid(th->task, fd, &nb);
    if (pid < 0)
        return pid;
    task *t = task_by_pid(pid);
    if (!t)
        return -LX_ESRCH;
    if (!uinfo)
        return k_send_signal(th, t, NULL, sig, NULL);
    lx_siginfo si;
    if (copy_from_user(&si, uinfo, sizeof(si)))
        return -LX_EFAULT;
    if (si.si_signo != sig)
        return -LX_EINVAL;
    /* Only a process signalling itself may pass for the kernel or for
     * tkill (as rt_sigqueueinfo). */
    if (t != th->task && (si.si_code >= 0 || si.si_code == LX_SI_TKILL))
        return -LX_EPERM;
    si._pad = 0;
    return k_send_signal(th, t, NULL, sig, &si);
}

long k_sys_pidfd(ao_thread *th, uint64_t nr, const uint64_t a[6], int *handled)
{
    *handled = 1;
    switch (nr) {
    case NR_pidfd_open: return sys_pidfd_open(th, (int)a[0], (unsigned)a[1]);
    case 424: return sys_pidfd_send_signal(th, (int)a[0], (int)a[1], a[2], (unsigned)a[3]);   /* pidfd_send_signal */
    }
    *handled = 0;
    return -LX_ENOSYS;
}
