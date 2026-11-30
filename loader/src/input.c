/* SPDX-License-Identifier: MIT
 *
 * The input devices' rules, the same on both platforms (input.h): the
 * console's input_nx.c feeds it hid's states, the PC's input_host.c the
 * tests' commands.
 *
 * The display's events: every one the display delivers comes through
 * display_input, the displays' own (the controller's mapping, the touch
 * screen, the software keyboard, the PC's injected ones) and this file's.
 * While the + menu is open it takes them (menu_filter). Otherwise an event
 * goes to the active VT, but a key's or a button's release goes to the VT
 * that got its press, and a repeat only to that VT: a VT switch in between
 * leaves nothing held anywhere. When the menu opens, everything held goes
 * up where it was pressed (in_release_held), as Linux's input core
 * releases a handler's keys when it lets the device go, and X's server
 * when it leaves its VT: neither VT 1's Shift nor X's own autorepeat
 * outlives a key let go under the menu. The releases that come later go
 * nowhere.
 *
 * The USB keyboard: HID usages become Linux key codes (Linux's own table,
 * hid-input.c's hid_keyboard), delivered as the display's key events
 * (display_input), so they reach whatever the active VT is: VT 1 and the
 * shared tty behind it, or X through event0. Autorepeat is the input
 * core's: the key pressed last repeats, after event0's REP_DELAY and every
 * REP_PERIOD (250 and 33 ms, or what EVIOCSREP set), until any key is
 * released or another is pressed; a key held over the menu's opening or
 * closing stops repeating. The LEDs follow the active VT's lock keys.
 *
 * The USB mouse: motion, both wheels and five buttons, as the display's
 * events: event2 for X, and VT 1, which scrolls with the wheel and clicks
 * for a program that asked for the mouse (vt.c).
 *
 * The controllers. Each one the platform reports is the gamepad of a slot
 * (evdev.c, /dev/input/event3 and up, js0 and up), taken in turn as they
 * connect and given back as they go, each change logged once. A controller
 * is the terminal's keyboard and pointer, as before (display_nx.c's
 * mapping of the buttons the caller gets back), until a program opens its
 * gamepad; from then until the program closes it, its buttons and sticks
 * go to the gamepad only. Its state reaches the gamepad either way (with
 * nobody reading, nothing is queued), so a program that opens it finds
 * the buttons and sticks as they are.
 *
 * The + button. On a controller that is the terminal's, it opens the menu
 * (menu.c). On one a program has, + is BTN_START, and holding it for
 * PLUS_HOLD_NS opens the menu (the program sees + released first). While
 * the menu is open it has every controller (D-pad or left stick, A, B, +)
 * and every key and tap (menu_filter): nothing reaches the terminal, X or
 * a gamepad, which is left at rest. Buttons held when the menu opens or
 * closes, when a program closes the controller's gamepad, or across a
 * pause of the frames (the software keyboard, HOME), count as released
 * until they are let go: none leaks into the terminal. Without a screen
 * (gpu_fb=0, or the GPU's own presenter: display_can_show_menu) there is
 * no menu to see: + held for HEADLESS_QUIT_NS quits, whoever has the
 * controller (a program's gamepad still gets + as BTN_START).
 */
#include "kernel.h"
#include "gfx.h"
#include "input.h"
#include "localterm.h"

#include <stdio.h>
#include <string.h>

/* ---- the choices ---------------------------------------------------------------- */
#define PLUS_HOLD_NS 1000000000ULL      /* a program's gamepad: + held this long opens the menu */
#define HEADLESS_QUIT_NS 2000000000ULL  /* no screen: + held this long quits */
#define PAUSE_NS 250000000ULL           /* frames this far apart: buttons held now came during the gap */
#define MENU_REP_DELAY_NS 400000000ULL  /* the menu: Up and Down repeat after this... */
#define MENU_REP_EVERY_NS 120000000ULL  /* ...this often */

static ao_lock_t g_lock;   /* zero is an unlocked mutex on both platforms */

/* ---- the display's events ---------------------------------------------------------- */

/* Its own lock: taken after g_lock (in_keyboard and in_pad_frame deliver
 * with g_lock held), before the menu's, the display's and the
 * subscribers' (the terminal's, evdev.c's). */
static ao_lock_t g_route;
static uint8_t g_down_vt[LX_KEY_MAX + 1];   /* the VT a key's press went to; 0: it is up */

static int is_key(int type, int code) { return type == DISPLAY_EV_KEY && code >= 0 && code <= LX_KEY_MAX; }

