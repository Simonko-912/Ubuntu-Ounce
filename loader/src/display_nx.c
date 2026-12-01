/* SPDX-License-Identifier: MIT
 *
 * The console's display (display.h): the active VT's surface on the screen,
 * and the controller, the touch screen and (optionally) a USB keyboard as
 * Linux input events for the active VT's subscriber.
 *
 * The console's main loop drives it, once a frame (localterm_frame, on the
 * main thread: "the display's thread"). It presents only when the active
 * surface is dirty (and once a second, in case the system drew over it), in
 * a 1920x1080 framebuffer of libounce's, scaled or centered when a surface
 * has another size. The framebuffer is RGBA8888, the format most homebrew
 * uses (the surfaces' XRGB8888 is swapped as it is copied);
 * screen_bgra=1 in ubuntu-ounce.cfg makes it BGRA8888 (no swap), should the
 * colors come out wrong.
 *
 * Presenting writes each output row straight into the display's image
 * (present_fast): libounce's framebufferEnd would convert the whole linear
 * frame again, pixel by pixel, after the copy made it, and the main thread
 * that does it also reads the controller (X felt slow). fast_present=0 in
 * ubuntu-ounce.cfg goes back to framebufferBegin and framebufferEnd.
 *
 * The GPU (gpu_nx.c, gpu=1): OunceVK opens its own GSV sessions next to the
 * framebuffer's, and whether the two get along is not known yet. Once it
 * has been asked to open, the display never calls framebufferBegin or
 * framebufferEnd, which end the game (diagAbortWithResult) when no image
 * comes back: when presenting fails then (or only they could present), the
 * screen stops, saying so in the log, and the TCP terminal goes on. The
 * GPU thread opens OunceVK only once no such present is under way
 * (display_gpu_opening and g_slow_lock: the main thread presents, the GPU
 * opens on a thread and core of its own). gpu_fb=0 (with gpu=1) makes no
 * framebuffer at all.
 *
 * The controller:
 *   D-pad      the arrow keys (they repeat)    A     Enter
 *   B          Backspace (repeats)             X     Tab
 *   Minus      Escape                          Y     the software keyboard
 *   L, R       Ctrl, Alt for the next key (press again to cancel)
 *   left stick scrolls (the wheel: VT 1's scrollback, or the program's)
 *   right stick moves a pointer (REL_X/REL_Y), its click BTN_LEFT, the left
 *              stick's click BTN_RIGHT (for X; VT 1 ignores them)
 *   ZL+ZR+Minus the next VT (1, then 7 when X has registered it)
 *   Plus       the menu (menu.c: Resume, Quit and save, ...), never a quit
 * The touch screen gives ABS_X/ABS_Y in screen pixels and BTN_TOUCH (VT 1:
 * a tap opens the keyboard, a drag scrolls; a program that asked for the
 * mouse gets clicks).
 *
 * input_nx.c reads hid (a USB keyboard and mouse, every controller) for
 * input.c, which gives the events to send_ev; a controller a program has
 * opened as a gamepad (/dev/input/event3 and up) is that program's, and the
 * others come back to input_pad as one pad. While the + menu is open,
 * send_ev gives it everything, and the frame shows it over the VT
 * (with_overlay, or the slow path's copy).
 */
#include <switch.h>

#include "kernel.h"
#include "hooks.h"
#include "display.h"
#include "input.h"
#include "localterm.h"
#include "vt.h"

#include <arm_neon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_VT 63
#define SCREEN_W 1920
#define SCREEN_H 1080
/* The settings file (nx/main.c: in the app's folder, wherever that is). */
extern char ao_cfg_path[];
#define CFG_PATH ao_cfg_path
/* input_nx.c: hid's devices for input.c, and the terminal's controllers. */
void input_nx_init(void);
PadState *input_nx_frame(uint64_t now);

#define REPEAT_DELAY_NS 400000000ULL
#define REPEAT_EVERY_NS 50000000ULL
#define REFRESH_NS 1000000000ULL
/* Up to 60 presents a second while the surface changes (X marks its
 * framebuffer changed every frame while it is mapped). */
#define MIN_PRESENT_NS 16000000ULL
#define STICK_DEADZONE 6000

typedef struct {
    display_surface *surf;
    void (*render)(void *);
    void *render_arg;
    void (*sub)(const display_event *, void *);
    void *sub_arg;
} vtslot;

static Mutex g_lock;            /* zero: unlocked */
static vtslot g_vt[MAX_VT + 1];
static int g_active = 1;
static int g_switched;
static volatile int g_kbd_wanted;

static Framebuffer g_fb;
static int g_fb_state;          /* 0: not yet, 1: up, -1: none, -2: up, but stopped (the GPU) */
static int g_fast;              /* present_fast in use (fb_init decides) */
static int fast_layout_ok(void);
/* gpu=1: libounce's own present (framebufferBegin to framebufferEnd) holds
 * g_slow_lock, and is not begun once g_gpu_opening is set under it. */
static int g_gpu_cfg;           /* gpu=1 in ubuntu-ounce.cfg (and the GPU built in) */
static Mutex g_slow_lock;       /* zero: unlocked */
static int g_gpu_opening;       /* g_slow_lock: OunceVK opens, or has */
static int g_force = 1;
static uint64_t g_last_present;
static int g_last_active;
static int g_last_overlay;

