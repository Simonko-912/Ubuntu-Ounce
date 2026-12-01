/* SPDX-License-Identifier: MIT
 *
 * ubuntu-ounce for Switch 2 (kaiHEN): Ubuntu's own programs, natively,
 * inside this homebrew process.
 *
 * It reads its root file system from sdmc:/switch/ubuntu-ounce/rootfs.lximg
 * (tools/build-rootfs.sh makes it) and starts a login shell. The shell's
 * terminal is the screen and the controller (VT 1: localterm.c, display_nx.c;
 * Y opens the keyboard, A is Enter, B Backspace, X Tab, - Esc, the D-pad the
 * arrows, L/R Ctrl/Alt for the next key, the left stick scrolls back, a tap
 * on the screen types too), and also TCP port 2323 (telnet <console-ip>
 * 2323): output goes to both, input comes from both. When the shell exits,
 * a new one starts. + opens the menu (src/menu.c): Quit and save, asked
 * twice, gives the programs a hang-up and SIGTERM and three seconds to save
 * (src/quit.c), ends what is left, saves what changed and returns to the
 * homebrew menu; VT 1 comes back at the next start (resume_terminal).
 *
 * Settings, optional, in sdmc:/switch/ubuntu-ounce/ubuntu-ounce.cfg, one per line:
 *     arena_mb=auto      memory for Linux programs (auto: all the game may
 *                        use, less a reserve for the loader)
 *     port=2323          the TCP terminal (0: none; the screen is enough)
 *     trace=1            log every system call (slow); trace=2 also logs
 *                        each one before it runs (slower: the last line
 *                        before a crash names the call it died in)
 *     init=/usr/bin/bash -l
 *     persist=1          save changes to sdmc:/switch/ubuntu-ounce/state
 *     sdcard=1           the SD card at /mnt/sd
 *     cpu_boost=1        run the CPU at its boost clock while ubuntu-ounce runs
 *     signal_inject=1    deliver signals to threads that make no system call
 *                        (a busy loop) by trap injection, and resume a
 *                        handler's pc of its own through a slot (x16 and x17
 *                        kept): both write code while a program runs
 *                        (src/ksignal.c reads this one; off by default until
 *                        the console probe has checked what it relies on)
 *     usb_keyboard=1     read a USB keyboard through hid (display_nx.c reads
 *                        this one; off by default)
 *     screen_bgra=1      the screen's framebuffer in BGRA8888 instead of
 *                        RGBA8888 (display_nx.c; if red and blue look swapped)
 *   The input devices and the menu (src/input_nx.c, src/quit.c read these):
 *     usb_keyboard=0     no USB keyboard (on by default now: hid's keyboard
 *                        state, which never ends the game; the usb_keyboard=1
 *                        line above is from when it was off)
 *     usb_mouse=0        no USB mouse (on by default)
 *     controllers=8      players whose controllers are gamepads of their own
 *                        (1 to 8; the handheld Joy-Cons always are)
 *     rumble=0           no rumble for the gamepads (on by default)
 *     resume_terminal=1  after a quit, the next start asks whether to show VT
 *                        1 again and start the shell where it was (1, the
 *                        default); 2 does it without asking; 0 never
 *   The GPU:
 *     gpu=1              the GPU for Linux programs: Vulkan through OunceVK
 *                        (src/gpu_nx.c; off by default: nothing of it runs)
 *     gpu_mem_mb=1024    with gpu=1: heap the automatic arena leaves free for
 *                        the GPU's memory (OunceVK allocates from the heap),
 *                        and the GPU heap's size that programs are told
 *     gpu_fb=0           with gpu=1: no framebuffer (the screen stays dark;
 *                        use the TCP terminal), and the GPU opens at start
 *     gpu_env=NAME=VALUE with gpu=1: an environment variable for Mesa (one
 *                        per line, up to 16), e.g. gpu_env=MESA_DEBUG=1
 */
#include <switch.h>

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "backend.h"
#include "hooks.h"
#include "input.h"
#include "kernel.h"

#define VERSION "0.3.5-pre2"

/* The app's folder on the SD card. Until 0.3.4 the project was called
 * arch-nx2, and so was its folder: the first start of a newer build moves
 * what is there (the saved changes, the settings, the image) over, so
 * nothing is lost (move_old_dir). The old name is split in two so that a
 * search and replace over the source leaves it alone. */