void display_input(int type, int code, int value)
{
    ao_lock(&g_route);
    int vt = 0;
    if (is_key(type, code) && value == 0) {
        vt = g_down_vt[code];
        g_down_vt[code] = 0;
        if (!vt)
            menu_filter(type, code, value);   /* a press the menu took (a tap on it ends) */
    } else if (!menu_filter(type, code, value)) {
        vt = display_active();
        if (is_key(type, code)) {
            if (value != 2)
                g_down_vt[code] = (uint8_t)vt;
            else if (g_down_vt[code] != vt)
                vt = 0;   /* a repeat of a press this VT never got */
        }
    }
    if (vt)
        display_deliver(vt, type, code, value);
    ao_unlock(&g_route);
}

void in_release_held(void)
{
    ao_lock(&g_route);
    for (int code = 0; code <= LX_KEY_MAX; code++) {
        int vt = g_down_vt[code];
        if (!vt)
            continue;
        g_down_vt[code] = 0;
        display_deliver(vt, DISPLAY_EV_KEY, code, 0);
    }
    ao_unlock(&g_route);
}

/* ---- the USB keyboard -------------------------------------------------------------- */

/* HID usages (the keyboard page) as Linux key codes: Linux's hid_keyboard
 * table (drivers/hid/hid-input.c), 0 where it has none. 224-231 are the
 * modifiers. */
static const uint8_t g_usage[256] = {
    0,   0,   0,   0,   30,  48,  46,  32,  18,  33,  34,  35,  23,  36,  37,  38,  /* 0x00 */
    50,  49,  24,  25,  16,  19,  31,  20,  22,  47,  17,  45,  21,  44,  2,   3,   /* 0x10 */
    4,   5,   6,   7,   8,   9,   10,  11,  28,  1,   14,  15,  57,  12,  13,  26,  /* 0x20 */
    27,  43,  43,  39,  40,  41,  51,  52,  53,  58,  59,  60,  61,  62,  63,  64,  /* 0x30 */
    65,  66,  67,  68,  87,  88,  99,  70,  119, 110, 102, 104, 111, 107, 109, 106, /* 0x40 */
    105, 108, 103, 69,  98,  55,  74,  78,  96,  79,  80,  81,  75,  76,  77,  71,  /* 0x50 */
    72,  73,  82,  83,  86,  127, 116, 117, 183, 184, 185, 186, 187, 188, 189, 190, /* 0x60 */
    191, 192, 193, 194, 134, 138, 130, 132, 128, 129, 131, 137, 133, 135, 136, 113, /* 0x70 */
    115, 114, 0,   0,   0,   121, 0,   89,  93,  124, 92,  94,  95,  0,   0,   0,   /* 0x80 */
    122, 123, 90,  91,  85,  0,   0,   0,   0,   0,   0,   0,   111, 0,   0,   0,   /* 0x90 */
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   /* 0xa0 */
    0,   0,   0,   0,   0,   0,   179, 180, 0,   0,   0,   0,   0,   0,   0,   0,   /* 0xb0 */
    0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   /* 0xc0 */
    0,   0,   0,   0,   0,   0,   0,   0,   111, 0,   0,   0,   0,   0,   0,   0,   /* 0xd0 */
    29,  42,  56,  125, 97,  54,  100, 126, 164, 166, 165, 163, 161, 115, 114, 113, /* 0xe0 */
    150, 158, 159, 128, 136, 177, 178, 176, 142, 152, 173, 140, 0,   0,   0,   0,   /* 0xf0 */
};

static uint64_t g_kprev[4];     /* the usages down in the last sample */
static int g_kconn = -1;        /* the last connected flag (-1: none seen yet) */
static int g_rep_code;          /* the key that repeats (0: none) */
static uint64_t g_rep_next;
static int g_menu_seen;         /* menu_is_open() as the keyboard last saw it */

/* The menu opened or closed: what repeats stops (it would type into the
 * other side). g_lock held. */
static void kbd_menu_check(void)
{
    int open = menu_is_open();
    if (open != g_menu_seen) {
        g_menu_seen = open;
        g_rep_code = 0;
    }
}

