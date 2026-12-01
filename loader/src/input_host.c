/* SPDX-License-Identifier: MIT
 *
 * The input devices on the PC (input.h), for the tests: there is no hid,
 * so the tests' commands are the hardware. display_host.c (AO_DISPLAY_INPUT)
 * and gfx_host.c (AO_INPUT) hand their lines here first:
 *
 *   usbkey USAGE [VALUE]        a USB keyboard's key, by HID usage (4 is A,
 *                               0x3a F1, 0xe0 left Ctrl...): VALUE 1 down,
 *                               0 up; without VALUE down, then up
 *   usbkbd connect|disconnect   the keyboard's connected flag (hot-plug)
 *   usbmouse DX DY [BUTTONS [WHEEL [HWHEEL]]]
 *                               one mouse sample: motion, hid's buttons
 *                               (bit 0 left, 1 right, 2 middle, 3 forward,
 *                               4 back), wheel turns
 *   usbmouse connect|disconnect
 *   pad ID KIND                 controller ID (0 the handheld one, 1-8 the
 *                               players) is a KIND now: handheld, joydual,
 *                               pro, joyleft, joyright, gc, other, or none
 *   padbtn ID NAME [VALUE]      a button: A B X Y L R ZL ZR PLUS MINUS UP
 *                               DOWN LEFT RIGHT STICKL STICKR SL SR; VALUE 1
 *                               down, 0 up; without VALUE down, then up (a
 *                               controller that is not there connects first:
 *                               0 as the handheld one, the others as Pro
 *                               Controllers)
 *   padstick ID LX LY RX RY     the sticks, -32767..32767, up positive
 *   plus [MS]                   + on controller 0 (connected as handheld if
 *                               nothing is there), held MS ms (100)
 *   rumbledump PATH             each controller's rumble now: "ID STRONG WEAK"
 *
 * A ticker runs the frames the console's display thread would (input.c's
 * in_pad_frame for each controller, in_tick) every TICK_NS. A controller
 * that is the terminal's types a few keys on the PC (A Enter, B Backspace,
 * X Tab, - Escape, the D-pad the arrows): enough for the tests to see the
 * rule that a program's gamepad no longer types.
 *
 * Settings (ao_setting): AO_CFG=FILE, in ubuntu-ounce.cfg's format.
 */
#define _GNU_SOURCE
#include "kernel.h"
#include "hooks.h"
#include "gfx.h"
#include "input.h"
#include "localterm.h"
#include "vt.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define TICK_NS 10000000LL

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static in_pad g_pad[IN_MAX_IDS];
static uint64_t g_term_prev[IN_MAX_IDS];
static unsigned g_rumble[IN_MAX_IDS][2];
static uint64_t g_keys[4];
static int g_kbd_conn = 1, g_mouse_conn = 1;
static int g_started;