#define DIR_NEW "sdmc:/switch/ubuntu-ounce"
#define DIR_OLD "sdmc:/switch/arch-" "nx2"
#define CFG_NEW "ubuntu-ounce.cfg"
#define CFG_OLD "arch-" "nx2.cfg"

/* DIR_NEW, or DIR_OLD if it could not be moved. display_nx.c reads the
 * settings file too, through ao_cfg_path. */
static char g_dir[48] = DIR_NEW;
char ao_cfg_path[80] = DIR_NEW "/" CFG_NEW;

/* What move_old_dir did, for the log (which is not open yet then). */
static char g_moved[4][128];
static int g_nmoved;

static void moved(const char *fmt, const char *a, const char *b)
{
    if (g_nmoved < 4)
        snprintf(g_moved[g_nmoved++], sizeof(g_moved[0]), fmt, a, b);
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

/* Moves one thing from the old folder to the new one when the new one
 * lacks it (someone may have made the new folder by hand and copied a
 * new image into it before the first start). */
static void adopt(const char *old_name, const char *new_name)
{
    char from[128], to[128];
    snprintf(from, sizeof(from), DIR_OLD "/%s", old_name);
    snprintf(to, sizeof(to), DIR_NEW "/%s", new_name);
    if (!exists(from) || exists(to))
        return;
    if (rename(from, to) == 0)
        moved("moved %s to %s", from, to);
    else
        moved("could not move %s to %s", from, to);
}

static void move_old_dir(void)
{
    if (!is_dir(DIR_OLD))
        return;
    if (!exists(DIR_NEW)) {
        if (rename(DIR_OLD, DIR_NEW) != 0) {
            /* Keep using the old folder rather than start with nothing. */
            snprintf(g_dir, sizeof(g_dir), "%s", DIR_OLD);
            snprintf(ao_cfg_path, sizeof(ao_cfg_path), "%s", DIR_OLD "/" CFG_OLD);
            moved("could not move %s to %s: using the old folder", DIR_OLD, DIR_NEW);
            return;
        }
        moved("moved %s to %s", DIR_OLD, DIR_NEW);
        if (exists(DIR_NEW "/" CFG_OLD) && !exists(ao_cfg_path))
            rename(DIR_NEW "/" CFG_OLD, ao_cfg_path);
        return;
    }
    adopt("state", "state");
    adopt(CFG_OLD, CFG_NEW);
    adopt("rootfs.lximg", "rootfs.lximg");
    moved("%s is left as it was%s: delete it once everything works", DIR_OLD, "");
}

int k_init(void);
void kplat_init(void);
void kplat_set_log(FILE *f, int screen);
int kplat_join_services(int64_t timeout_ns);
int kplat_abandon_services(void);
int kplat_pause(Thread *th);
void kplat_unpause(Thread *th);
void kplat_where(Thread *th, uint64_t *pc, uint64_t *lr, uint64_t *sp);
int kplat_in_loader_code(Thread *th);
void kplat_close_paused(Thread *th);
Handle kplat_klock_owner(void);
void k_reap_threads(void);
fdtable *kplat_console_fds(void);
int tty_tcp_start(int port, void (*spawn)(void (*fn)(void *), void *arg), void (*screen)(const char *, size_t));
void kplat_service_thread(void (*fn)(void *), void *arg);

_Static_assert(sizeof(Thread) <= sizeof(((ao_thread *)0)->hthread), "Thread fits the context");
_Static_assert(__builtin_offsetof(ao_thread, hthread) == T_HTHREAD, "T_HTHREAD");
_Static_assert(__builtin_offsetof(ao_thread, host_sp) == T_HOST_SP, "T_HOST_SP");
_Static_assert(__builtin_offsetof(ao_thread, stub_ret) == T_STUB_RET, "T_STUB_RET");
_Static_assert(__builtin_offsetof(ao_thread, resume_kind) == T_RESUME_KIND, "T_RESUME_KIND");
_Static_assert(__builtin_offsetof(ao_thread, resume_stub) == T_RESUME_STUB, "T_RESUME_STUB");
_Static_assert(__builtin_offsetof(ao_regs, sp) == R_SP, "R_SP");
_Static_assert(__builtin_offsetof(ao_regs, pc) == R_PC, "R_PC");
_Static_assert(__builtin_offsetof(ao_regs, tpidr) == R_TPIDR, "R_TPIDR");
_Static_assert(__builtin_offsetof(ao_regs, v) == R_V, "R_V");

#define MAX_GPU_ENV 16

typedef struct {
    unsigned arena_mb;   /* 0: auto */
    int port;
    int trace;
    int persist;
    int sdcard;
    int cpu_boost;
    char init[512];
    int gpu;             /* the GPU for Linux programs (gpu_nx.c) */
    unsigned gpu_mem_mb; /* with gpu=1: heap the automatic arena leaves to the GPU */
    int gpu_fb;          /* with gpu=1: 0 = no framebuffer, the GPU opens at boot */
    char *gpu_env[MAX_GPU_ENV + 1];   /* NAME=VALUE for Mesa, NULL-terminated */
} config;

static void read_config(config *c)
{
    c->arena_mb = 0;
    c->port = 2323;
    c->trace = 0;
    c->persist = 1;
    c->sdcard = 1;
    c->cpu_boost = 1;
    snprintf(c->init, sizeof(c->init), "/usr/bin/bash -l");
    c->gpu = 0;
    c->gpu_mem_mb = 1024;
    c->gpu_fb = 1;
    int nenv = 0;
    c->gpu_env[0] = NULL;
    FILE *f = fopen(ao_cfg_path, "r");
    if (!f)
        return;
    char line[600];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#')
            continue;
        *eq = 0;
        const char *v = eq + 1;
        if (!strcmp(line, "arena_mb"))
            c->arena_mb = strcmp(v, "auto") ? (unsigned)atoi(v) : 0;
        else if (!strcmp(line, "port"))
            c->port = atoi(v);
        else if (!strcmp(line, "trace"))
            c->trace = atoi(v);
        else if (!strcmp(line, "persist"))
            c->persist = atoi(v);
        else if (!strcmp(line, "sdcard"))
            c->sdcard = atoi(v);
        else if (!strcmp(line, "cpu_boost"))
            c->cpu_boost = atoi(v);
        else if (!strcmp(line, "init"))
            snprintf(c->init, sizeof(c->init), "%s", v);
        else if (!strcmp(line, "gpu"))
            c->gpu = atoi(v);
        else if (!strcmp(line, "gpu_mem_mb"))
            c->gpu_mem_mb = (unsigned)atoi(v);
        else if (!strcmp(line, "gpu_fb"))
            c->gpu_fb = atoi(v);
        else if (!strcmp(line, "gpu_env") && nenv < MAX_GPU_ENV && (c->gpu_env[nenv] = strdup(v))) {
            c->gpu_env[++nenv] = NULL;
        }
    }
    fclose(f);
}

