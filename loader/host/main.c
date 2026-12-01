/* SPDX-License-Identifier: MIT
 *
 * ubuntu-ounce on the PC: runs an Ubuntu program from an lximg root
 * file system the way the console will, under qemu-aarch64.
 *
 *   qemu-aarch64 build/host/ubuntu-ounce-host [-t] rootfs.lximg /usr/bin/bash [args...]
 *
 *   -t        log every system call
 *   -p PORT   the terminal is a TCP server on PORT (as on the console)
 *   -s DIR    save changes to the root file system in DIR (and load them)
 *   -d DIR    mount the host directory DIR at /mnt/sd
 *   -m MB     memory for Linux programs (default: 4096)
 */
#define _GNU_SOURCE
#include "kernel.h"
#include "backend.h"
#include "input.h"
#include "localterm.h"
#include "hooks.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

/* ---- the crash report -------------------------------------------------------
 * A fault in the loader (or in guest code: under qemu it is the same
 * process) prints the flight recorder (ktrace.c) before the process dies,
 * as the console's flight-N.log would show it.
 *
 * The handler runs on whatever thread faulted, wherever it was: in guest
 * code, TPIDR_EL0 is the guest's thread pointer, not bionic's, and bionic
 * reads its stack-protector canary (TPIDR_EL0 + 0x28) and errno through
 * it. A report made with the guest's would fault again and end the process
 * without a word. So the handler has no stack protector, makes its system
 * calls raw, finds the thread's context as entry.S does (by host thread
 * id) and sets the loader's TPIDR_EL0 before any other code of the loader
 * runs. A fault inside the report ends the process at once; a second
 * thread that faults meanwhile waits for the first report to end it. */
extern uint64_t ao_host_ctx_table[];
static char g_crash_text[256 << 10];
static char g_crash_line[512];
static long g_crash_tid;   /* the thread making the report */