/* input */
static int g_sticky;            /* 1: Ctrl, 2: Alt, for the next key */
static uint64_t g_rep_button, g_rep_next;
static int g_touch_down, g_touch_x, g_touch_y;
static int g_touch_scale_num = 1, g_touch_scale_den = 1;
static int g_bgra;              /* the framebuffer is BGRA8888 (else RGBA8888) */
static int g_wheel_acc, g_px_acc, g_py_acc;     /* in millionths of a line, a pixel */
static const menu_overlay *g_menu;   /* the + menu this frame shows (menu.c), or NULL */
static char g_banner[32];
static uint64_t g_banner_until;

static int valid(int vt) { return vt >= 1 && vt <= MAX_VT; }

static uint64_t now_ns(void) { return armTicksToNs(armGetSystemTick()); }

/* ---- display.h ---------------------------------------------------------------- */

void display_size(int *width, int *height)
{
    *width = SCREEN_W;
    *height = SCREEN_H;
}

void display_register(int vt, display_surface *s)
{
    if (!valid(vt))
        return;
    mutexLock(&g_lock);
    g_vt[vt].surf = s;
    if (!g_switched || !g_vt[g_active].surf)
        for (int i = 1; i <= MAX_VT; i++)
            if (g_vt[i].surf) {
                g_active = i;
                break;
            }
    g_force = 1;
    mutexUnlock(&g_lock);
}

void display_unregister(int vt)
{
    if (!valid(vt))
        return;
    /* The lock is held while a surface is copied: once this returns, the
     * display no longer reads it. */
    mutexLock(&g_lock);
    g_vt[vt].surf = NULL;
    g_vt[vt].render = NULL;
    if (g_active == vt)
        for (int i = 1; i <= MAX_VT; i++)
            if (g_vt[i].surf) {
                g_active = i;
                break;
            }
    g_force = 1;
    mutexUnlock(&g_lock);
}

int display_active(void)
{
    mutexLock(&g_lock);
    int a = g_active;
    mutexUnlock(&g_lock);
    return a;
}

void display_switch(int vt)
{
    if (!valid(vt))
        return;
    mutexLock(&g_lock);
    if (g_vt[vt].surf) {
        g_active = vt;
        g_switched = 1;
        g_force = 1;
    }
    mutexUnlock(&g_lock);
}

void display_subscribe(int vt, void (*fn)(const display_event *e, void *arg), void *arg)
{
    if (!valid(vt))
        return;
    mutexLock(&g_lock);
    g_vt[vt].sub = fn;
    g_vt[vt].sub_arg = arg;
    mutexUnlock(&g_lock);
}

void display_set_render(int vt, void (*fn)(void *arg), void *arg)
{
    if (!valid(vt))
        return;
    mutexLock(&g_lock);
    g_vt[vt].render = fn;
    g_vt[vt].render_arg = arg;
    mutexUnlock(&g_lock);
}

void display_request_keyboard(void) { g_kbd_wanted = 1; }

/* ---- events ------------------------------------------------------------------------ */

/* To VT vt's subscriber, without the display's lock (it may take k_lock,
 * and system calls holding k_lock call into the display). input.c's
 * display_input picks the VT: the + menu first, while it is open, and a
 * release goes where its press went. */
void display_deliver(int vt, int type, int code, int value)
{
    if (!valid(vt))
        return;
    mutexLock(&g_lock);
    vtslot s = g_vt[vt];
    mutexUnlock(&g_lock);
    if (s.sub) {
        display_event e = {type, code, value};
        s.sub(&e, s.sub_arg);
    }
}

/* The display's own input (the controller, the touch screen, the software
 * keyboard) goes the way the USB keyboard's and mouse's does (input.c). */
static void send_ev(int type, int code, int value) { display_input(type, code, value); }

int display_can_show_menu(void) { return g_fb_state == 1; }

/* A key typed: with the sticky modifiers (L, R) held around it. */
static void type_key(int code, int value)
{
    int mods = value == 1 ? g_sticky : 0;
    if (mods & 1)
        send_ev(DISPLAY_EV_KEY, LXK_LEFTCTRL, 1);
    if (mods & 2)
        send_ev(DISPLAY_EV_KEY, LXK_LEFTALT, 1);
    send_ev(DISPLAY_EV_KEY, code, value);
    if (value == 1) {
        if (mods & 2)
            send_ev(DISPLAY_EV_KEY, LXK_LEFTALT, 0);
        if (mods & 1)
            send_ev(DISPLAY_EV_KEY, LXK_LEFTCTRL, 0);
        g_sticky = 0;
    }
}

static void type_text(const char *s)
{
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp = *p++;
        if (cp >= 0x80) {
            int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : 1;
            cp &= more == 3 ? 0x07 : more == 2 ? 0x0f : 0x1f;
            for (; more && (*p & 0xc0) == 0x80; more--)
                cp = cp << 6 | (*p++ & 0x3f);
        }
        int mods = g_sticky;
        if (mods & 1)
            send_ev(DISPLAY_EV_KEY, LXK_LEFTCTRL, 1);
        if (mods & 2)
            send_ev(DISPLAY_EV_KEY, LXK_LEFTALT, 1);
        send_ev(DISPLAY_EV_TEXT, 0, (int)cp);
        if (mods & 2)
            send_ev(DISPLAY_EV_KEY, LXK_LEFTALT, 0);
        if (mods & 1)
            send_ev(DISPLAY_EV_KEY, LXK_LEFTCTRL, 0);
        g_sticky = 0;
    }
}