/* One frame of the screen and the controller (localterm.c draws VT 1, with
 * the log lines so far). */
static void show(PadState *pad)
{
    padUpdate(pad);
    localterm_frame(pad);
}

/* A frame while quit.c waits (the start's question, the programs saving at
 * the quit): the screen goes on with the menu's box over it, and the
 * applet's messages are taken (HOME); the system's exit request is a quit. */
static void quit_frame(void *arg)
{
    if (!appletMainLoop())
        menu_request_quit();
    show(arg);
}

/* ---- the flight recorder (ktrace.c) ---------------------------------------
 * Whenever there are new system calls, at most four times a second, the
 * recorder goes to the SD card: flight-0.log and flight-1.log in turn, so a
 * crash in the middle of one write leaves the other whole (the newer of the
 * two has the higher call number on its first line). */
#define FLIGHT_CAP (192u << 10)
static char *g_flight;

static void flight_write(int *slot)
{
    ao_lock(&k_lock);
    kt_copy();
    ao_unlock(&k_lock);
    size_t len = kt_copy_text(g_flight, FLIGHT_CAP);
    char path[96];
    snprintf(path, sizeof(path), "%s/flight-%d.log", g_dir, *slot);
    FILE *f = fopen(path, "w");
    if (f) {
        fwrite(g_flight, 1, len, f);
        fclose(f);
        *slot ^= 1;
    }
}

