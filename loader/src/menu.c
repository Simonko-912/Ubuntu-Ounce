/* SPDX-License-Identifier: MIT
 *
 * The + menu (input.h): what + opens instead of quitting at once, drawn by
 * the display over whatever VT is showing (display_nx.c composes it into
 * each frame; display_host.c into the PC's screenshots).
 *
 *      Resume                         closes the menu
 *      Quit and save                  asks again; then nx/main.c (the PC's
 *                                     host/main.c) quits gracefully (quit.c)
 *      Save now                       persist_sync, on the k_lock agent's
 *                                     thread (kagent.c)
 *      Switch to the desktop / the terminal
 *      Software keyboard
 *   and a line that says HOME pauses ubuntu-ounce with everything running.
 *
 * The same box asks the question at a start after a quit that kept VT 1
 * (quit.c, resume_terminal=1): Show it again (the shell starts in its
 * directory), or Start fresh; B is Start fresh, + Show it.
 *
 * Input: a controller's D-pad or left stick moves, A chooses, B or + closes
 * (input.c gives the buttons; B in the Quit question goes back); the USB
 * keyboard's arrows, Enter and Escape do the same; a tap on a line chooses
 * it, a tap outside closes. While the menu is open nothing else gets any
 * input (menu_filter takes every event the display delivers); what the
 * VTs had held when it opened went up there first (in_release_held).
 *
 * It must work when the programs, or a system call holding k_lock, hang:
 * opening, drawing, closing and quitting take only the menu's own lock.
 * Only Save now needs k_lock, as a job for the k_lock agent, and the menu
 * says "Saving..." until that is done. The actions that call other modules
 * (the display's VT switch, the software keyboard, the agent, the release
 * of what was held) run after the menu's lock is let go: the display may
 * hold its own lock while it asks for the menu's pixels, and the VTs that
 * get the releases ask whether the menu is open.
 */
