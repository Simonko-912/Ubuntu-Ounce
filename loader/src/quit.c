/* SPDX-License-Identifier: MIT
 *
 * Leaving ubuntu-ounce gracefully, and VT 1's resume at the next start
 * (input.h). Both platforms: the console's main runs it after the + menu's
 * Quit and save (or when the system closes the app), the PC's host main
 * after the menu's Quit (tests).
 *
 * The quit, in order:
 *   1. quit_save_terminal: VT 1's scrollback and main screen (text with
 *      its colors) and the login shell's working directory go into
 *      <state>/terminal.resume, before any program is told anything.
 *   2. quit_programs: first a hang-up, as when a terminal goes away:
 *      SIGHUP, then SIGCONT, to every process of a session that has a
 *      terminal (the console's, a pty's); then SIGTERM to every process, as
 *      init sends at shutdown; then up to QUIT_GRACE_NS for all of them to
 *      end. Their handlers run in that time (ksignal.c): bash writes its
 *      history and nano its buffers, a daemon its state. On the console,
 *      where asynchronous delivery is off by default (signal_inject=0), a
 *      program busy in its own code gets them at its next system call; one
 *      that makes none in time is left to step 3.
 *   3. nx/main.c's stop_programs (SIGKILL) and freeze_programs for what is
 *      left, then the final persist_sync.
 * What needs k_lock here runs through the k_lock agent (kagent.c), which
 * waits for it in line with the system calls, so busy programs do not keep
 * the quit from it; the frames go on meanwhile. None of it is waited for
 * past its deadline: when a system call never lets k_lock go, the hang-up
 * is skipped and the freeze deals with the rest (nx/main.c's shutdown then
 * waits, the screen going on, for that call to let go).
 *
 * The resume (there is none without a state folder, persist=0): at the
 * next start, before the first shell, quit_resume_boot asks in the menu's
 * box whether to show the last session's terminal again (resume_terminal=1,
 * the default; 2 shows it without asking, 0 never keeps one). Unanswered
 * for ASK_FOR_NS, it is shown. Shown: the saved text goes into VT 1, then a
 * line that says ubuntu-ounce restarted and the programs from last time were
 * closed, and the first shell starts in the saved directory (init.c's
 * k_init_cwd). Either way the file is renamed terminal.resume.old: a
 * session that ends without a quit (a crash) brings no older screen back.
 */
#include "kernel.h"
#include "hooks.h"
#include "gfx.h"
#include "input.h"
#include "localterm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RESUME_FILE "terminal.resume"
#define RESUME_MAGIC "ubuntu-ounce terminal 1\n"
#define RESUME_MAX (8u << 20)           /* a saved screen this big is not one of ours */
#define HUP_WAIT_NS 500000000ULL        /* the hang-up alone, before SIGTERM */
#define LOCK_FOR_CWD_NS 1000000000ULL   /* k_lock, for the shell's directory */
#define ASK_FOR_NS 30000000000ULL       /* the question: unanswered this long, the screen comes back */

static int g_resumed;

/* ---- the steps that need k_lock: jobs for the k_lock agent (kagent.c) ---------------
 * Each runs with k_lock held, at once if it is free, else when the agent's
 * turn comes; what they find goes into g_q (read once the job is done). */
static struct {
    char cwd[K_PATH_MAX];   /* the login shell's directory */
    int hup, all, term;     /* the processes signalled, and how many there were */
    int left;               /* what is not over yet (left_now) */
} g_q;

static void resume_path(char *buf, size_t len, const char *suffix)
{
    snprintf(buf, len, "%s/" RESUME_FILE "%s", k_state_dir, suffix);
}

/* The login shell's directory: pid 1's (the shell the loader started). */
static void read_cwd(void *arg)
{
    (void)arg;
    task *t = k_init_task;
    if (t && t->state == TASK_RUNNING && t->cwd && vfs_path_of(t->cwd, g_q.cwd, sizeof(g_q.cwd)) < 0)
        g_q.cwd[0] = 0;
}
static kjob g_cwd_job = {read_cwd, NULL, 0};