static void flight_main(void *arg)
{
    (void)arg;
    uint64_t done = 0;
    int slot = 0;
    while (!k_stopping) {
        svcSleepThread(250000000);
        ao_lock(&k_lock);
        uint64_t n = kt_count();
        ao_unlock(&k_lock);
        if (n != done && !k_stopping) {
            flight_write(&slot);
            done = n;
        }
    }
}

static void wait_plus(PadState *pad)
{
    while (appletMainLoop()) {
        show(pad);
        if (padGetButtonsDown(pad) & HidNpadButton_Plus)
            break;
        svcSleepThread(16000000);
    }
}

/* Leaving before any Linux program ran (after + is pressed): the screen's
 * framebuffer and the service threads go, and the heap is given back when
 * backend says be_init succeeded. */
static int quit_early(PadState *pad, FILE *log, int backend)
{
    wait_plus(pad);
    k_shutdown_run();
    if (kplat_join_services(2000000000LL))
        kplat_abandon_services();   /* paused for good: see kplat_nx.c */
    k_reap_threads();
    if (backend)
        be_shutdown();
    kplat_set_log(NULL, 0);
    if (log)
        fclose(log);
    socketExit();
    return 1;
}

/* The terminal's text for the screen: the on-screen terminal draws it. */
static void screen_out(const char *buf, size_t len) { localterm_output(buf, len); }

static char *g_words[32];
static char g_cmd[512];
/* GLIBC_TUNABLES: one malloc arena per process, not one per thread. glibc
 * reserves 64 MiB for each further arena, and the loader backs reservations
 * with memory (no lazy commit yet): a KDE program took about 45% less with
 * it (Konsole, Kate and Dolphin: 1.76 GB instead of 3.18). */
static char *g_envp[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "HOME=/root", "USER=root", "LOGNAME=root",
                         "SHELL=/usr/bin/bash", "TERM=xterm-256color", "LANG=C.UTF-8", "HOSTNAME=ubuntu",
                         "GLIBC_TUNABLES=glibc.malloc.arena_max=1", NULL};

static int start_shell(void)
{
    return k_spawn_init(g_words[0], g_words, g_envp, kplat_console_fds());
}

/* The login shell ended (k_init_done, which the main loop sees): what it
 * left on VT 1 goes and a new one starts, unless they keep ending at once.
 * A job for the k_lock agent (src/kagent.c), which waits for k_lock in line:
 * the main loop draws the menu, which must go on while a call holds it. */
static int g_quick_exits;   /* 3: no more restarts (the menu's Quit is left) */
static uint64_t g_started;
static void restart_shell(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    int done = k_init_done, status = k_init_exit;
    if (!done) {   /* (the main loop saw it before a new shell cleared it) */
        ao_unlock(&k_lock);
        return;
    }
    uint64_t now = armTicksToNs(armGetSystemTick());
    g_quick_exits = now - g_started < 2000000000ULL ? g_quick_exits + 1 : 0;
    if (g_quick_exits >= 3) {
        klog("the shell keeps exiting (status %#x); + opens the menu (Quit)", status);
        ao_unlock(&k_lock);
        return;
    }
    klog("the shell ended (status %#x); starting a new one", status);
    /* What the last one left (the alternate screen, colors, a hidden
     * cursor) goes: DECSTR and the rest. */
    static const char reset[] = "\033[!p\033[?1049l\033[?25h\033[?7h\033[0m\033(B";
    localterm_output(reset, sizeof(reset) - 1);
    ao_unlock(&k_lock);
    g_started = now;
    if (start_shell())
        g_quick_exits = 3;
}
static kjob g_restart_job = {restart_shell, NULL, KJOB_NOLOCK};

/* One round of stop_programs, k_lock held: SIGKILL to what runs, and what
 * is left. */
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

/* Ends every Linux program, waiting up to timeout_ns. 0 when none is left:
 * no process running, and no thread either (one of a process that already
 * ended ends when it next comes to the loader: k_thread_leave). Its rounds
 * go through the k_lock agent (src/kagent.c), which waits for k_lock in line
 * with the programs' calls while the screen goes on (frame); a call that
 * never lets it go must not hold the quit up (the menu's Quit works then
 * too; -1, and the freeze takes over). */