/* ---- the software keyboard --------------------------------------------------------- */

static void open_keyboard(PadState *pad)
{
    SwkbdConfig kbd;
    static char text[2048];
    Result rc = swkbdCreate(&kbd, 0);
    if (R_FAILED(rc)) {
        klog("display: no software keyboard (swkbdCreate %#x)", rc);
        return;
    }
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetGuideText(&kbd, "Text for the terminal (a new line is Enter)");
    swkbdConfigSetStringLenMax(&kbd, 500);
    memset(text, 0, sizeof(text));
    rc = swkbdShow(&kbd, text, sizeof(text));
    swkbdClose(&kbd);
    /* The buttons that closed the keyboard (A, Plus) are still down: they
     * must not count as pressed here (Plus would open the menu). The frame
     * passes no pad: input.c's in_swallow_held does it for every
     * controller. */
    if (pad) {
        padUpdate(pad);
        padUpdate(pad);
    }
    g_rep_button = 0;
    g_force = 1;
    if (R_SUCCEEDED(rc) && text[0])
        type_text(text);
    else
        g_sticky = 0;
}

/* ---- the controller ----------------------------------------------------------------- */

static const struct {
    u64 button;
    int code;
    int repeats;
} g_buttons[] = {
    {HidNpadButton_Up, LXK_UP, 1},       {HidNpadButton_Down, LXK_DOWN, 1},
    {HidNpadButton_Left, LXK_LEFT, 1},   {HidNpadButton_Right, LXK_RIGHT, 1},
    {HidNpadButton_A, LXK_ENTER, 0},     {HidNpadButton_B, LXK_BACKSPACE, 1},
    {HidNpadButton_X, LXK_TAB, 0},
};

static void next_vt(void)
{
    mutexLock(&g_lock);
    int from = g_active, to = from;
    for (int i = 1; i <= MAX_VT; i++) {
        int c = (from + i - 1) % MAX_VT + 1;
        if (g_vt[c].surf) {
            to = c;
            break;
        }
    }
    if (to != from) {
        g_active = to;
        g_switched = 1;
        g_force = 1;
    }
    mutexUnlock(&g_lock);
    snprintf(g_banner, sizeof(g_banner), " VT %d ", to);
    g_banner_until = now_ns() + 1500000000ULL;
}

/* A stick's deflection as a speed, in thousandths of a unit a second, with
 * a dead zone and a square curve: fine near the middle, fast at the edge.
 * Summed over the frame's milliseconds it gives millionths of a unit. */
static int stick_rate(int v, int max_per_s)
{
    int a = v < 0 ? -v : v;
    if (a < STICK_DEADZONE)
        return 0;
    int64_t f = (int64_t)(a - STICK_DEADZONE) * 1000 / (JOYSTICK_MAX - STICK_DEADZONE);   /* 0..1000 */
    if (f > 1000)
        f = 1000;
    int64_t r = (int64_t)max_per_s * f * f / 1000;
    return (int)(v < 0 ? -r : r);
}

static void input_pad(PadState *pad, uint64_t now, uint64_t dt_ns)
{
    u64 held = padGetButtons(pad), down = padGetButtonsDown(pad), up = padGetButtonsUp(pad);
    if ((down & HidNpadButton_Minus) && (held & HidNpadButton_ZL) && (held & HidNpadButton_ZR)) {
        next_vt();
        down &= ~HidNpadButton_Minus;
        g_sticky = 0;
    }
    if (down & HidNpadButton_Minus)
        type_key(LXK_ESC, 1), send_ev(DISPLAY_EV_KEY, LXK_ESC, 0);
    if (down & HidNpadButton_L)
        g_sticky ^= 1;
    if (down & HidNpadButton_R)
        g_sticky ^= 2;
    for (size_t i = 0; i < sizeof(g_buttons) / sizeof(g_buttons[0]); i++) {
        u64 b = g_buttons[i].button;
        if (down & b) {
            type_key(g_buttons[i].code, 1);
            if (g_buttons[i].repeats) {
                g_rep_button = b;
                g_rep_next = now + REPEAT_DELAY_NS;
            }
        }
        if (up & b) {
            send_ev(DISPLAY_EV_KEY, g_buttons[i].code, 0);
            if (g_rep_button == b)
                g_rep_button = 0;
        }
    }
    if (g_rep_button && (held & g_rep_button) && now >= g_rep_next) {
        for (size_t i = 0; i < sizeof(g_buttons) / sizeof(g_buttons[0]); i++)
            if (g_buttons[i].button == g_rep_button)
                send_ev(DISPLAY_EV_KEY, g_buttons[i].code, 2);
        g_rep_next = now + REPEAT_EVERY_NS;
    }
    /* stick clicks: mouse buttons */
    if (down & HidNpadButton_StickR)
        send_ev(DISPLAY_EV_KEY, LXK_BTN_LEFT, 1);
    if (up & HidNpadButton_StickR)
        send_ev(DISPLAY_EV_KEY, LXK_BTN_LEFT, 0);
    if (down & HidNpadButton_StickL)
        send_ev(DISPLAY_EV_KEY, LXK_BTN_RIGHT, 1);
    if (up & HidNpadButton_StickL)
        send_ev(DISPLAY_EV_KEY, LXK_BTN_RIGHT, 0);
    if (down & HidNpadButton_Y)
        g_kbd_wanted = 1;

    /* sticks: the left one scrolls (lines), the right one moves a pointer */
    uint64_t ms = dt_ns / 1000000;
    if (ms > 100)
        ms = 100;
    HidAnalogStickState l = padGetStickPos(pad, 0), r = padGetStickPos(pad, 1);
    int wheel = stick_rate(l.y, 100);   /* up to 100 lines a second */
    if (wheel) {
        g_wheel_acc += wheel * (int)ms;
        int lines = g_wheel_acc / 1000000;
        if (lines) {
            g_wheel_acc -= lines * 1000000;
            send_ev(DISPLAY_EV_REL, LXK_REL_WHEEL, lines);
        }
    } else {
        g_wheel_acc = 0;
    }
    int vx = stick_rate(r.x, 1500), vy = stick_rate(-r.y, 1500);   /* pixels a second */
    if (vx || vy) {
        g_px_acc += vx * (int)ms;
        g_py_acc += vy * (int)ms;
        int dx = g_px_acc / 1000000, dy = g_py_acc / 1000000;
        g_px_acc -= dx * 1000000;
        g_py_acc -= dy * 1000000;
        if (dx)
            send_ev(DISPLAY_EV_REL, LXK_REL_X, dx);
        if (dy)
            send_ev(DISPLAY_EV_REL, LXK_REL_Y, dy);
    } else {
        g_px_acc = g_py_acc = 0;
    }
}