__attribute__((no_stack_protector)) static long raw_sc(long nr, long a, long b, long c, long d)
{
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

__attribute__((no_stack_protector)) static void raw_put(const char *s, size_t n)
{
    while (n) {
        long r = raw_sc(SYS_write, 2, (long)s, (long)n, 0);
        if (r <= 0)
            return;
        s += r;
        n -= (size_t)r;
    }
}

/* g_crash_line, from pieces: text, and numbers in hex or decimal. */
static size_t g_cl;
__attribute__((no_stack_protector)) static void cl_str(const char *s)
{
    while (*s && g_cl < sizeof(g_crash_line) - 1)
        g_crash_line[g_cl++] = *s++;
}

__attribute__((no_stack_protector)) static void cl_num(uint64_t v, int hex)
{
    char b[24];
    int i = (int)sizeof(b);
    b[--i] = 0;
    do {
        unsigned d = (unsigned)(v % (hex ? 16 : 10));
        b[--i] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= hex ? 16 : 10;
    } while (v && i > 2);
    if (hex) {
        b[--i] = 'x';
        b[--i] = '0';
    }
    cl_str(b + i);
}

/* The default action, now: the report is made (or cannot be). */
__attribute__((no_stack_protector, noreturn)) static void crash_die(int sig, long tid)
{
    uint64_t act[4] = {0, 0, 0, 0};   /* SIG_DFL, no flags, no restorer, empty mask */
    raw_sc(SYS_rt_sigaction, sig, (long)act, 0, 8);
    uint64_t unblock = 1ULL << (sig - 1);
    raw_sc(SYS_rt_sigprocmask, SIG_UNBLOCK, (long)&unblock, 0, 8);
    raw_sc(SYS_tgkill, raw_sc(SYS_getpid, 0, 0, 0, 0), tid, sig, 0);
    for (;;)
        raw_sc(SYS_exit_group, 128 + sig, 0, 0, 0);
}

__attribute__((no_stack_protector)) static void on_crash(int sig, siginfo_t *si, void *ucv)
{
    long tid = raw_sc(SYS_gettid, 0, 0, 0, 0);
    long first = 0;
    if (!__atomic_compare_exchange_n(&g_crash_tid, &first, tid, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        if (first == tid)
            crash_die(sig, tid);   /* a fault in the report itself */
        for (;;) {   /* the first report ends the process */
            long ts[2] = {1, 0};
            raw_sc(SYS_nanosleep, (long)ts, 0, 0, 0);
        }
    }
    ao_thread *t = tid > 0 && tid < AO_HOST_CTX_SLOTS ? (ao_thread *)(uintptr_t)ao_host_ctx_table[tid] : NULL;
    if (t && __atomic_load_n(&t->host_tid, __ATOMIC_SEQ_CST) != tid)
        t = NULL;   /* a stale slot: this is one of the loader's own threads */
    if (t)
        __asm__ volatile("msr tpidr_el0, %0" : : "r"(t->host_tp) : "memory");
    /* From here the loader's code may run. */
    ucontext_t *uc = ucv;
    g_cl = 0;
    cl_str("\n[ubuntu-ounce] the loader died: signal ");
    cl_num((uint64_t)sig, 0);
    cl_str(" at pc ");
    cl_num(uc ? uc->uc_mcontext.pc : 0, 1);
    cl_str(", address ");
    cl_num(si ? (uint64_t)(uintptr_t)si->si_addr : 0, 1);
    cl_str(", host thread ");
    cl_num((uint64_t)tid, 0);
    if (t) {
        cl_str(" (guest thread ");
        cl_num((uint64_t)t->tid, 0);
        if (t->task) {
            cl_str(" of pid ");
            cl_num((uint64_t)t->task->pid, 0);
            cl_str(", ");
            cl_str(t->task->comm);
        }
        cl_str(t->in_kernel ? ", in the loader)" : ", in its own code)");
    }
    cl_str("; its flight recorder:\n");
    raw_put(g_crash_line, g_cl);
    size_t len = kt_text(g_crash_text, sizeof(g_crash_text));
    raw_put(g_crash_text, len);
    /* Last, as it reads the process's memory map: the image the pc is in. */
    mm *m = t ? (t->old_mm ? (mm *)t->old_mm : t->task ? t->task->mm : NULL) : NULL;
    ao_image *img = m && uc ? mm_image_at(m, uc->uc_mcontext.pc) : NULL;
    if (img) {
        g_cl = 0;
        cl_str("[ubuntu-ounce] the pc is in ");
        cl_str(img->name);
        cl_str(" at ");
        cl_num(uc->uc_mcontext.pc - img->base, 1);
        cl_str("\n");
        raw_put(g_crash_line, g_cl);
    }
    crash_die(sig, tid);
}

static void crash_handlers(void)
{
    static char altstack[64 << 10];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

int k_init(void);
int k_wait_init(void);
fdtable *host_console_fds(void);
int tty_tcp_start(int port, void (*spawn)(void (*fn)(void *), void *arg), void (*screen)(const char *, size_t));
void host_spawn(void (*fn)(void *), void *arg);

/* One round of the quit's SIGKILL, k_lock held (through the k_lock agent,
 * as on the console): what is left after it. */
static int g_kill_left;
static void kill_round(void *arg)
{
    (void)arg;
    int left = k_kill_all();
    for (ao_thread *t = k_live; t; t = t->live_next)
        left += !t->task || t->task->state != TASK_RUNNING;
    g_kill_left = left;
}
static kjob g_kill_job = {kill_round, NULL, 0};

/* The + menu's Quit (menu.c; a test's "plus" command), as the console does
 * it (nx/main.c): VT 1 and the shell's directory kept for the next start,
 * the hang-up and SIGTERM with time to save (quit.c), then SIGKILL for
 * what is left, then the final save. 0, or 3 if programs were left. */
static int host_quit(void)
{
    fprintf(stderr, "[ubuntu-ounce] quit (the + menu)\n");
    quit_save_terminal(NULL, NULL);
    int left = quit_programs(QUIT_GRACE_NS, NULL, NULL);
    if (left < 0) {
        /* k_lock never came (a call keeps it): the console waits for it,
         * its screen going on (nx/main.c's shutdown_all); the PC's process
         * may end with that call in it, without the final save. */
        fprintf(stderr, "[ubuntu-ounce] quit: a call keeps the kernel lock: leaving without the final save\n");
        return 3;
    }
    for (uint64_t end = k_now_ns() + 3000000000ULL; left;) {
        if (!kagent_run(&g_kill_job, end, NULL, NULL))
            break;
        left = g_kill_left;
        if (!left || k_now_ns() >= end)
            break;
        usleep(50000);
    }
    ao_lock(&k_lock);
    persist_sync(1);
    ao_unlock(&k_lock);
    k_shutdown_run();
    fprintf(stderr, "[ubuntu-ounce] quit: %d program(s) left\n", left);
    return left ? 3 : 0;
}

int main(int argc, char **argv)
{
    crash_handlers();
    int i = 1, port = 0;
    size_t arena_mb = 0;
    while (i < argc && argv[i][0] == '-') {
        if (!strcmp(argv[i], "-t"))
            k_trace = 1;
        else if (!strcmp(argv[i], "-p") && i + 1 < argc)
            port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "-s") && i + 1 < argc)
            k_state_dir = argv[++i];
        else if (!strcmp(argv[i], "-d") && i + 1 < argc)
            k_hostfs_dir = argv[++i];
        else if (!strcmp(argv[i], "-m") && i + 1 < argc)
            arena_mb = (size_t)atoi(argv[++i]);
        i++;
    }
    if (argc - i < 2) {
        fprintf(stderr, "usage: %s [-t] rootfs.lximg PROGRAM [ARGS...]\n", argv[0]);
        return 2;
    }
    const char *image = argv[i++];
    if (be_init(arena_mb << 20)) {
        fprintf(stderr, "backend init failed\n");
        return 1;
    }
    k_init();
    kagent_start();   /* (before any guest thread and the display's: src/kagent.c) */
    if (vfs_init(image))
        return 1;
    net_init();
    gfx_boot();
    if (port) {
        if (tty_tcp_start(port, host_spawn, NULL)) {
            fprintf(stderr, "cannot listen on port %d\n", port);
            return 1;
        }
        fprintf(stderr, "[ubuntu-ounce] terminal on TCP port %d (telnet localhost %d)\n", port, port);
    }
    const char *term = getenv("TERM");
    char termvar[128];
    snprintf(termvar, sizeof(termvar), "TERM=%s", term ? term : "xterm-256color");
    /* As the console's (nx/main.c, which says why GLIBC_TUNABLES). */
    char *envp[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "USER=root", "LOGNAME=root",
                    "SHELL=/usr/bin/bash", termvar, "LANG=C.UTF-8", "HOSTNAME=ubuntu",
                    "GLIBC_TUNABLES=glibc.malloc.arena_max=1", NULL};
    /* With VT 1 (a test's screen), the last session's, as on the console. */
    if (lterm_host_wanted()) {
        quit_resume_boot(NULL, NULL);   /* (the display's and the tests' threads run the menu) */
        quit_resume_notice();
    }
    if (k_spawn_init(argv[i], &argv[i], envp, host_console_fds()))
        return 127;
    /* AO_QUIT_AFTER=seconds: do what the console does on + (kill every
     * program, wait 3 s), and report what is left. */
    const char *qa = getenv("AO_QUIT_AFTER");
    if (qa) {
        sleep((unsigned)atoi(qa));
        /* AO_QUIT_FREEZE=1: the console's last resort (nx/main.c's
         * freeze_programs) at once, without SIGKILL first: k_frozen, every
         * wait woken, 2 s for the threads to end. What is left runs its own
         * code (the console pauses those; the PC cannot). */
        if (getenv("AO_QUIT_FREEZE")) {
            ao_lock(&k_lock);
            fprintf(stderr, "[ubuntu-ounce] freeze: what the programs were doing:\n");
            k_report_stuck();
            k_frozen = 1;
            ao_unlock(&k_lock);
            int live = 0;
            for (int i = 0; i < 40; i++) {
                ao_lock(&k_lock);
                live = 0;
                for (ao_thread *t = k_live; t; t = t->live_next) {
                    if (t->waiting_on)
                        kcond_broadcast((kcond_t *)t->waiting_on);
                    live++;
                }
                k_poll_wake();
                ao_unlock(&k_lock);
                if (!live)
                    break;
                usleep(50000);
            }
            ao_lock(&k_lock);
            k_report_stuck();
            ao_unlock(&k_lock);
            fprintf(stderr, "[ubuntu-ounce] freeze: %d thread(s) left running their own code\n", live);
            return live ? 4 : 0;
        }
        uint64_t end = k_now_ns() + 3000000000ULL;
        int left = 0;
        for (;;) {
            ao_lock(&k_lock);
            left = k_kill_all();
            for (ao_thread *t = k_live; t; t = t->live_next)
                left += !t->task || t->task->state != TASK_RUNNING;
            ao_unlock(&k_lock);
            if (!left || k_now_ns() >= end)
                break;
            usleep(50000);
        }
        ao_lock(&k_lock);
        for (task *t = k_tasks; t; t = t->next)
            if (t->state == TASK_RUNNING)
                fprintf(stderr, "[ubuntu-ounce] still running: pid %d (%s) threads %d pending %#llx fork_parent %d\n", t->pid,
                        t->comm, t->nthreads, (unsigned long long)t->sigpending,
                        t->fork_parent ? t->fork_parent->pid : 0);
        ao_unlock(&k_lock);
        fprintf(stderr, "[ubuntu-ounce] quit: %d program(s) left\n", left);
        return left ? 3 : 0;
    }
    /* pid 1's end, or the + menu's Quit: k_lock only tried, and no wait on
     * k_init_cv either (it takes k_lock back when it ends): a call that
     * keeps k_lock must not keep the Quit waiting, as on the console. */
    int status = 0;
    for (;;) {
        if (menu_quit_requested())
            return host_quit();
        int done = 0;
        if (ao_trylock(&k_lock)) {
            done = k_init_done;
            status = k_init_exit;
            ao_unlock(&k_lock);
        }
        if (done)
            break;
        usleep(20000);
    }
    /* What changed is saved before the loader goes (-s). */
    ao_lock(&k_lock);
    persist_sync(1);
    ao_unlock(&k_lock);
    k_shutdown_run();
    if (status & 0x7f) {
        fprintf(stderr, "[ubuntu-ounce] pid 1 ended by signal %d\n", status & 0x7f);
        return 128 + (status & 0x7f);
    }
    return (status >> 8) & 0xff;
}
