/* SPDX-License-Identifier: MIT
 *
 * VT 1: the shell's terminal on the screen (localterm.h). Both platforms:
 * the console shows it (display_nx.c), the PC captures it for tests
 * (display_host.c).
 *
 * The tty's output is parsed at once (vt_write, cheap); the pixels are
 * drawn only when the display is about to present VT 1 (display_set_render),
 * at most once a frame, and only the cells that changed.
 *
 * What is typed goes to the tty without waiting for k_lock: the display's
 * thread delivers it, and that thread must stay free (it draws the + menu,
 * which must work while a system call holds k_lock). Typed bytes wait in
 * order in a small queue (PENDING_MAX): they go at once when k_lock is
 * free, else the k_lock agent (kagent.c) takes them over when its turn
 * comes, in line with the system calls (a try alone would never get
 * k_lock on the console while threads take turns with it). Whoever hands
 * them over holds k_lock, so they go in order.
 */
#include "kernel.h"
#include "hooks.h"
#include "input.h"
#include "localterm.h"
#include "vt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCROLLBACK 2000
#define LOG_RGB 0xe5c07bu        /* the log's lines: amber */
#define SYNC_MAX_NS 150000000ULL /* a program's synchronized update may hold the screen this long */
#define PENDING_MAX 4096         /* typed bytes that wait for k_lock */

typedef struct {
    vt *v;
    display_surface surf;
    int width, height;
    int attached;
    uint64_t sync_since;
} lterm;

static ao_lock_t g_lock;   /* zero is an unlocked mutex on both platforms */
static lterm g_lt;
static int g_state;         /* 0: not yet, 1: up, -1: could not be made */
/* Typed bytes for the tty, not handed over yet (g_lock). */
static uint8_t g_pending[PENDING_MAX];
static size_t g_npending;
static int g_pending_told;

/* The display's extensions, for a build without display_nx.c/display_host.c. */
__attribute__((weak)) void display_set_render(int vt, void (*fn)(void *arg), void *arg)
{
    (void)vt;
    (void)fn;
    (void)arg;
}
__attribute__((weak)) void display_request_keyboard(void) {}

static void render(void *arg);
static void event(const display_event *e, void *arg);

/* With g_lock held. */
static lterm *get(void)
{
    if (g_state)
        return g_state > 0 ? &g_lt : NULL;
    g_state = -1;
    int w = 0, h = 0;
    display_size(&w, &h);
    if (w < VT_CELL_W * 20 || h < VT_CELL_H * 5)
        return NULL;
    lterm *t = &g_lt;
    t->width = w;
    t->height = h;
    t->v = vt_new(w / VT_CELL_W, h / VT_CELL_H, SCROLLBACK);
    t->surf.pixels = malloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
    if (!t->v || !t->surf.pixels) {
        vt_free(t->v);
        free(t->surf.pixels);
        t->v = NULL;
        t->surf.pixels = NULL;
        return NULL;
    }
    t->surf.width = w;
    t->surf.height = h;
    t->surf.stride = w;
    vt_render(t->v, t->surf.pixels, w, w, h, 1);
    t->surf.dirty = 1;
    g_state = 1;
    return t;
}

void lterm_init(void)
{
    ao_lock(&g_lock);
    int fresh = !g_state;
    lterm *t = get();
    ao_unlock(&g_lock);
    if (fresh && t) {
        /* Outside g_lock: the display takes its own. */
        display_set_render(LTERM_VT, render, t);
        display_register(LTERM_VT, &t->surf);
    }
}

/* Locks the terminal (making it on first use) and returns it, or NULL. */
static lterm *lock_get(void)
{
    if (!g_state)
        lterm_init();
    ao_lock(&g_lock);
    return get();
}

void lterm_attach(void)
{
    lterm *t = lock_get();
    int ok = t && !t->attached;
    int cols = t ? vt_cols(t->v) : 0, rows = t ? vt_rows(t->v) : 0;
    if (ok)
        t->attached = 1;
    ao_unlock(&g_lock);
    if (!ok)
        return;
    tty_set_winsize(rows, cols, cols * VT_CELL_W, rows * VT_CELL_H);
    display_subscribe(LTERM_VT, event, NULL);
}

void lterm_output(const char *buf, size_t len)
{
    char reply[256];
    size_t n = 0;
    lterm *t = lock_get();
    if (t) {
        vt_write(t->v, buf, len);
        n = vt_take_reply(t->v, reply, sizeof(reply));
    }
    ao_unlock(&g_lock);
    if (n)
        tty_reply_locked((const uint8_t *)reply, n);
}

void lterm_log(const char *line)
{
    lterm *t = lock_get();
    if (t)
        vt_log(t->v, line, LOG_RGB);
    ao_unlock(&g_lock);
}

int lterm_dump_text(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    lterm *t = lock_get();
    if (t) {
        char line[2048];
        int rows = vt_rows(t->v);
        for (int r = 0; r < rows; r++) {
            vt_row_text(t->v, r, line, sizeof(line));
            fprintf(f, "%s\n", line);
        }
    }
    ao_unlock(&g_lock);
    fclose(f);
    return 0;
}