int ao_setting(const char *key, int def)
{
    const char *path = getenv("AO_CFG");
    FILE *f = path ? fopen(path, "r") : NULL;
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

/* The PC's stand-in for display_nx.c's mapping of the terminal's controller. */
static const struct {
    uint64_t bit;
    int code;
} g_term_keys[] = {
    {IN_PAD_A, LXK_ENTER}, {IN_PAD_B, LXK_BACKSPACE}, {IN_PAD_X, LXK_TAB},     {IN_PAD_MINUS, LXK_ESC},
    {IN_PAD_UP, LXK_UP},   {IN_PAD_DOWN, LXK_DOWN},   {IN_PAD_LEFT, LXK_LEFT}, {IN_PAD_RIGHT, LXK_RIGHT},
};

/* One frame, as the console's display thread runs it. g_lock held. */
static void frame(uint64_t now)
{
    in_tick(now);
    for (int id = 0; id < IN_MAX_IDS; id++) {
        uint64_t term = 0;
        if (!in_pad_frame(id, &g_pad[id], now, &term))
            term = 0;
        uint64_t changed = term ^ g_term_prev[id];
        for (size_t i = 0; i < sizeof(g_term_keys) / sizeof(g_term_keys[0]); i++)
            if (changed & g_term_keys[i].bit)
                display_input(DISPLAY_EV_KEY, g_term_keys[i].code, (term & g_term_keys[i].bit) ? 1 : 0);
        g_term_prev[id] = term;
        in_pad_rumble(id, now, &g_rumble[id][0], &g_rumble[id][1]);
    }
}

static void ticker(void *arg)
{
    (void)arg;
    while (!k_stopping) {
        pthread_mutex_lock(&g_lock);
        frame(k_now_ns());
        pthread_mutex_unlock(&g_lock);
        lterm_input_retry();   /* (as the console's frame does) */
        gfx_sleep_ns(TICK_NS);
    }
}

static void start(void)
{
    pthread_mutex_lock(&g_lock);
    int first = !g_started;
    g_started = 1;
    pthread_mutex_unlock(&g_lock);
    if (first)
        kplat_service_thread(ticker, NULL);
}

static const struct {
    const char *name;
    int kind;
} g_kinds[] = {
    {"none", IN_KIND_NONE},         {"handheld", IN_KIND_HANDHELD}, {"joydual", IN_KIND_JOYDUAL},
    {"pro", IN_KIND_PRO},           {"joyleft", IN_KIND_JOYLEFT},   {"joyright", IN_KIND_JOYRIGHT},
    {"gc", IN_KIND_GC},             {"other", IN_KIND_OTHER},
};

static const struct {
    const char *name;
    uint64_t bit;
} g_buttons[] = {
    {"A", IN_PAD_A},           {"B", IN_PAD_B},           {"X", IN_PAD_X},         {"Y", IN_PAD_Y},
    {"L", IN_PAD_L},           {"R", IN_PAD_R},           {"ZL", IN_PAD_ZL},       {"ZR", IN_PAD_ZR},
    {"PLUS", IN_PAD_PLUS},     {"MINUS", IN_PAD_MINUS},   {"UP", IN_PAD_UP},       {"DOWN", IN_PAD_DOWN},
    {"LEFT", IN_PAD_LEFT},     {"RIGHT", IN_PAD_RIGHT},   {"STICKL", IN_PAD_STICKL}, {"STICKR", IN_PAD_STICKR},
    {"SL", IN_PAD_LEFT_SL},    {"SR", IN_PAD_LEFT_SR},
};

/* Sets or clears bits of controller id's buttons; with hold_ms >= 0 sets
 * them, waits hold_ms (frames go on meanwhile), clears them. */
static void press(int id, uint64_t bits, int value, int hold_ms)
{
    pthread_mutex_lock(&g_lock);
    if (value)
        g_pad[id].buttons |= bits;
    else
        g_pad[id].buttons &= ~bits;
    pthread_mutex_unlock(&g_lock);
    if (hold_ms >= 0) {
        gfx_sleep_ns((int64_t)hold_ms * 1000000LL + 2 * TICK_NS);   /* (at least two frames see it) */
        press(id, bits, 0, -1);
    }
    gfx_sleep_ns(2 * TICK_NS);
}

static void keyboard_sample(void)
{
    pthread_mutex_lock(&g_lock);
    in_keyboard(g_keys, g_kbd_conn, k_now_ns());
    pthread_mutex_unlock(&g_lock);
}

int input_host_command(const char *cmd, char *rest)
{
    while (*rest == ' ' || *rest == '\t')
        rest++;
    char *a[6] = {NULL};
    int n = 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", rest);
    for (char *p = strtok(buf, " \t"); p && n < 6; p = strtok(NULL, " \t"))
        a[n++] = p;
    if (!strcmp(cmd, "usbkey") && n >= 1) {
        start();
        int u = (int)strtol(a[0], NULL, 0);
        if (u < 0 || u > 255)
            return 1;
        int v = n >= 2 ? atoi(a[1]) : -1;
        for (int step = 0; step < (v < 0 ? 2 : 1); step++) {
            int down = v < 0 ? step == 0 : v != 0;
            pthread_mutex_lock(&g_lock);
            if (down)
                g_keys[u / 64] |= 1ULL << (u % 64);
            else
                g_keys[u / 64] &= ~(1ULL << (u % 64));
            pthread_mutex_unlock(&g_lock);
            keyboard_sample();
            if (v < 0)
                gfx_sleep_ns(30000000);
        }
        return 1;
    }
    if (!strcmp(cmd, "usbkbd") && n >= 1) {
        start();
        g_kbd_conn = !strcmp(a[0], "connect");
        if (!g_kbd_conn)
            memset(g_keys, 0, sizeof(g_keys));
        keyboard_sample();
        return 1;
    }
    if (!strcmp(cmd, "usbmouse") && n >= 1) {
        start();
        pthread_mutex_lock(&g_lock);
        if (!strcmp(a[0], "connect") || !strcmp(a[0], "disconnect")) {
            g_mouse_conn = a[0][0] == 'c';
            in_mouse(0, 0, 0, 0, 0, g_mouse_conn);
        } else {
            in_mouse(atoi(a[0]), n >= 2 ? atoi(a[1]) : 0, n >= 5 ? atoi(a[4]) : 0, n >= 4 ? atoi(a[3]) : 0,
                     n >= 3 ? (uint32_t)strtoul(a[2], NULL, 0) : 0, g_mouse_conn);
        }
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (!strcmp(cmd, "pad") && n >= 2) {
        start();
        int id = atoi(a[0]);
        if (id < 0 || id >= IN_MAX_IDS)
            return 1;
        for (size_t i = 0; i < sizeof(g_kinds) / sizeof(g_kinds[0]); i++)
            if (!strcasecmp(a[1], g_kinds[i].name)) {
                pthread_mutex_lock(&g_lock);
                g_pad[id] = (in_pad){g_kinds[i].kind, 0, 0, 0, 0, 0};
                pthread_mutex_unlock(&g_lock);
            }
        gfx_sleep_ns(3 * TICK_NS);
        return 1;
    }
    if (!strcmp(cmd, "padbtn") && n >= 2) {
        start();
        int id = atoi(a[0]);
        if (id < 0 || id >= IN_MAX_IDS)
            return 1;
        pthread_mutex_lock(&g_lock);
        int fresh = !g_pad[id].kind;
        if (fresh)   /* nothing there: as on the console, a controller is (0: the handheld one) */
            g_pad[id].kind = id == 0 ? IN_KIND_HANDHELD : IN_KIND_PRO;
        pthread_mutex_unlock(&g_lock);
        if (fresh)
            gfx_sleep_ns(3 * TICK_NS);
        for (size_t i = 0; i < sizeof(g_buttons) / sizeof(g_buttons[0]); i++)
            if (!strcasecmp(a[1], g_buttons[i].name))
                press(id, g_buttons[i].bit, n >= 3 ? atoi(a[2]) : 1, n >= 3 ? -1 : 50);
        return 1;
    }
    if (!strcmp(cmd, "padstick") && n >= 5) {
        start();
        int id = atoi(a[0]);
        if (id < 0 || id >= IN_MAX_IDS)
            return 1;
        pthread_mutex_lock(&g_lock);
        g_pad[id].lx = atoi(a[1]);
        g_pad[id].ly = atoi(a[2]);
        g_pad[id].rx = atoi(a[3]);
        g_pad[id].ry = atoi(a[4]);
        pthread_mutex_unlock(&g_lock);
        gfx_sleep_ns(3 * TICK_NS);
        return 1;
    }
    if (!strcmp(cmd, "plus")) {
        start();
        pthread_mutex_lock(&g_lock);
        if (!g_pad[0].kind)
            g_pad[0].kind = IN_KIND_HANDHELD;
        pthread_mutex_unlock(&g_lock);
        gfx_sleep_ns(3 * TICK_NS);
        press(0, IN_PAD_PLUS, 1, n >= 1 ? atoi(a[0]) : 100);
        return 1;
    }
    if (!strcmp(cmd, "rumbledump") && n >= 1) {
        char tmp[600];
        snprintf(tmp, sizeof(tmp), "%s.tmp", a[0]);
        FILE *f = fopen(tmp, "w");
        if (!f)
            return 1;
        pthread_mutex_lock(&g_lock);
        for (int id = 0; id < IN_MAX_IDS; id++)
            if (g_pad[id].kind)
                fprintf(f, "%d %u %u\n", id, g_rumble[id][0], g_rumble[id][1]);
        pthread_mutex_unlock(&g_lock);
        fclose(f);
        rename(tmp, a[0]);
        return 1;
    }
    return 0;
}