void in_keyboard(const uint64_t keys[4], int connected, uint64_t now)
{
    ao_lock(&g_lock);
    kbd_menu_check();
    if (connected != g_kconn) {
        if (connected || g_kconn > 0)
            klog("input: USB keyboard %s", connected ? "connected" : "disconnected");
        g_kconn = connected;
    }
    int delay, period;
    evdev_kbd_rep(&delay, &period);
    for (int w = 0; w < 4; w++) {
        uint64_t changed = keys[w] ^ g_kprev[w];
        while (changed) {
            int bit = __builtin_ctzll(changed);
            changed &= changed - 1;
            int code = g_usage[w * 64 + bit];
            if (!code)
                continue;
            if (keys[w] >> bit & 1) {
                display_input(DISPLAY_EV_KEY, code, 1);
                /* Linux's input core: the key pressed last repeats (if
                 * there is a delay and a period: EVIOCSREP can turn it off). */
                g_rep_code = delay > 0 && period > 0 ? code : 0;
                g_rep_next = now + (uint64_t)delay * 1000000ULL;
            } else {
                display_input(DISPLAY_EV_KEY, code, 0);
                g_rep_code = 0;   /* any release stops it (input_pass_values) */
            }
        }
        g_kprev[w] = keys[w];
    }
    ao_unlock(&g_lock);
}

void in_tick(uint64_t now)
{
    ao_lock(&g_lock);
    kbd_menu_check();
    if (g_rep_code && now >= g_rep_next) {
        int delay, period;
        evdev_kbd_rep(&delay, &period);
        if (period <= 0) {
            g_rep_code = 0;
        } else {
            display_input(DISPLAY_EV_KEY, g_rep_code, 2);
            uint64_t p = (uint64_t)period * 1000000ULL;
            /* One at a time: frames that come late do not burst. */
            g_rep_next = now >= g_rep_next + p ? now + p : g_rep_next + p;
        }
    }
    ao_unlock(&g_lock);
}

unsigned in_keyboard_leds(void)
{
    int vt = display_active();
    if (vt == 1)
        return lterm_leds();
    if (vt == GFX_VT)
        return evdev_kbd_leds();
    return 0;
}

/* ---- the USB mouse ----------------------------------------------------------------- */

static uint32_t g_mbuttons;
static int g_mconn = -1;
static int g_wheel_unit = 1;     /* hid's wheel turn per notch: 1, or 120 (as Windows counts) */
static int g_wheel_acc[2];

/* hid's buttons (HidMouseButton) as Linux's: forward is BTN_EXTRA, back
 * BTN_SIDE, as usbhid makes a mouse's fourth and fifth. */
static const uint16_t g_mouse_btn[5] = {LX_BTN_LEFT, LX_BTN_RIGHT, LX_BTN_MIDDLE, LX_BTN_EXTRA, LX_BTN_SIDE};

/* Wheel turns in hid's units as notches, the rest kept for the next. */
static int wheel_notches(int i, int delta)
{
    int a = delta < 0 ? -delta : delta;
    if (a >= 60 && g_wheel_unit == 1) {
        g_wheel_unit = 120;
        klog("input: the mouse's wheel counts 120 to a notch");
    }
    g_wheel_acc[i] += delta;
    int n = g_wheel_acc[i] / g_wheel_unit;
    g_wheel_acc[i] -= n * g_wheel_unit;
    return n;
}

void in_mouse(int dx, int dy, int wheel_x, int wheel_y, uint32_t buttons, int connected)
{
    ao_lock(&g_lock);
    if (connected != g_mconn) {
        if (connected || g_mconn > 0)
            klog("input: USB mouse %s", connected ? "connected" : "disconnected");
        g_mconn = connected;
    }
    if (!connected) {
        dx = dy = wheel_x = wheel_y = 0;
        buttons = 0;
    }
    /* Motion first: VT 1 clicks where the pointer is after it. */
    if (dx)
        display_input(DISPLAY_EV_REL, LX_REL_X, dx);
    if (dy)
        display_input(DISPLAY_EV_REL, LX_REL_Y, dy);
    int v = wheel_y ? wheel_notches(0, wheel_y) : 0, h = wheel_x ? wheel_notches(1, wheel_x) : 0;
    if (v)
        display_input(DISPLAY_EV_REL, LX_REL_WHEEL, v);   /* positive: away from the user, as Linux's */
    if (h)
        display_input(DISPLAY_EV_REL, LX_REL_HWHEEL, h);
    uint32_t changed = (buttons ^ g_mbuttons) & 0x1f;
    for (int b = 0; b < 5; b++)
        if (changed >> b & 1)
            display_input(DISPLAY_EV_KEY, g_mouse_btn[b], (int)(buttons >> b & 1));
    g_mbuttons = buttons & 0x1f;
    ao_unlock(&g_lock);
}

/* ---- the controllers --------------------------------------------------------------- */