/* ---- the touch screen ----------------------------------------------------------------- */

static void input_touch(void)
{
    HidTouchScreenState st;
    if (!hidGetTouchScreenStates(&st, 1))
        return;
    if (st.count > 0) {
        int x = (int)st.touches[0].x * g_touch_scale_num / g_touch_scale_den;
        int y = (int)st.touches[0].y * g_touch_scale_num / g_touch_scale_den;
        if (x != g_touch_x || !g_touch_down)
            send_ev(DISPLAY_EV_ABS, LXK_ABS_X, x);
        if (y != g_touch_y || !g_touch_down)
            send_ev(DISPLAY_EV_ABS, LXK_ABS_Y, y);
        g_touch_x = x;
        g_touch_y = y;
        if (!g_touch_down) {
            g_touch_down = 1;
            send_ev(DISPLAY_EV_KEY, LXK_BTN_TOUCH, 1);
        }
    } else if (g_touch_down) {
        g_touch_down = 0;
        send_ev(DISPLAY_EV_KEY, LXK_BTN_TOUCH, 0);
    }
}

/* ---- presenting ---------------------------------------------------------------------------- */

static void fb_close(void *arg)
{
    (void)arg;
    /* A stopped one too: the homebrew menu needs the layer back. */
    if (g_fb_state == 1 || g_fb_state == -2)
        framebufferClose(&g_fb);
    g_fb_state = -1;
}

/* With the GPU open, presenting failed or only framebufferBegin could do
 * it: the screen stops for good (see the top of this file). */
static void present_stop(const char *why)
{
    g_fb_state = -2;
    klog("display: %s while the GPU is open: the screen stops here; the TCP terminal goes on (gpu_fb=0 runs "
         "without a framebuffer)",
         why);
}

/* On the GPU thread, before OunceVK opens: a present of libounce's own
 * that is under way ends first, and none begins after. */
void display_gpu_opening(void)
{
    mutexLock(&g_slow_lock);
    g_gpu_opening = 1;
    mutexUnlock(&g_slow_lock);
}

static int cfg_flag(const char *key, int def)
{
    FILE *f = fopen(CFG_PATH, "r");
    if (!f)
        return def;
    char line[256];
    size_t kl = strlen(key);
    int v = def;
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, key, kl) && line[kl] == '=')
            v = atoi(line + kl + 1);
    fclose(f);
    return v;
}

static void fb_init(void)
{
    NWindow *win = nwindowGetDefault();
#if defined(__SWITCH2__)
    /* 1920x1080 in both modes (docked, the system scales it to the TV). */
    nwindowSetModeDimensions(win, SCREEN_W, SCREEN_H, SCREEN_W, SCREEN_H);
#endif
    g_gpu_cfg = gpu_built_in() && cfg_flag("gpu", 0);
    if (g_gpu_cfg && !cfg_flag("gpu_fb", 1)) {
        /* The GPU alone on the screen's layer: nothing presents it. */
        g_fb_state = -1;
        klog("display: off (gpu_fb=0): the screen stays dark; the TCP terminal works");
        return;
    }
    g_bgra = cfg_flag("screen_bgra", 0);
    /* Three images (libounce's most): with two, each present could wait
     * for the display to give one back, and the main thread that presents
     * also reads the controller. */
    Result rc = framebufferCreate(&g_fb, win, SCREEN_W, SCREEN_H, g_bgra ? PIXEL_FORMAT_BGRA_8888 : PIXEL_FORMAT_RGBA_8888, 3);
    if (R_SUCCEEDED(rc)) {
        rc = framebufferMakeLinear(&g_fb);
        if (R_FAILED(rc))
            framebufferClose(&g_fb);
    }
    if (R_FAILED(rc)) {
        g_fb_state = -1;
        klog("display: no framebuffer (%#x): the screen stays dark; the TCP terminal works", rc);
        return;
    }
    g_fb_state = 1;
    g_force = 1;
    k_on_shutdown(fb_close, NULL);
    g_fast = !g_bgra && cfg_flag("fast_present", 1) && fast_layout_ok();
    if (!g_fast && !g_bgra && cfg_flag("fast_present", 1))
        klog("display: the image layout is not the one expected; presenting through libounce");

    /* The touch screen, in screen pixels (else in 1280x720, scaled here). */
    rc = hidSetTouchScreenOutputRanges(SCREEN_W, SCREEN_H);
    if (R_FAILED(rc)) {
        g_touch_scale_num = 3;
        g_touch_scale_den = 2;
    }
    hidInitializeTouchScreen();
    input_nx_init();   /* the USB keyboard and mouse, the controllers (input_nx.c) */
}