static int stop_programs(int64_t timeout_ns, void (*frame)(void *), void *arg)
{
    uint64_t end = 0, first = armTicksToNs(armGetSystemTick()) + (uint64_t)timeout_ns;
    int left = 1;
    for (;;) {
        if (!kagent_run(&g_kill_job, end ? end : first, frame, arg)) {
            if (end)
                return left;   /* time is up: the last round's count stands */
            klog("quitting: a call has held the kernel lock for %lld ms: the programs are frozen as they are",
                 (long long)(timeout_ns / 1000000));
            return -1;
        }
        uint64_t now = armTicksToNs(armGetSystemTick());
        if (!end)   /* the time starts once the lock is had: one long holder is not "stuck" programs */
            end = now + (uint64_t)timeout_ns;
        left = g_kill_left;
        if (!left)
            return 0;
        if (now >= end)
            return left;
        for (int i = 0; i < 3; i++) {   /* 50 ms, the screen going on */
            if (frame)
                frame(arg);
            svcSleepThread(16666667);
        }
    }
}

/* ---- programs that will not end ---------------------------------------------
 * stop_programs gives up after a few seconds; then freeze_programs logs what
 * every one of them is doing and makes them harmless, so that their memory
 * can still be taken back and the homebrew menu gets a clean process.
 * Never svcExitProcess: on the console that is the error screen.
 *   k_frozen: a guest thread that comes back to the loader (a wait woken
 *   here, or its next system call) ends there (ao_dispatch, kcond_wait);
 *   a thread that runs its own code without system calls, or stays in a
 *   call that never returns, is paused for good, and its host thread closed
 *   once the shutdown is through (kplat_close_paused).
 * A paused thread must never hold k_lock, nor wait for it (the lock would be
 * handed to it): only threads with in_kernel clear are paused, one inside
 * the GPU driver only at the end (pause_guest), and klock() lets go of any
 * that k_lock was handed to anyway. */
#define MAX_PAUSED 256
static ao_thread *g_paused[MAX_PAUSED];
static int g_npaused;
static int g_frozen_quit;

/* k_lock after the freeze, tried n times 5 ms apart: a paused thread that
 * holds it is let go (it ends at once: k_frozen). */
static int klock_tries(int n)
{
    for (int i = 0; i < n; i++) {
        if (mutexTryLock(&k_lock))
            return 1;
        Handle owner = kplat_klock_owner();
        for (int j = 0; j < g_npaused; j++) {
            ao_thread *t = g_paused[j];
            if (t && ((Thread *)t->hthread)->handle == owner) {
                klog("  thread %d held the kernel lock while paused: it goes on, and ends", t->tid);
                t->paused = 0;
                g_paused[j] = NULL;
                kplat_unpause((Thread *)t->hthread);
            }
        }
        svcSleepThread(5000000);
    }
    return 0;
}

/* k_lock, after the freeze: klock_tries. 0 if it could not be had in 3 s
 * (a thread that is not paused keeps it): the freeze goes on without it. */
static int klock(void)
{
    if (!g_frozen_quit) {
        ao_lock(&k_lock);
        return 1;
    }
    if (klock_tries(600))
        return 1;
    klog("shutdown: the kernel lock is held by a thread that will not let go; going on without it");
    return 0;
}

static void kunlock(int locked)
{
    if (locked)
        ao_unlock(&k_lock);
}