typedef struct {
    int kind;               /* what is there (IN_KIND_NONE: nothing) */
    int slot;               /* its gamepad slot; -1: none was free */
    uint64_t seen;          /* the last frame's time */
    uint64_t held;          /* the buttons that counted last frame */
    uint64_t swallow;       /* held across the menu or a pause: not counted until let go */
    uint64_t plus_since;    /* + held since (a program's gamepad, or no screen) */
    int menu_open;          /* menu_is_open() as this controller last saw it */
    int menu_rep;           /* the menu's Up or Down that repeats */
    uint64_t menu_rep_next;
    int at_rest;            /* the gamepad was given a neutral state (the menu is open) */
    int program;            /* a program had its gamepad last frame */
    unsigned strong, weak;  /* the rumble last returned */
    int swallow_next;       /* in_swallow_held: the next frame's held buttons are swallowed */
} padst;

static padst g_pads[IN_MAX_IDS];
static int g_slot_of[IN_MAX_PADS];   /* id + 1 of the controller in each slot; 0: free */

void in_swallow_held(void)
{
    ao_lock(&g_lock);
    for (int i = 0; i < IN_MAX_IDS; i++)
        g_pads[i].swallow_next = 1;
    g_rep_code = 0;
    ao_unlock(&g_lock);
}

static void pad_label(int id, char *buf, size_t len)
{
    if (id == 0)
        snprintf(buf, len, "the handheld controller");
    else
        snprintf(buf, len, "controller %d", id);
}

/* A controller came, went or changed kind. g_lock held. */
static void pad_plug(int id, padst *s, const in_pad *p, uint64_t now)
{
    char label[32];
    pad_label(id, label, sizeof(label));
    if (s->kind) {
        if (s->slot >= 0) {
            evdev_pad_detach(s->slot);
            g_slot_of[s->slot] = 0;
        }
        klog("input: %s (%s) disconnected", label, in_kind_name(s->kind));
    }
    memset(s, 0, sizeof(*s));
    s->slot = -1;
    s->kind = p->kind;
    if (!p->kind)
        return;
    for (int i = 0; i < IN_MAX_PADS && s->slot < 0; i++)
        if (!g_slot_of[i])
            s->slot = i;
    if (s->slot >= 0) {
        g_slot_of[s->slot] = id + 1;
        evdev_pad_attach(s->slot, p->kind);
        klog("input: %s (%s) connected: /dev/input/event%d and /dev/input/js%d", label, in_kind_name(p->kind),
             IN_FIRST_PAD_EVENT + s->slot, s->slot);
    } else {
        klog("input: %s (%s) connected; no gamepad slot is free", label, in_kind_name(p->kind));
    }
    s->swallow = p->buttons;   /* what it came with held does not count */
    s->seen = now;
    s->menu_open = menu_is_open();
}

