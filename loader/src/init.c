/* SPDX-License-Identifier: MIT
 *
 * Starting pid 1 and waiting for it.
 */
#include "kernel.h"

#include <stdlib.h>
#include <string.h>

/* The directory the next pid 1 starts in, once (NULL: /): the terminal's
 * resume after a restart (quit.c) sets it before the first shell. */
const char *k_init_cwd;

int k_spawn_init(const char *path, char *const argv[], char *const envp[], fdtable *fdt)
{
    ao_lock(&k_lock);
    extern task *k_init_task;
    task *t = task_new(NULL);
    /* The first shell is pid 1; a new one after it exits is pid 1 again. */
    if (t->pid != 1 && !task_by_pid(1))
        t->pid = t->pgid = t->sid = 1;
    t->fdt = fdt;
    k_init_task = t;
    k_init_done = 0;
    t->sigact[LX_SIGPIPE].handler = LX_SIG_DFL;
    if (k_init_cwd) {
        vnode *d = NULL;
        if (!vfs_lookup(t, LX_AT_FDCWD, k_init_cwd, 1, &d) && LX_S_ISDIR(d->mode)) {
            vn_put(t->cwd);
            t->cwd = d;
        } else {
            klog("resume: %s is not a directory any more: the shell starts in /", k_init_cwd);
            if (d)
                vn_put(d);
        }
        k_init_cwd = NULL;
    }
    /* A shell that cannot start must not stay behind as a process with no
     * thread: the quit would wait for it to end, forever. */
    ao_thread *th = k_thread_alloc();
    long rc = th ? 0 : -LX_ENOMEM;
    if (th) {
        th->task = t;
        th->tid = t->pid;
        rc = k_execve(th, path, argv, envp);
    }
    if (!rc) {
        t->nthreads = 1;
        if (k_thread_start(th, t))
            rc = -LX_EAGAIN;
    }
    if (rc) {
        klog("cannot start %s: error %ld", path, rc);
        t->nthreads = 0;
        task_exit(t, LX_SIGKILL);
        t->state = TASK_DEAD;
        k_thread_free(th);
        ao_unlock(&k_lock);
        return (int)rc;
    }
    ao_unlock(&k_lock);
    return 0;
}

/* Waits until pid 1 is gone; returns its wait status. */
int k_wait_init(void)
{
    ao_lock(&k_lock);
    while (!k_init_done)
        kcond_wait(&k_init_cv, -1);
    int s = k_init_exit;
    ao_unlock(&k_lock);
    return s;
}

int k_init(void)
{
    ao_lock_init(&k_lock);
    kcond_init(&k_init_cv);
    k_signal_init();
    return 0;
}