/* XRGB8888 as the framebuffer's pixel, the alpha set. */
static inline uint32_t fb_pixel(uint32_t p)
{
    if (g_bgra)
        return p | 0xff000000u;
    return (p >> 16 & 0xff) | (p & 0xff00) | (p & 0xff) << 16 | 0xff000000u;
}

/* Copies (scaling to fit, keeping the aspect) the surface into the
 * framebuffer. */
static void copy_surface(const display_surface *s, uint32_t *fb, int stride)
{
    if (s->width == SCREEN_W && s->height == SCREEN_H) {
        for (int y = 0; y < SCREEN_H; y++) {
            const uint32_t *src = s->pixels + (size_t)y * (size_t)s->stride;
            uint32_t *dst = fb + (size_t)y * (size_t)stride;
            for (int x = 0; x < SCREEN_W; x++)
                dst[x] = fb_pixel(src[x]);
        }
        return;
    }
    /* scale = min(SCREEN_W / w, SCREEN_H / h), as a fraction */
    int dw = SCREEN_W, dh = (int)((int64_t)s->height * SCREEN_W / s->width);
    if (dh > SCREEN_H) {
        dh = SCREEN_H;
        dw = (int)((int64_t)s->width * SCREEN_H / s->height);
    }
    int ox = (SCREEN_W - dw) / 2, oy = (SCREEN_H - dh) / 2;
    static int xmap[SCREEN_W];
    for (int x = 0; x < dw; x++)
        xmap[x] = (int)((int64_t)x * s->width / dw);
    for (int y = 0; y < SCREEN_H; y++) {
        uint32_t *dst = fb + (size_t)y * (size_t)stride;
        if (y < oy || y >= oy + dh) {
            for (int x = 0; x < SCREEN_W; x++)
                dst[x] = 0xff000000u;
            continue;
        }
        const uint32_t *src = s->pixels + (size_t)((int64_t)(y - oy) * s->height / dh) * (size_t)s->stride;
        for (int x = 0; x < ox; x++)
            dst[x] = 0xff000000u;
        for (int x = 0; x < dw; x++)
            dst[ox + x] = fb_pixel(src[xmap[x]]);
        for (int x = ox + dw; x < SCREEN_W; x++)
            dst[x] = 0xff000000u;
    }
}

static void overlay_text(uint32_t *fb, int stride, int x, int y, const char *text, uint32_t fg, uint32_t bg)
{
    /* drawn as XRGB, then made the framebuffer's pixels */
    vt_draw_text(fb, stride, SCREEN_W, SCREEN_H, x, y, text, fg, bg);
    int w = (int)strlen(text) * VT_CELL_W;
    for (int yy = y; yy < y + VT_CELL_H && yy < SCREEN_H; yy++)
        for (int xx = x; xx < x + w && xx < SCREEN_W; xx++) {
            uint32_t *p = &fb[(size_t)yy * (size_t)stride + xx];
            *p = fb_pixel(*p & 0xffffffu);
        }
}

/* What the overlay shows now, as a number that changes when it does. */
static int overlay_state(uint64_t now)
{
    return g_sticky | (now < g_banner_until ? 4 : 0) | (g_menu ? (int)(g_menu->version << 3) : 0);
}

/* The + menu's box over the pixels of screen row y (fb: the framebuffer's
 * format already), when the box covers that row. */
static void menu_row(uint32_t *row, int y)
{
    const menu_overlay *m = g_menu;
    if (!m || y < m->y || y >= m->y + m->h)
        return;
    const uint32_t *src = m->px + (size_t)(y - m->y) * (size_t)m->stride;
    for (int x = 0; x < m->w && m->x + x < SCREEN_W; x++)
        row[m->x + x] = fb_pixel(src[x]);
}

/* ---- the fast present ---------------------------------------------------------------------
 * Each output row is made once (scaled, converted to RGBA, the overlays on
 * it) and stored straight into the display image, in its 16-byte lines:
 * Turing block-linear, 64x8-byte GOBs in blocks of 16 GOBs (128 rows), a
 * GOB's two 32-byte halves each 4x4 sectors of 16-byte lines. libounce's
 * cpu_window functions (exported, though not in its headers) wait for the
 * image and present it, as framebufferBegin and framebufferEnd do. fb_init
 * checks the offsets here against libounce's own cpuwinPixelOffset first:
 * any difference (another layout in another libounce) keeps the old way. */
typedef struct CpuWindow CpuWindow;
CpuWindow *cpuwinGetDefault(void);
Result cpuwinWaitImage(CpuWindow *w, u32 index);
Result cpuwinPresentImage(CpuWindow *w, u32 index);
u32 cpuwinPixelOffset(u32 width, u32 x, u32 y);