#include "kernel.h"
#include "hooks.h"
#include "gfx.h"
#include "input.h"
#include "localterm.h"
#include "vt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The box: COLS x ROWS cells of the terminal's font, in the middle of the
 * 1920x1080 screen (clear of the overlays' top and bottom rows). */
#define COLS 62
#define ROWS 13
#define BOX_W (COLS * VT_CELL_W)
#define BOX_H (ROWS * VT_CELL_H)

#define RGB_BG 0x1e2430u
#define RGB_BORDER 0x61afefu
#define RGB_TEXT 0xd0d0d0u
#define RGB_SEL_BG 0x3e4a5eu
#define RGB_SEL 0xffffffu
#define RGB_DIM 0x7f848eu
#define RGB_STATUS 0xe5c07bu
#define RGB_WARN 0xe06c75u

enum { E_RESUME, E_QUIT, E_SAVE, E_SWITCH, E_KEYBOARD, NENTRY };
/* The question at a start after a quit (menu_ask_resume): its two lines. */
enum { Q_SHOW, Q_FRESH, NQ };
#define Q_ROW 5                     /* the box's row of its first line */

static ao_lock_t g_lock;            /* zero: unlocked, on both platforms */
static int g_open;
static int g_asking;                /* the box asks the question instead of the menu */
static int g_answer = -1;           /* its answer: 1 show it, 0 start fresh; -1 none yet */
static char g_ask_dir[64];
static int g_sel;
static int g_confirm;               /* Quit asked once: A again quits */
static volatile int g_quit;         /* the quit was confirmed */
static int g_quitting;
static int g_saving;
static char g_status[96];
static int g_status_warn;
static unsigned g_version = 1;      /* what is shown changed */

static uint32_t *g_px;              /* the box's pixels, drawn on demand */
static unsigned g_drawn;            /* the version they show */
static menu_overlay g_ov;

/* Save now: a job for the k_lock agent (kagent.c), when it was asked for. */
static uint64_t g_save_t0;

/* Deferred actions (after g_lock). */
enum { A_NONE, A_SWITCH, A_KEYBOARD, A_SAVE };

static void changed(void) { g_version++; }

static void set_status(const char *s, int warn)
{
    snprintf(g_status, sizeof(g_status), "%s", s);
    g_status_warn = warn;
    changed();
}

int menu_is_open(void)
{
    ao_lock(&g_lock);
    int o = g_open;
    ao_unlock(&g_lock);
    return o;
}

int menu_quit_requested(void) { return g_quit; }

void menu_request_quit(void)
{
    ao_lock(&g_lock);
    g_quit = 1;
    ao_unlock(&g_lock);
}

void menu_open(void)
{
    ao_lock(&g_lock);
    if (!g_open) {
        g_open = 1;
        g_sel = E_RESUME;
        g_confirm = 0;
        if (!g_saving)
            g_status[0] = 0;
        changed();
    }
    ao_unlock(&g_lock);
    in_release_held();   /* what the VTs have held goes up there: none of it lives on under the menu */
    klog("menu: open (+)");
}

void menu_status(const char *text)
{
    ao_lock(&g_lock);
    set_status(text, 0);
    ao_unlock(&g_lock);
}

void menu_ask_resume(const char *dir)
{
    ao_lock(&g_lock);
    g_open = 1;
    g_asking = 1;
    g_answer = -1;
    g_sel = Q_SHOW;
    snprintf(g_ask_dir, sizeof(g_ask_dir), "%s", dir && dir[0] ? dir : "/");
    changed();
    ao_unlock(&g_lock);
    in_release_held();
    klog("menu: asking whether to show the last session's terminal");
}

int menu_ask_answer(int otherwise)
{
    ao_lock(&g_lock);
    int a = g_answer;
    if (a < 0 && otherwise >= 0) {
        a = g_answer = otherwise;   /* nobody answered in time */
        g_open = g_asking = 0;
        changed();
    }
    ao_unlock(&g_lock);
    return a;
}

/* The question answered (A on a line, B, +, Enter, Escape, a tap). g_lock held. */
static void answer(int a)
{
    g_answer = a;
    g_open = g_asking = 0;
    changed();
}

/* The switch entry's words, from the VT showing now. */
static const char *switch_label(int active)
{
    return active == GFX_VT ? "Switch to the terminal (VT 1)" : "Switch to the desktop (VT 7)";
}

/* ---- Save now ---------------------------------------------------------------------- */

/* On the k_lock agent's thread, k_lock held: the agent waits for it, never
 * the display's thread, and the menu says "Saving..." until then. */
static void save_now(void *arg)
{
    (void)arg;
    persist_sync(1);
    char msg[64];
    ao_lock(&g_lock);
    snprintf(msg, sizeof(msg), "Saved (%.1f s).", (double)(k_now_ns() - g_save_t0) / 1e9);
    g_saving = 0;
    set_status(msg, 0);
    ao_unlock(&g_lock);
    klog("menu: %s", msg);
}
static kjob g_save_job = {save_now, NULL, 0};

/* ---- choosing ------------------------------------------------------------------------- */

/* Entry e chosen (A, Enter, a tap). g_lock held; returns a deferred action. */
static int choose(int e)
{
    switch (e) {
    case E_RESUME:
        g_open = 0;
        break;
    case E_QUIT:
        if (!g_confirm) {
            g_confirm = 1;
            set_status("Quit and save? Press A again to quit, B to go back.", 1);
            return A_NONE;
        }
        g_quitting = 1;
        g_quit = 1;
        set_status("Quitting: programs are asked to save their work...", 1);
        return A_NONE;
    case E_SAVE:
        if (!k_state_dir) {
            set_status("Nothing is saved here: persist=0 in ubuntu-ounce.cfg.", 1);
            return A_NONE;
        }
        if (g_saving)
            return A_NONE;
        g_saving = 1;
        g_save_t0 = k_now_ns();
        set_status("Saving...", 0);
        return A_SAVE;
    case E_SWITCH:
        return A_SWITCH;
    case E_KEYBOARD:
        g_open = 0;
        changed();
        return A_KEYBOARD;
    }
    changed();
    return A_NONE;
}

static void move(int d)
{
    g_sel = (g_sel + d + NENTRY) % NENTRY;
    if (g_confirm) {
        g_confirm = 0;   /* moving away from Quit takes the question back */
        g_status[0] = 0;
    }
    changed();
}

/* B, Escape: back from the question, or close. */
static void back(void)
{
    if (g_confirm) {
        g_confirm = 0;
        g_status[0] = 0;
    } else {
        g_open = 0;
    }
    changed();
}

static void act(int a)
{
    switch (a) {
    case A_SWITCH: {
        int from = display_active();
        display_switch(from == GFX_VT ? 1 : GFX_VT);
        int shown = display_active();   /* (the display's lock, before the menu's) */
        ao_lock(&g_lock);
        if (shown == from) {
            set_status(from == GFX_VT ? "The terminal is not there." : "The desktop is not running: startx starts it.",
                       1);
        } else {
            g_open = 0;
            changed();
        }
        ao_unlock(&g_lock);
        break;
    }
    case A_KEYBOARD:
        display_request_keyboard();
        break;
    case A_SAVE:
        kagent_post(&g_save_job);
        break;
    }
}

void menu_button(int b)
{
    int a = A_NONE;
    int closed = 0;
    ao_lock(&g_lock);
    if (g_open && g_asking) {
        /* The question: A takes the chosen line, B is Start fresh, + Show. */
        switch (b) {
        case MENU_UP:
        case MENU_DOWN:
            g_sel = g_sel == Q_SHOW ? Q_FRESH : Q_SHOW;
            changed();
            break;
        case MENU_A: answer(g_sel == Q_SHOW); break;
        case MENU_B: answer(0); break;
        case MENU_PLUS: answer(1); break;
        }
        ao_unlock(&g_lock);
        return;
    }
    if (g_open && !g_quitting) {
        switch (b) {
        case MENU_UP: move(-1); break;
        case MENU_DOWN: move(1); break;
        case MENU_A: a = choose(g_sel); break;
        case MENU_B: back(); break;
        case MENU_PLUS:
            g_open = 0;
            changed();
            break;
        }
        closed = !g_open;
    }
    ao_unlock(&g_lock);
    act(a);
    if (closed)
        klog("menu: closed");
}

/* ---- the keyboard, the touch screen ------------------------------------------------ */

static int g_touch_x, g_touch_y, g_touch_down;

int menu_filter(int type, int code, int value)
{
    ao_lock(&g_lock);
    int open = g_open;
    ao_unlock(&g_lock);
    if (!open)
        return 0;
    if (type == DISPLAY_EV_ABS) {
        if (code == LX_ABS_X || code == LX_ABS_MT_POSITION_X)
            g_touch_x = value;
        else if (code == LX_ABS_Y || code == LX_ABS_MT_POSITION_Y)
            g_touch_y = value;
        return 1;
    }
    if (type != DISPLAY_EV_KEY)
        return 1;   /* the mouse's motion, text: taken, not used */
    if (code == LX_BTN_TOUCH) {
        if (value == 1) {
            g_touch_down = 1;
        } else if (value == 0 && g_touch_down) {
            /* A tap: on an entry's line it chooses it, outside it closes. */
            g_touch_down = 0;
            int x0 = (1920 - BOX_W) / 2, y0 = (1080 - BOX_H) / 2;
            int col = (g_touch_x - x0) / VT_CELL_W, row = (g_touch_y - y0) / VT_CELL_H;
            int a = A_NONE;
            ao_lock(&g_lock);
            if (g_asking) {
                /* (a tap outside does not answer the question) */
                if (g_touch_x >= x0 && g_touch_y >= y0 && col < COLS && row >= Q_ROW && row < Q_ROW + NQ)
                    answer(row == Q_ROW + Q_SHOW);
            } else if (g_touch_x < x0 || g_touch_y < y0 || col >= COLS || row >= ROWS) {
                if (!g_quitting)
                    back();
            } else if (row >= 2 && row < 2 + NENTRY && !g_quitting) {
                if (g_sel != row - 2)
                    move(row - 2 - g_sel);
                a = choose(g_sel);
            }
            ao_unlock(&g_lock);
            act(a);
        }
        return 1;
    }
    if (value == 0)
        return 1;
    switch (code) {   /* (repeats move too; only presses choose and close) */
    case LXK_UP: menu_button(MENU_UP); break;
    case LXK_DOWN:
    case LXK_TAB: menu_button(MENU_DOWN); break;
    case LXK_ENTER:
    case LXK_KPENTER:
        if (value == 1)
            menu_button(MENU_A);
        break;
    case LXK_ESC:
        if (value == 1)
            menu_button(MENU_B);
        break;
    }
    return 1;
}

/* ---- drawing ---------------------------------------------------------------------------- */

/* The menu's lines, as text (without the box). g_lock held. */
static void line_of(int row, char *buf, size_t len, uint32_t *fg, uint32_t *bg, int active)
{
    static const char *const names[NENTRY] = {"Resume", "Quit and save", "Save now", "", "Software keyboard"};
    *fg = RGB_TEXT;
    *bg = RGB_BG;
    buf[0] = 0;
    if (g_asking && row > 0) {
        static const char *const q[NQ] = {"Show it again: the shell starts in that directory", "Start fresh"};
        if (row == 2) {
            snprintf(buf, len, "ubuntu-ounce kept the last session's terminal.");
        } else if (row == 3) {
            snprintf(buf, len, "Its shell was in %.40s.", g_ask_dir);
        } else if (row >= Q_ROW && row < Q_ROW + NQ) {
            int sel = row - Q_ROW == g_sel;
            snprintf(buf, len, "%s %s", sel ? ">" : " ", q[row - Q_ROW]);
            if (sel) {
                *fg = RGB_SEL;
                *bg = RGB_SEL_BG;
            }
        } else if (row == 8) {
            snprintf(buf, len, "Its programs were closed; only the screen comes back.");
            *fg = RGB_DIM;
        } else if (row == 11) {
            snprintf(buf, len, "D-pad: choose    A: select    B: start fresh");
            *fg = RGB_DIM;
        }
        return;
    }
    if (row == 0) {
        snprintf(buf, len, "ubuntu-ounce");
        *fg = RGB_BORDER;
    } else if (row >= 2 && row < 2 + NENTRY) {
        int e = row - 2;
        const char *name = e == E_SWITCH ? switch_label(active) : names[e];
        int sel = e == g_sel;
        snprintf(buf, len, "%s %s", sel ? ">" : " ", name);
        if (sel) {
            *fg = RGB_SEL;
            *bg = RGB_SEL_BG;
        }
        if (e == E_QUIT && g_confirm)
            *fg = RGB_WARN;
    } else if (row == 8) {
        snprintf(buf, len, "%.*s", COLS - 4, g_status);   /* (within the box) */
        *fg = g_status_warn ? RGB_WARN : RGB_STATUS;
    } else if (row == 10) {
        snprintf(buf, len, "HOME pauses ubuntu-ounce with everything still running");
        *fg = RGB_DIM;
    } else if (row == 11) {
        snprintf(buf, len, "D-pad: choose    A: select    B or +: close");
        *fg = RGB_DIM;
    }
}

static void draw(int active)
{
    for (int i = 0; i < BOX_W * BOX_H; i++)
        g_px[i] = RGB_BG;
    /* The border: the font's box-drawing characters. */
    char top[COLS * 3 + 8], bottom[COLS * 3 + 8], side[8];
    size_t t = 0, b = 0;
    for (int c = 0; c < COLS; c++) {
        const char *tc = c == 0 ? "┌" : c == COLS - 1 ? "┐" : "─";
        const char *bc = c == 0 ? "└" : c == COLS - 1 ? "┘" : "─";
        memcpy(top + t, tc, 3);
        memcpy(bottom + b, bc, 3);
        t += 3;
        b += 3;
    }
    top[t] = bottom[b] = 0;
    snprintf(side, sizeof(side), "│");
    vt_draw_text(g_px, BOX_W, BOX_W, BOX_H, 0, 0, top, RGB_BORDER, RGB_BG);
    vt_draw_text(g_px, BOX_W, BOX_W, BOX_H, 0, (ROWS - 1) * VT_CELL_H, bottom, RGB_BORDER, RGB_BG);
    for (int r = 1; r < ROWS - 1; r++) {
        vt_draw_text(g_px, BOX_W, BOX_W, BOX_H, 0, r * VT_CELL_H, side, RGB_BORDER, RGB_BG);
        vt_draw_text(g_px, BOX_W, BOX_W, BOX_H, (COLS - 1) * VT_CELL_W, r * VT_CELL_H, side, RGB_BORDER, RGB_BG);
    }
    for (int r = 0; r < ROWS - 1; r++) {
        char text[COLS + 1];
        uint32_t fg, bg;
        line_of(r, text, sizeof(text), &fg, &bg, active);
        if (!text[0])
            continue;
        int x = 2 * VT_CELL_W;
        if (r == 0) {
            /* The title sits in the top border: " ubuntu-ounce ". */
            char title[COLS + 4];
            snprintf(title, sizeof(title), " %s ", text);
            vt_draw_text(g_px, BOX_W, BOX_W, BOX_H, x, 0, title, fg, bg);
            continue;
        }
        if (bg != RGB_BG)   /* the chosen line: its band across the box */
            for (int y = r * VT_CELL_H; y < (r + 1) * VT_CELL_H; y++)
                for (int xx = VT_CELL_W; xx < (COLS - 1) * VT_CELL_W; xx++)
                    g_px[(size_t)y * BOX_W + xx] = bg;
        vt_draw_text(g_px, BOX_W, BOX_W, BOX_H, x, r * VT_CELL_H, text, fg, bg);
    }
}

const menu_overlay *menu_overlay_get(void)
{
    int active = display_active();   /* (the display's lock: before the menu's) */
    ao_lock(&g_lock);
    if (!g_open) {
        ao_unlock(&g_lock);
        return NULL;
    }
    if (!g_px)
        g_px = malloc(sizeof(uint32_t) * BOX_W * BOX_H);
    if (!g_px) {
        ao_unlock(&g_lock);
        return NULL;
    }
    unsigned v = g_version * 2 + (active == GFX_VT);   /* the switch line follows the VT */
    if (g_drawn != v) {
        draw(active);
        g_drawn = v;
    }
    g_ov = (menu_overlay){(1920 - BOX_W) / 2, (1080 - BOX_H) / 2, BOX_W, BOX_H, BOX_W, g_px, v};
    ao_unlock(&g_lock);
    return &g_ov;
}

size_t menu_text(char *buf, size_t len)
{
    int active = display_active();
    size_t n = 0;
    if (!len)
        return 0;
    buf[0] = 0;
    ao_lock(&g_lock);
    for (int r = 0; g_open && r < ROWS - 1; r++) {
        char text[COLS + 1];
        uint32_t fg, bg;
        line_of(r, text, sizeof(text), &fg, &bg, active);
        size_t l = strlen(text);
        if (!l || n + l + 2 > len)
            continue;
        memcpy(buf + n, text, l);
        n += l;
        buf[n++] = '\n';
        buf[n] = 0;
    }
    ao_unlock(&g_lock);
    return n;
}