/* The display is about to show VT 1: draw what changed. */
static void render(void *arg)
{
    lterm *t = arg;
    ao_lock(&g_lock);
    if (vt_dirty(t->v)) {
        int hold = 0;
        if (vt_modes(t->v) & VT_MODE_SYNC) {
            /* A synchronized update (mode 2026): wait for its end, a while. */
            uint64_t now = k_now_ns();
            if (!t->sync_since)
                t->sync_since = now;
            hold = now - t->sync_since < SYNC_MAX_NS;
        } else {
            t->sync_since = 0;
        }
        if (!hold && vt_render(t->v, t->surf.pixels, t->surf.stride, t->surf.width, t->surf.height, 0))
            t->surf.dirty = 1;
    }
    ao_unlock(&g_lock);
}

/* Hands the waiting bytes to the tty, in order: with k_lock held (which
 * keeps two of these from interleaving). Without g_lock: the tty's echo
 * comes back through lterm_output, which takes it. */
static void flush_locked(void *arg)
{
    (void)arg;
    for (;;) {
        uint8_t buf[256];
        ao_lock(&g_lock);
        size_t n = g_npending < sizeof(buf) ? g_npending : sizeof(buf);
        memcpy(buf, g_pending, n);
        ao_unlock(&g_lock);
        if (!n)
            return;
        tty_input_locked(buf, n);
        ao_lock(&g_lock);
        memmove(g_pending, g_pending + n, g_npending - n);
        g_npending -= n;
        ao_unlock(&g_lock);
    }
}

static kjob g_flush_job = {flush_locked, NULL, 0};

/* Now if k_lock is free, else on the agent, in line for it. */
static void flush_pending(void)
{
    if (kagent_try()) {
        flush_locked(NULL);
        ao_unlock(&k_lock);
    } else {
        kagent_post(&g_flush_job);
    }
}

void lterm_input_retry(void)
{
    ao_lock(&g_lock);
    size_t n = g_npending;
    ao_unlock(&g_lock);
    if (n)
        flush_pending();
}

/* Input for VT 1, on the display's thread. */
static void event(const display_event *e, void *arg)
{
    (void)arg;
    char out[128];
    int n = 0, req = 0;
    ao_lock(&g_lock);
    lterm *t = get();
    if (t) {
        n = vt_input(t->v, e->type, e->code, e->value, out, sizeof(out));
        req = vt_take_request(t->v);
    }
    if (n > 0) {
        /* Behind what waits already, never before it. */
        size_t room = PENDING_MAX - g_npending, take = (size_t)n < room ? (size_t)n : room;
        memcpy(g_pending + g_npending, out, take);
        g_npending += take;
        if (take < (size_t)n && !g_pending_told++)
            klog("terminal: input lost: the kernel lock has been held for long");
    }
    ao_unlock(&g_lock);
    if (n > 0)
        flush_pending();
    /* A touch the + menu ended (input.c releases what is held when it
     * opens) is no tap: no keyboard comes up for it. */
    if ((req & VT_REQUEST_KEYBOARD) && e->type == DISPLAY_EV_KEY && e->code == LXK_BTN_TOUCH && menu_is_open())
        req &= ~VT_REQUEST_KEYBOARD;
    if (req & VT_REQUEST_KEYBOARD)
        display_request_keyboard();
}

/* ---- the resume (quit.c), the keyboard's LEDs (input.c) -------------------------- */

typedef struct {
    char *buf;
    size_t len, cap;
    int failed;
} snapbuf;

static void snap_put(void *arg, const char *s, size_t n)
{
    snapbuf *b = arg;
    if (b->failed)
        return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 64 << 10;
        while (cap < b->len + n + 1)
            cap *= 2;
        char *p = realloc(b->buf, cap);
        if (!p) {
            b->failed = 1;
            return;
        }
        b->buf = p;
        b->cap = cap;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}

char *lterm_snapshot(size_t *len)
{
    snapbuf b = {0};
    *len = 0;
    if (!g_state)
        return NULL;   /* no VT 1 (the PC without a screen) */
    lterm *t = lock_get();
    if (t)
        vt_save(t->v, snap_put, &b);
    ao_unlock(&g_lock);
    if (b.failed) {
        free(b.buf);
        return NULL;
    }
    *len = b.len;
    return b.buf;
}

void lterm_restore(const char *buf, size_t len)
{
    lterm *t = lock_get();
    if (t) {
        vt_write(t->v, buf, len);
        char scratch[256];
        while (vt_take_reply(t->v, scratch, sizeof(scratch)))
            ;   /* (old text asks nothing; if it did, nobody would read the answer) */
    }
    ao_unlock(&g_lock);
}

unsigned lterm_leds(void)
{
    if (!g_state)
        return 0;
    lterm *t = lock_get();
    unsigned l = t ? vt_leds(t->v) : 0;
    ao_unlock(&g_lock);
    return l;
}

#ifdef AO_HOST
int lterm_host_wanted(void)
{
    return getenv("AO_SCREENSHOT") || getenv("AO_DISPLAY_INPUT") || getenv("AO_LOCALTERM");
}
#endif