#define GOB_W_B 64
#define GOB_H 8
#define GOB_B (GOB_W_B * GOB_H)
#define BLK_H 128
#define BLK_B (GOB_B * (BLK_H / GOB_H))
#define CHUNKS (SCREEN_W * 4 / GOB_W_B)   /* 16-pixel columns of a row: 120 */

static uint32_t g_clean[SCREEN_W] __attribute__((aligned(16)));   /* the surface's row */
static uint32_t g_row[SCREEN_W] __attribute__((aligned(16)));     /* with the overlays */
static uint32_t g_black[SCREEN_W] __attribute__((aligned(16)));
static uint32_t g_strip[2][VT_CELL_H][SCREEN_W];   /* the overlays: top, bottom (XRGB) */
static struct { int x0, x1; } g_rect[2][2];      /* what is drawn in each strip */
static int g_nrect[2];

static size_t row_base(int y)
{
    return (size_t)(y / BLK_H) * CHUNKS * BLK_B + (size_t)((y % BLK_H) / GOB_H) * GOB_B +
           (size_t)((y % GOB_H) / 4) * 0x80 + (size_t)(y % 4) * 0x10;
}

static size_t px_offset(int x, int y)
{
    static const uint16_t grp[4] = {0, 0x40, 0x100, 0x140};
    return row_base(y) + (size_t)(x / 16) * BLK_B + grp[(x % 16) / 4];
}

static int fast_layout_ok(void)
{
    static const int ys[] = {0, 1, 3, 4, 7, 8, 9, 63, 127, 128, 129, 255, 256, 1000, 1079};
    static const int xs[] = {0, 4, 8, 12, 16, 28, 32, 48, 60, 64, 1020, 1024, 1916};
    for (size_t i = 0; i < sizeof(ys) / sizeof(*ys); i++)
        for (size_t j = 0; j < sizeof(xs) / sizeof(*xs); j++)
            if (px_offset(xs[j], ys[i]) != cpuwinPixelOffset(SCREEN_W, (u32)xs[j], (u32)ys[i]))
                return 0;
    size_t need = (size_t)CHUNKS * GOB_W_B * (size_t)((SCREEN_H + BLK_H - 1) / BLK_H * BLK_H);
    return g_fb.fb_size >= need && g_fb.num_fbs >= 1;
}

/* XRGB8888 to the image's RGBA8888 (red and blue swapped, alpha set), four
 * pixels at a time. */
static inline void conv4(uint32_t *dst, const uint32_t *src)
{
    static const uint8_t idx[16] = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
    uint8x16_t v = vqtbl1q_u8(vld1q_u8((const uint8_t *)src), vld1q_u8(idx));
    vst1q_u32(dst, vorrq_u32(vreinterpretq_u32_u8(v), vdupq_n_u32(0xff000000u)));
}

static void store_row(uint8_t *image, int y, const uint32_t *row)
{
    uint8_t *base = image + row_base(y);
    for (int c = 0; c < CHUNKS; c++, base += BLK_B, row += 16) {
        vst1q_u32((uint32_t *)(base + 0x000), vld1q_u32(row + 0));
        vst1q_u32((uint32_t *)(base + 0x040), vld1q_u32(row + 4));
        vst1q_u32((uint32_t *)(base + 0x100), vld1q_u32(row + 8));
        vst1q_u32((uint32_t *)(base + 0x140), vld1q_u32(row + 12));
    }
}

/* One overlay (as overlay_text draws it) into strip k: text cells that
 * cover their rectangle whole. */
static void strip_text(int k, int x, const char *text, uint32_t fg, uint32_t bg)
{
    vt_draw_text(&g_strip[k][0][0], SCREEN_W, SCREEN_W, VT_CELL_H, x, 0, text, fg, bg);
    int x1 = x + (int)strlen(text) * VT_CELL_W;
    g_rect[k][g_nrect[k]].x0 = x < 0 ? 0 : x;
    g_rect[k][g_nrect[k]].x1 = x1 > SCREEN_W ? SCREEN_W : x1;
    g_nrect[k]++;
}

/* The overlays (sticky Ctrl/Alt at the bottom, the VT banner at the top),
 * where overlay_text puts them. */
static void make_strips(uint64_t now)
{
    g_nrect[0] = g_nrect[1] = 0;
    int x = SCREEN_W - VT_CELL_W;
    if (g_sticky & 2) {
        x -= 5 * VT_CELL_W;
        strip_text(1, x, " Alt ", 0x000000, 0xe5c07b);
        x -= VT_CELL_W;
    }
    if (g_sticky & 1) {
        x -= 6 * VT_CELL_W;
        strip_text(1, x, " Ctrl ", 0x000000, 0xe5c07b);
    }
    if (now < g_banner_until)
        strip_text(0, SCREEN_W - 8 * VT_CELL_W, g_banner, 0x000000, 0x61afef);
}

/* Row y of the frame, given its clean row: with an overlay over it, a copy
 * with the overlay's pixels. */