/* late: the freeze's last round (the deadline has passed). */
static void pause_guest(ao_thread *t, int late)
{
    if (__atomic_load_n(&t->in_kernel, __ATOMIC_SEQ_CST))
        return;   /* it ends when it is back from its call (pausing it there could keep a hostfs or persist lock) */
    /* Inside the GPU driver through a thunk (gpu_nx.c): it may hold the
     * driver's locks. Its waits look up every 50 ms, and it ends then. */
    if (__atomic_load_n(&t->in_driver, __ATOMIC_SEQ_CST) && !late)
        return;
    Thread *h = (Thread *)t->hthread;
    if (g_npaused == MAX_PAUSED || !kplat_pause(h))
        return;
    /* It may have entered the loader meanwhile: then it may be waiting for
     * k_lock, and must go on (it ends there). */
    if (__atomic_load_n(&t->in_kernel, __ATOMIC_SEQ_CST) || t->waiting_on) {
        kplat_unpause(h);
        return;
    }
    /* A thread in the NRO's code with neither mark is in OunceVK through a
     * direct call: it comes out soon, and is paused then. One still in the
     * driver at the deadline is paused there all the same: left running, it
     * would run freed memory once the shutdown is through, and a hang is
     * better than the error screen (gpu_nx.c's shutdown then leaves what
     * the programs made to OunceVK's own exit). */
    int gpu = __atomic_load_n(&t->in_driver, __ATOMIC_SEQ_CST) || kplat_in_loader_code(h);
    if (gpu && !late) {
        kplat_unpause(h);
        return;
    }
    uint64_t pc, lr, sp;
    kplat_where(h, &pc, &lr, &sp);
    task *k = t->task;
    klog("  thread %d of pid %d (%s) paused for good at pc %#llx (lr %#llx, sp %#llx), %s %s%s", t->tid,
         k ? k->pid : 0, k ? k->comm : "?", (unsigned long long)pc, (unsigned long long)lr, (unsigned long long)sp,
         t->in_kernel ? "inside" : "after", k_syscall_name(t->last_nr), gpu ? ", inside the GPU driver" : "");
    t->paused = 1;
    g_paused[g_npaused++] = t;
}

static void freeze_programs(void)
{
    g_frozen_quit = 1;
    int first = klock();   /* (tried: a holder that never lets go must not stop the quit) */
    if (first) {
        klog("quitting: %d program(s) did not end on SIGKILL; what they were doing:", k_running_tasks());
        k_report_stuck();
    }
    k_frozen = 1;
    kunlock(first);
    uint64_t end = armTicksToNs(armGetSystemTick()) + 2000000000ULL;
    for (;;) {
        ao_thread *list[MAX_PAUSED];
        int n = 0;
        int locked = klock();
        for (ao_thread *t = k_live; t; t = t->live_next) {
            if (t->paused)
                continue;
            if (t->waiting_on)
                kcond_broadcast((kcond_t *)t->waiting_on);
            if (n < MAX_PAUSED)
                list[n++] = t;
        }
        k_poll_wake();
        kunlock(locked);
        if (!n)
            break;
        int late = armTicksToNs(armGetSystemTick()) >= end;
        for (int i = 0; i < n; i++)
            pause_guest(list[i], late);
        if (late)
            break;
        svcSleepThread(50000000);
    }
    /* None of their threads runs now: the processes end here. */
    int locked = klock();
    for (task *t = k_tasks; t; t = t->next)
        if (t->state == TASK_RUNNING)
            t->state = TASK_DEAD;
    int live = 0;
    for (ao_thread *t = k_live; t; t = t->live_next)
        live += !t->paused;
    kunlock(locked);
    klog("quitting: %d thread(s) paused for good%s", g_npaused,
         live ? "; some are still in a call that never returned" : "");
}

/* Gives everything back as the homebrew menu needs it: no Linux program,
 * no service thread and no mapping left, every page of the heap read-write.
 * The services' shutdown takes k_lock (k_shutdown_run's callbacks), and a
 * thread that keeps it is in a call that may yet come back into this NRO's
 * code, which must still be there then. So when the freeze could not have
 * k_lock, the quit waits for it here, for as long as it takes, the screen
 * and the menu's progress line going on (frame); HOME's Close ends
 * ubuntu-ounce meanwhile, as the screen says. */