void quit_save_terminal(void (*frame)(void *), void *arg)
{
    if (!k_state_dir || !ao_setting("resume_terminal", 1))
        return;
    g_q.cwd[0] = 0;
    char cwd[K_PATH_MAX];
    cwd[0] = 0;
    if (kagent_run(&g_cwd_job, k_now_ns() + LOCK_FOR_CWD_NS, frame, arg))
        snprintf(cwd, sizeof(cwd), "%s", g_q.cwd);
    size_t len = 0;
    char *text = lterm_snapshot(&len);
    if (!text)
        return;
    char path[256], tmp[256];
    resume_path(path, sizeof(path), "");
    resume_path(tmp, sizeof(tmp), ".new");
    FILE *f = fopen(tmp, "wb");
    int ok = f != NULL;
    if (f) {
        ok = fprintf(f, RESUME_MAGIC "cwd=%s\n\n", cwd[0] == '/' ? cwd : "") > 0 &&
             fwrite(text, 1, len, f) == len;
        ok = fclose(f) == 0 && ok;
    }
    free(text);
    /* The card's file system takes no rename onto a file that exists. */
    if (ok) {
        remove(path);
        ok = rename(tmp, path) == 0;
    }
    if (ok)
        klog("quit: VT 1 (%zu bytes) and the shell's directory (%s) are kept for the next start", len,
             cwd[0] ? cwd : "unknown");
    else
        klog("quit: could not keep VT 1 in %s", path);
}

/* Does t's session have a terminal (a hang-up reaches it)? k_lock held. */
static int has_terminal(const task *t)
{
    if (t->no_ctty)
        return 0;
    return t->sid == k_console_sid() || pty_of_session(t->sid);
}

/* The processes not ended yet, and the threads still finishing ones that
 * have (stop_programs counts the same). k_lock held. */
static int left_now(void)
{
    int n = k_running_tasks();
    for (ao_thread *t = k_live; t; t = t->live_next)
        n += !t->task || t->task->state != TASK_RUNNING;
    return n;
}

/* The hang-up: SIGHUP, then SIGCONT (a stopped job sees it), to every
 * process of a session with a terminal. */
static void hang_up(void *arg)
{
    (void)arg;
    g_q.hup = g_q.all = 0;
    for (task *t = k_tasks; t; t = t->next) {
        if (t->state != TASK_RUNNING)
            continue;
        g_q.all++;
        if (has_terminal(t)) {
            k_raise(t, LX_SIGHUP);
            k_raise(t, LX_SIGCONT);
            g_q.hup++;
        }
    }
    g_q.left = left_now();
}

static void term_all(void *arg)
{
    (void)arg;
    g_q.term = 0;
    for (task *t = k_tasks; t; t = t->next)
        if (t->state == TASK_RUNNING) {
            k_raise(t, LX_SIGTERM);
            g_q.term++;
        }
    g_q.left = left_now();
}

static void count_left(void *arg)
{
    (void)arg;
    g_q.left = left_now();
}

static kjob g_hup_job = {hang_up, NULL, 0}, g_term_job = {term_all, NULL, 0}, g_count_job = {count_left, NULL, 0};