static const uint32_t *with_overlay(int y, const uint32_t *clean)
{
    int k = y < VT_CELL_H ? 0 : y >= SCREEN_H - VT_CELL_H ? 1 : -1;
    if (k < 0 || !g_nrect[k]) {
        if (!g_menu || y < g_menu->y || y >= g_menu->y + g_menu->h)
            return clean;
        memcpy(g_row, clean, sizeof(g_row));
        menu_row(g_row, y);   /* the + menu's box (menu.c), clear of the strips */
        return g_row;
    }
    int r = k ? y - (SCREEN_H - VT_CELL_H) : y;
    memcpy(g_row, clean, sizeof(g_row));
    for (int i = 0; i < g_nrect[k]; i++)
        for (int x = g_rect[k][i].x0; x < g_rect[k][i].x1; x++)
            g_row[x] = fb_pixel(g_strip[k][r][x] & 0xffffffu);
    return g_row;
}

/* The whole frame from surface d (NULL: black), g_lock held. */
static void compose_fast(uint8_t *image, const display_surface *d)
{
    if (!g_black[0])
        for (int x = 0; x < SCREEN_W; x++)
            g_black[x] = 0xff000000u;
    if (!d) {
        for (int y = 0; y < SCREEN_H; y++)
            store_row(image, y, with_overlay(y, g_black));
        return;
    }
    int dw = SCREEN_W, dh = SCREEN_H, ox = 0, oy = 0;
    int same = d->width == SCREEN_W && d->height == SCREEN_H;
    static int xmap[SCREEN_W], xmap_w, xmap_dw;
    if (!same) {
        dh = (int)((int64_t)d->height * SCREEN_W / d->width);
        if (dh > SCREEN_H) {
            dh = SCREEN_H;
            dw = (int)((int64_t)d->width * SCREEN_H / d->height);
        }
        ox = (SCREEN_W - dw) / 2, oy = (SCREEN_H - dh) / 2;
        if (xmap_w != d->width || xmap_dw != dw) {
            for (int x = 0; x < dw; x++)
                xmap[x] = (int)((int64_t)x * d->width / dw);
            xmap_w = d->width, xmap_dw = dw;
        }
    }
    int last_sy = -1;
    uint32_t gather[16] __attribute__((aligned(16)));
    for (int y = 0; y < SCREEN_H; y++) {
        if (y < oy || y >= oy + dh) {
            store_row(image, y, with_overlay(y, g_black));
            continue;
        }
        int sy = same ? y : (int)((int64_t)(y - oy) * d->height / dh);
        const uint32_t *src = d->pixels + (size_t)sy * (size_t)d->stride;
        if (sy != last_sy) {   /* a row the scaling repeats is made once */
            if (same) {
                for (int x = 0; x < SCREEN_W; x += 4)
                    conv4(g_clean + x, src + x);
            } else {
                memcpy(g_clean, g_black, sizeof(g_clean));
                int x = 0;
                for (; x + 16 <= dw; x += 16) {
                    for (int i = 0; i < 16; i++)
                        gather[i] = src[xmap[x + i]];
                    uint32_t *out = g_clean + ox + x;
                    for (int i = 0; i < 16; i += 4) {
                        uint32_t tmp[4] __attribute__((aligned(16)));
                        conv4(tmp, gather + i);
                        memcpy(out + i, tmp, 16);
                    }
                }
                for (; x < dw; x++)
                    g_clean[ox + x] = fb_pixel(src[xmap[x]]);
            }
            last_sy = sy;
        }
        store_row(image, y, with_overlay(y, g_clean));
    }
}

static uint64_t g_t_wait, g_t_draw;   /* the last present_fast's parts */

/* Waits for the next image, makes it, presents it. -1: the old way from now. */
static int present_fast(uint64_t now, int active)
{
    CpuWindow *cw = cpuwinGetDefault();
    const s32 slot = (g_fb.win->cur_slot + 1) % (s32)g_fb.num_fbs;
    uint64_t t0 = now_ns();
    if (!cw || R_FAILED(cpuwinWaitImage(cw, (u32)slot)))
        return -1;
    uint64_t t1 = now_ns();
    g_t_wait = t1 - t0;
    g_fb.win->cur_slot = slot;
    uint8_t *image = (uint8_t *)g_fb.buf + (size_t)slot * g_fb.fb_size;
    make_strips(now);
    mutexLock(&g_lock);
    display_surface *d = g_vt[active].surf;
    compose_fast(image, d);
    if (d)
        d->dirty = 0;
    mutexUnlock(&g_lock);
    armDCacheFlush(image, g_fb.fb_size);
    g_t_draw = now_ns() - t1;
    return R_SUCCEEDED(cpuwinPresentImage(cw, (u32)slot)) ? 0 : -1;
}