static void shutdown_all(void (*frame)(void *), void *arg)
{
    int locked = klock();
    if (!locked) {
        uint64_t since = armTicksToNs(armGetSystemTick());
        klog("shutdown: waiting for the kernel lock, which a call keeps (HOME, then Close, ends ubuntu-ounce)");
        menu_status("A call keeps the kernel lock: HOME, then Close, quits.");
        while (!(locked = klock_tries(10)))
            if (frame)
                frame(arg);
        klog("shutdown: the kernel lock is free after %.1f s more",
             (double)(armTicksToNs(armGetSystemTick()) - since) / 1e9);
        menu_status("Quitting: saving...");
    }
    persist_sync(1);
    kunlock(locked);
    klog("shutdown: services");
    k_shutdown_run();
    if (kplat_join_services(2000000000LL))
        klog("shutdown: %d service thread(s) paused for good", kplat_abandon_services());
    k_reap_threads();
    klog("shutdown: memory");
    locked = klock();
    /* A fork child still on its parent's thread shares the parent's mm. */
    for (task *t = k_tasks; t; t = t->next)
        if (t->mm && !t->fork_parent && !t->vfork)
            mm_destroy(t->mm);
    for (task *t = k_tasks; t; t = t->next)
        t->mm = NULL;
    k_retired_free_all();
    kunlock(locked);
    for (int i = 0; i < g_npaused; i++)
        if (g_paused[i])
            kplat_close_paused((Thread *)g_paused[i]->hthread);
    be_shutdown();
    klog("shutdown: done");
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    /* No consoleInit: the screen is VT 1's (display_nx.c), and libounce's
     * console and a framebuffer cannot both own it. */
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    mkdir("sdmc:/switch", 0777);
    move_old_dir();
    mkdir(g_dir, 0777);
    kplat_init();
    char log_path[96];
    snprintf(log_path, sizeof(log_path), "%s/ubuntu-ounce.log", g_dir);
    FILE *log = fopen(log_path, "a");
    kplat_set_log(log, 1);
    config cfg;
    read_config(&cfg);
    k_trace = cfg.trace;
    klog("=== ubuntu-ounce " VERSION " (devkit: %s)", ARCHOUNCE_DEVKIT);
    for (int i = 0; i < g_nmoved; i++)
        klog("%s", g_moved[i]);
    show(&pad);   /* the screen, from the start */
    if (cfg.cpu_boost)
        appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);

    /* bsd:u sessions: a blocking bsd call holds one while it waits (the
     * terminal's accept and recv, the network watcher's poll in sock.c),
     * so more than libounce's default 3; cordial-switch2 ran with 12. */
    SocketInitConfig sock_cfg = *socketGetDefaultInitConfig();
    sock_cfg.num_bsd_sessions = 8;
    Result rc = socketInitialize(&sock_cfg);
    if (R_FAILED(rc))
        klog("socketInitialize: %#x", rc);
    /* The GPU (src/gpu_nx.c) takes its memory from the heap the arena
     * grows into: with gpu=1 the automatic arena leaves gpu_mem_mb to it,
     * and neither takes the heap below the loader's own reserve. */
    int gpu = cfg.gpu && gpu_built_in();
    if (cfg.gpu && !gpu)
        klog("gpu=1 is ignored: this NRO was built without the GPU (make AO_GPU=0)");
    if (gpu)
        be_share_heap(cfg.arena_mb ? 0 : (size_t)cfg.gpu_mem_mb << 20);
    if (be_init((size_t)cfg.arena_mb << 20)) {
        klog("could not set up memory for Linux programs (arena_mb in ubuntu-ounce.cfg); press + to quit");
        return quit_early(&pad, log, 0);
    }
    size_t total, used;
    be_arena_stats(&total, &used);
    uintptr_t lo, hi;
    be_region_bounds(&lo, &hi);
    klog("memory for Linux programs: %zu MiB of %zu MiB free in the heap; images in %#lx-%#lx", total >> 20,
         be_heap_available() >> 20, (unsigned long)lo, (unsigned long)hi);
    k_init();
    kagent_start();   /* (before any guest thread: src/kagent.c) */
    /* After the first show(): the display's shutdown step is registered
     * first, so the GPU's runs before it (k_shutdown_run goes backwards). */
    if (gpu) {
        if (cfg.arena_mb)
            klog("gpu: on, reserve none (arena_mb is set)%s", cfg.gpu_fb ? "" : "; no framebuffer (gpu_fb=0)");
        else
            klog("gpu: on, reserve %u MiB%s", cfg.gpu_mem_mb, cfg.gpu_fb ? "" : "; no framebuffer (gpu_fb=0)");
        gpu_configure(1, !cfg.gpu_fb, g_dir, cfg.gpu_env, (uint64_t)cfg.gpu_mem_mb << 20);
    }
    if (cfg.persist) {
        static char state_dir[96];
        snprintf(state_dir, sizeof(state_dir), "%s/state", g_dir);
        mkdir(state_dir, 0777);
        k_state_dir = state_dir;
    }
    if (cfg.sdcard)
        k_hostfs_dir = "sdmc:/";
    char image_path[96];
    snprintf(image_path, sizeof(image_path), "%s/rootfs.lximg", g_dir);
    if (vfs_init(image_path)) {
        klog("no root file system: copy rootfs.lximg to %s/ (tools/build-rootfs.sh builds it); press + to quit", g_dir);
        return quit_early(&pad, log, 1);
    }
    show(&pad);
    g_flight = malloc(FLIGHT_CAP);
    if (g_flight)
        kplat_service_thread(flight_main, NULL);
    net_init();
    gfx_boot();
    /* The screen is the terminal; TCP is a second way in, if it listens. */
    int tcp = cfg.port > 0 && !tty_tcp_start(cfg.port, kplat_service_thread, screen_out);
    if (!tcp) {
        tty_tcp_start(0, kplat_service_thread, screen_out);
        if (cfg.port > 0)
            klog("cannot listen on TCP port %d: the terminal is the screen only", cfg.port);
    }
    localterm_boot();
    struct in_addr ip = {(in_addr_t)gethostid()};
    if (tcp)
        klog("terminal: here, and telnet %s %d   (+ for the menu)", inet_ntoa(ip), cfg.port);

    int n = 0;
    snprintf(g_cmd, sizeof(g_cmd), "%s", cfg.init);
    for (char *p = strtok(g_cmd, " "); p && n < 31; p = strtok(NULL, " "))
        g_words[n++] = p;
    g_words[n] = NULL;
    /* A shell that ends (exit, or the telnet client leaving) is started
     * again, unless it keeps failing at once (restart_shell). One that
     * cannot start leaves the loop waiting for the menu's Quit (the
     * services are up: the shutdown below). */
    /* VT 1 as the last session left it, if it quit and keeping it is
     * wanted (quit.c asks in the menu's box first). */
    quit_resume_boot(quit_frame, &pad);
    quit_resume_notice();
    if (!n || start_shell()) {
        klog("could not start %s; + opens the menu (Quit)", cfg.init);
        g_quick_exits = 3;
    }
    g_started = armTicksToNs(armGetSystemTick());
    /* A frame every 1/60 s: the controller is read and the screen presented
     * at that pace, however long the frame's work took (a fixed sleep after
     * it would add the two up). */
    const uint64_t frame_ns = 16666667ULL;
    uint64_t next_frame = armTicksToNs(armGetSystemTick());
    while (appletMainLoop()) {
        show(&pad);
        if (menu_quit_requested())   /* the + menu's Quit and save, asked twice (menu.c) */
            break;
        /* The shell's end, seen without k_lock (k_init_done stays set
         * until the next shell starts; restart_shell looks again with it):
         * this thread never waits for k_lock, the agent does. */
        int st = kagent_state(&g_restart_job);
        if (st != KJOB_QUEUED && st != KJOB_RUNNING && g_quick_exits < 3 &&
            __atomic_load_n(&k_init_done, __ATOMIC_ACQUIRE))
            kagent_post(&g_restart_job);
        next_frame += frame_ns;
        uint64_t t = armTicksToNs(armGetSystemTick());
        if (t + frame_ns < next_frame || t > next_frame + frame_ns)
            next_frame = t + frame_ns;   /* far behind (or the clock jumped): start again from now */
        svcSleepThread(next_frame > t ? (int64_t)(next_frame - t) : 1000000);
    }

    klog("quitting: ending the Linux programs");
    /* quit.c: VT 1 kept for the next start, then the hang-up and SIGTERM
     * with time to save; the screen (the menu's progress) goes on. */
    quit_save_terminal(quit_frame, &pad);
    int left = quit_programs(QUIT_GRACE_NS, quit_frame, &pad);
    if (left)
        left = stop_programs(3000000000LL, quit_frame, &pad);
    kagent_stop();   /* the freeze and the shutdown take k_lock themselves */
    if (left)
        freeze_programs();
    shutdown_all(quit_frame, &pad);
    if (cfg.cpu_boost)
        appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    klog("bye");
    kplat_set_log(NULL, 0);
    if (log)
        fclose(log);
    socketExit();
    return 0;
}