/* The menu's buttons of one controller, the menu open. g_lock held. */
static void pad_menu(padst *s, uint64_t eff, uint64_t down, uint64_t now)
{
    static const struct {
        uint64_t bits;
        int b;
    } map[] = {
        {IN_PAD_UP | IN_PAD_STICKL_UP, MENU_UP},
        {IN_PAD_DOWN | IN_PAD_STICKL_DOWN, MENU_DOWN},
        {IN_PAD_A, MENU_A},
        {IN_PAD_B, MENU_B},
        {IN_PAD_PLUS, MENU_PLUS},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
        if (down & map[i].bits) {
            menu_button(map[i].b);
            if (map[i].b == MENU_UP || map[i].b == MENU_DOWN) {
                s->menu_rep = map[i].b;
                s->menu_rep_next = now + MENU_REP_DELAY_NS;
            }
        }
    uint64_t rep_bits = s->menu_rep == MENU_UP ? (IN_PAD_UP | IN_PAD_STICKL_UP)
                      : s->menu_rep == MENU_DOWN ? (IN_PAD_DOWN | IN_PAD_STICKL_DOWN) : 0;
    if (!(eff & rep_bits)) {
        s->menu_rep = 0;
    } else if (now >= s->menu_rep_next) {
        menu_button(s->menu_rep);
        s->menu_rep_next = now + MENU_REP_EVERY_NS;
    }
}

/* No screen to show the menu on (display_can_show_menu): + held for
 * HEADLESS_QUIT_NS quits, logged when it is pressed; whoever has the
 * controller gets + all the same. g_lock held. */
static void headless_plus(padst *s, uint64_t eff, uint64_t down, uint64_t now)
{
    s->plus_since = (eff & IN_PAD_PLUS) ? (s->plus_since ? s->plus_since : now) : 0;
    if ((down & IN_PAD_PLUS) && !menu_quit_requested())
        klog("input: + pressed; there is no screen for the menu: hold it %u s to quit",
             (unsigned)(HEADLESS_QUIT_NS / 1000000000ULL));
    if (s->plus_since && now - s->plus_since >= HEADLESS_QUIT_NS && !menu_quit_requested()) {
        klog("input: + held: quitting");
        menu_request_quit();
    }
}

int in_pad_frame(int id, const in_pad *p, uint64_t now, uint64_t *term)
{
    *term = 0;
    if (id < 0 || id >= IN_MAX_IDS)
        return 0;
    ao_lock(&g_lock);
    padst *s = &g_pads[id];
    if (p->kind != s->kind)
        pad_plug(id, s, p, now);
    if (!s->kind) {
        ao_unlock(&g_lock);
        return 0;
    }
    uint64_t b = p->buttons;
    if ((s->seen && now - s->seen > PAUSE_NS) || s->swallow_next)
        s->swallow |= b;   /* pressed during the gap (the software keyboard's A, its +) */
    s->swallow_next = 0;
    s->seen = now;
    int open = menu_is_open();
    if (open != s->menu_open) {
        s->menu_open = open;
        s->swallow |= b;   /* what opened or closed the menu does not go on past it */
        s->menu_rep = 0;
        s->plus_since = 0;
    }
    int program = s->slot >= 0 && evdev_pad_open(s->slot);
    if (program != s->program && !open) {
        char label[32];
        pad_label(id, label, sizeof(label));
        if (program) {
            klog("input: %s is a program's gamepad now (/dev/input/event%d): it no longer types; hold + to open "
                 "the menu",
                 label, IN_FIRST_PAD_EVENT + s->slot);
        } else {
            klog("input: %s types into the terminal again", label);
            /* What the program's player still holds stays the program's
             * until let go: an A held as it quits is no Enter, + no menu. */
            s->swallow |= b;
        }
        s->program = program;
        s->plus_since = 0;
    }
    s->swallow &= b;       /* let go: counts again from its next press */
    uint64_t eff = b & ~s->swallow;
    uint64_t down = eff & ~s->held;
    int ours = 0;
    if (open) {
        pad_menu(s, eff, down, now);
        if (!menu_is_open()) {
            s->menu_open = 0;
            eff = 0;
            s->swallow |= b;   /* closed by this press: it stays the menu's */
        }
        if (s->slot >= 0 && !s->at_rest) {
            evdev_pad_state(s->slot, 0, 0, 0, 0, 0);   /* a program sees the controller at rest */
            s->at_rest = 1;
        }
    } else if (program && !display_can_show_menu()) {
        /* No menu to open: + stays the program's BTN_START, and held long
         * it quits, as on a terminal's controller. */
        s->at_rest = 0;
        headless_plus(s, eff, down, now);
        evdev_pad_state(s->slot, eff, p->lx, p->ly, p->rx, p->ry);
    } else if (program) {
        s->at_rest = 0;
        s->plus_since = (eff & IN_PAD_PLUS) ? (s->plus_since ? s->plus_since : now) : 0;
        if (s->plus_since && now - s->plus_since >= PLUS_HOLD_NS) {
            /* The program sees + let go, then the menu is the controller's. */
            evdev_pad_state(s->slot, eff & ~(uint64_t)IN_PAD_PLUS, p->lx, p->ly, p->rx, p->ry);
            s->plus_since = 0;
            menu_open();
            s->menu_open = 1;
            s->swallow |= b;
            eff = 0;
        } else {
            evdev_pad_state(s->slot, eff, p->lx, p->ly, p->rx, p->ry);
        }
    } else {
        s->at_rest = 0;
        if (s->slot >= 0)
            evdev_pad_state(s->slot, eff, p->lx, p->ly, p->rx, p->ry);
        if (!display_can_show_menu()) {
            headless_plus(s, eff, down, now);   /* no screen: + is a hold to quit */
        } else if (down & IN_PAD_PLUS) {
            menu_open();
            s->menu_open = 1;
            s->swallow |= b;
            eff = 0;
        }
        if (s->menu_open) {
            eff = 0;
        } else {
            *term = eff & ~(uint64_t)IN_PAD_PLUS;
            ours = 1;
        }
    }
    s->held = eff;
    ao_unlock(&g_lock);
    return ours;
}

int in_pad_rumble(int id, uint64_t now, unsigned *strong, unsigned *weak)
{
    *strong = *weak = 0;
    if (id < 0 || id >= IN_MAX_IDS)
        return 0;
    ao_lock(&g_lock);
    padst *s = &g_pads[id];
    if (s->kind && s->slot >= 0 && !menu_is_open())
        evdev_pad_rumble(s->slot, now, strong, weak);
    int changed = *strong != s->strong || *weak != s->weak;
    s->strong = *strong;
    s->weak = *weak;
    ao_unlock(&g_lock);
    return changed;
}