static void present(uint64_t now)
{
    if (g_fb_state != 1)
        return;
    mutexLock(&g_lock);
    int active = g_active;
    vtslot s = g_vt[active];
    mutexUnlock(&g_lock);
    if (s.render)
        s.render(s.render_arg);   /* the producer draws what changed */
    int ov = overlay_state(now);
    mutexLock(&g_lock);
    display_surface *d = g_vt[active].surf;
    int need = g_force || active != g_last_active || ov != g_last_overlay ||
               (d && d->dirty && now - g_last_present >= MIN_PRESENT_NS) || now - g_last_present >= REFRESH_NS;
    mutexUnlock(&g_lock);
    if (!need)
        return;
    if (g_fast) {
        uint64_t p0 = now_ns();
        int r = present_fast(now, active);
        /* How long presents take, in the log once a minute while there are
         * any: the numbers to look at when the screen feels slow. The frame
         * is the whole of it (the VT drawing its text included); drawing is
         * the copy into the image; waiting is for the display to give an
         * image back (time asleep, not work). */
        static uint64_t st_since, st_frame, st_draw, st_wait, st_max;
        static unsigned st_n, st_vt7;
        uint64_t frame = now_ns() - now;
        (void)p0;
        st_frame += frame;
        st_draw += g_t_draw;
        st_wait += g_t_wait;
        st_max = g_t_draw > st_max ? g_t_draw : st_max;
        st_n++;
        st_vt7 += active == 7;
        if (!st_since)
            st_since = now;
        if (now - st_since >= 60000000000ULL) {
            klog("display: %u presents in %.0f s (%u on VT 7): frame %.2f ms, drawing %.2f ms (at most %.2f), "
                 "waiting %.2f ms",
                 st_n, (double)(now - st_since) / 1e9, st_vt7, (double)st_frame / st_n / 1e6,
                 (double)st_draw / st_n / 1e6, (double)st_max / 1e6, (double)st_wait / st_n / 1e6);
            st_since = now, st_frame = st_draw = st_wait = st_max = 0, st_n = st_vt7 = 0;
        }
        if (r == 0) {
            g_force = 0;
            g_last_present = now;
            g_last_active = active;
            g_last_overlay = ov;
            return;
        }
        if (gpu_is_open()) {
            present_stop("the direct present failed");
            return;
        }
        g_fast = 0;
        klog("display: the direct present failed; back to libounce's");
    }
    if (gpu_is_open()) {
        present_stop("only libounce's present is left (screen_bgra, fast_present=0 or the image layout)");
        return;
    }
    /* gpu=1: the GPU thread may begin to open OunceVK at any moment, on
     * another core. This present holds it off from before framebufferBegin
     * to after framebufferEnd, and is not begun once it has begun. */
    if (g_gpu_cfg) {
        mutexLock(&g_slow_lock);
        if (g_gpu_opening) {
            mutexUnlock(&g_slow_lock);
            present_stop("only libounce's present is left (screen_bgra, fast_present=0 or the image layout)");
            return;
        }
    }
    /* The next image first, without the lock: it may wait for the display
     * to release one, and system calls (holding k_lock) take the lock. */
    u32 stride_bytes = 0;
    uint32_t *fb = framebufferBegin(&g_fb, &stride_bytes);
    if (!fb) {
        if (g_gpu_cfg)
            mutexUnlock(&g_slow_lock);
        return;
    }
    int stride = (int)(stride_bytes / 4);
    /* The lock while the surface is read: once display_unregister returns,
     * its owner may free it. */
    mutexLock(&g_lock);
    d = g_vt[active].surf;
    if (d) {
        copy_surface(d, fb, stride);
        d->dirty = 0;
    } else {
        for (int y = 0; y < SCREEN_H; y++)
            for (int x = 0; x < SCREEN_W; x++)
                fb[(size_t)y * (size_t)stride + x] = 0xff000000u;   /* opaque black */
    }
    mutexUnlock(&g_lock);
    int x = SCREEN_W - VT_CELL_W;
    if (g_sticky & 2) {
        x -= 5 * VT_CELL_W;
        overlay_text(fb, stride, x, SCREEN_H - VT_CELL_H, " Alt ", 0x000000, 0xe5c07b);
        x -= VT_CELL_W;
    }
    if (g_sticky & 1) {
        x -= 6 * VT_CELL_W;
        overlay_text(fb, stride, x, SCREEN_H - VT_CELL_H, " Ctrl ", 0x000000, 0xe5c07b);
    }
    if (now < g_banner_until)
        overlay_text(fb, stride, SCREEN_W - 8 * VT_CELL_W, 0, g_banner, 0x000000, 0x61afef);
    for (int y = 0; g_menu && y < SCREEN_H; y++)
        menu_row(fb + (size_t)y * (size_t)stride, y);   /* the + menu (menu.c) */
    framebufferEnd(&g_fb);
    if (g_gpu_cfg)
        mutexUnlock(&g_slow_lock);
    g_force = 0;
    g_last_present = now;
    g_last_active = active;
    g_last_overlay = ov;
}

/* ---- the frame ----------------------------------------------------------------------------- */

static uint64_t g_last_frame;

/* Once a frame, on the main thread (localterm_frame). */
void display_nx_frame(PadState *pad)
{
    if (!g_fb_state)
        fb_init();
    uint64_t now = now_ns();
    uint64_t dt = g_last_frame ? now - g_last_frame : 0;
    g_last_frame = now;
    /* hid's devices (input_nx.c): the + menu, the USB keyboard and mouse,
     * the gamepads; the controllers that are the terminal's come back as
     * one pad (nothing while the menu is open). main.c's pad is read by
     * main.c (the early quits). */
    (void)pad;
    PadState *term = input_nx_frame(now);
    if (term)
        input_pad(term, now, dt);
    if (g_fb_state == 1)
        input_touch();
    lterm_input_retry();   /* typed bytes that found k_lock held */
    if (g_kbd_wanted) {
        g_kbd_wanted = 0;
        open_keyboard(NULL);
        in_swallow_held();   /* the buttons that closed it (A, +) are still down */
        now = now_ns();
    }
    g_menu = menu_overlay_get();   /* (before present takes the display's lock) */
    present(now);
}