int quit_programs(int64_t grace_ns, void (*frame)(void *), void *arg)
{
    uint64_t start = k_now_ns(), end = start + (uint64_t)grace_ns;
    if (!kagent_run(&g_hup_job, end, frame, arg)) {
        klog("quit: the kernel lock was held for %lld ms: no hang-up", (long long)(grace_ns / 1000000));
        menu_status("Quitting: a system call keeps the kernel lock...");
        return -1;
    }
    int left = g_q.left;
    klog("quit: SIGHUP to %d of %d process(es): their terminals hang up", g_q.hup, g_q.all);
    menu_status("Quitting: the terminals hang up (SIGHUP)...");
    int termed = 0;
    while (left) {
        uint64_t now = k_now_ns();
        if (!termed && now - start >= HUP_WAIT_NS) {
            if (!kagent_run(&g_term_job, end, frame, arg))
                break;
            left = g_q.left;
            termed = 1;
            klog("quit: SIGTERM to %d process(es)", g_q.term);
        }
        if (now >= end)
            break;
        char msg[96];
        snprintf(msg, sizeof(msg), "Quitting: %d program(s) are saving (%.0f s left)...", left,
                 (double)(end - now) / 1e9 + 0.5);
        menu_status(msg);
        if (frame)
            frame(arg);
        gfx_sleep_ns(50000000);
        /* The count, when k_lock comes within a frame or so (else the next
         * round looks again). */
        if (kagent_run(&g_count_job, k_now_ns() + 20000000ULL, frame, arg))
            left = g_q.left;
    }
    if (left)
        klog("quit: %d program(s) still running after %.1f s", left, (double)(k_now_ns() - start) / 1e9);
    else
        klog("quit: every program ended by itself in %.1f s", (double)(k_now_ns() - start) / 1e9);
    menu_status(left ? "Quitting: ending what is left..." : "Quitting: saving...");
    if (frame)
        frame(arg);
    return left;
}

void quit_resume_boot(void (*frame)(void *), void *arg)
{
    if (!k_state_dir)
        return;
    char path[256], old[256];
    resume_path(path, sizeof(path), "");
    resume_path(old, sizeof(old), ".old");
    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    int mode = ao_setting("resume_terminal", 1);
    if (!mode) {
        fclose(f);
        klog("resume: resume_terminal=0: the last session's screen is not shown");
        return;
    }
    char *buf = malloc(RESUME_MAX + 1);
    size_t len = buf ? fread(buf, 1, RESUME_MAX, f) : 0;
    fclose(f);
    if (!buf)
        return;
    buf[len] = 0;
    static char cwd[K_PATH_MAX];
    cwd[0] = 0;
    size_t ml = strlen(RESUME_MAGIC);
    char *body = NULL;
    if (len > ml && !memcmp(buf, RESUME_MAGIC, ml)) {
        /* Header lines up to an empty one, then the text. */
        char *p = buf + ml;
        while (p < buf + len && *p != '\n') {
            char *nl = memchr(p, '\n', (size_t)(buf + len - p));
            if (!nl)
                break;
            *nl = 0;
            if (!strncmp(p, "cwd=", 4))
                snprintf(cwd, sizeof(cwd), "%s", p + 4);
            p = nl + 1;
        }
        if (p < buf + len && *p == '\n')
            body = p + 1;
    }
    if (!body) {
        klog("resume: %s is not a saved screen; it is left as it is", path);
        free(buf);
        return;
    }
    /* Asked (the + menu's box), unless resume_terminal=2 says not to or
     * there is no screen to ask on. */
    int show = 1;
    if (mode == 1 && display_can_show_menu()) {
        menu_ask_resume(cwd);
        uint64_t end = k_now_ns() + ASK_FOR_NS;
        while ((show = menu_ask_answer(k_now_ns() >= end || menu_quit_requested() ? 1 : -1)) < 0) {
            if (frame)
                frame(arg);
            gfx_sleep_ns(16000000);
        }
    }
    if (show) {
        lterm_restore(body, (size_t)(buf + len - body));
        if (cwd[0] == '/')
            k_init_cwd = cwd;
        g_resumed = 1;
        char line[K_PATH_MAX + 128];
        snprintf(line, sizeof(line), "ubuntu-ounce restarted: the programs from last time were closed.%s%s",
                 cwd[0] == '/' ? " The shell starts in " : "", cwd[0] == '/' ? cwd : "");
        lterm_log(line);
    } else {
        klog("resume: the last session's terminal is not shown (Start fresh)");
    }
    free(buf);
    remove(old);
    if (rename(path, old))
        remove(path);   /* asked once, whatever happens next */
}

void quit_resume_notice(void)
{
    if (g_resumed)
        klog("resume: VT 1 shows the last session's screen (resume_terminal=0 in ubuntu-ounce.cfg turns this off)");
}
