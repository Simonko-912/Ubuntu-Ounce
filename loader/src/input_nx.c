/* SPDX-License-Identifier: MIT
 *
 * The console's input devices through hid (input.h): what input.c makes
 * Linux devices of. display_nx.c calls input_nx_init once (with the
 * framebuffer) and input_nx_frame every frame, on the display's thread.
 *
 *   The USB keyboard and mouse: hid's keyboard and mouse states (shared
 *   memory, like the controllers'; not usb:hs, which kaiHEN's notes say
 *   ends the game). libounce's hidInitializeKeyboard and hidInitializeMouse
 *   end the game when hid refuses to activate them (diagAbortWithResult),
 *   so the activation commands (31, 21) are sent here, and a refusal is
 *   logged and leaves the device off. On by default: usb_keyboard=0 and
 *   usb_mouse=0 in ubuntu-ounce.cfg turn them off. Every sample since the
 *   last frame is taken, in order, so a quick key press and all of the
 *   mouse's motion count: their rings are read with input_ring.c's
 *   in_ring_read, not with hidGetKeyboardStates and hidGetMouseStates,
 *   which can start over for ever on a ring whose numbers are not
 *   consecutive (not known for Switch 2's). The keyboard's lock LEDs
 *   follow the active VT (hidSendKeyboardLockKeyEvent, only when they
 *   change).
 *
 *   The controllers: the handheld Joy-Cons and players 1 to 8 (controllers=N
 *   in ubuntu-ounce.cfg, 8 by default; main.c configured one). Each is read
 *   on its own, so each is a gamepad of its own; the ones that are the
 *   terminal's come back to display_nx.c as one pad for its mapping.
 *
 *   Rumble (rumble=0 turns it off): a gamepad's force-feedback mix, sent
 *   with hidSendVibrationValues when it changes (and again every
 *   VIB_RESEND_NS while it plays), 160 Hz for the strong motor and 320 Hz
 *   for the weak one, as games' rumble does. The calls return a result and
 *   never end the game; a controller whose vibration cannot be set up is
 *   logged once and left still.
 */
#include <switch.h>

#include "kernel.h"
#include "hooks.h"
#include "input.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VIB_RESEND_NS 200000000ULL

/* The settings file (nx/main.c: in the app's folder). */
extern char ao_cfg_path[];

#define SAME(a, b) ((u64)(a) == (u64)(b))
_Static_assert(SAME(IN_PAD_A, HidNpadButton_A) && SAME(IN_PAD_PLUS, HidNpadButton_Plus) &&
                   SAME(IN_PAD_DOWN, HidNpadButton_Down) && SAME(IN_PAD_STICKL_UP, HidNpadButton_StickLUp) &&
                   SAME(IN_PAD_STICKL_DOWN, HidNpadButton_StickLDown) && SAME(IN_PAD_LEFT_SL, HidNpadButton_LeftSL) &&
                   SAME(IN_PAD_RIGHT_SR, HidNpadButton_RightSR) && SAME(IN_PAD_ZR, HidNpadButton_ZR) &&
                   SAME(IN_PAD_STICKR, HidNpadButton_StickR),
               "input.h's buttons are hid's");

/* input.c's ids: 0 the handheld Joy-Cons, then players 1 to 8. */
static const HidNpadIdType g_ids[] = {HidNpadIdType_Handheld, HidNpadIdType_No1, HidNpadIdType_No2,
                                      HidNpadIdType_No3,      HidNpadIdType_No4, HidNpadIdType_No5,
                                      HidNpadIdType_No6,      HidNpadIdType_No7, HidNpadIdType_No8};
#define NIDS (int)(sizeof(g_ids) / sizeof(g_ids[0]))
_Static_assert(sizeof(g_ids) / sizeof(g_ids[0]) <= IN_MAX_IDS, "ids");

static int g_ready;
static int g_players = 1;
static PadState g_np[NIDS];
static PadState g_term;          /* the terminal's controllers, as one pad */
static int g_kbd, g_mouse, g_rumble;
static u64 g_kbd_seq, g_mouse_seq;      /* the last sample taken, once one was (g_*_seen) */
static int g_kbd_seen, g_mouse_seen;
static unsigned g_leds_sent = ~0u;
static int g_leds_failed;

typedef struct {
    u32 style;                   /* the style the handles are for (0: none yet) */
    int n;                       /* handles: 2 (both Joy-Cons, a Pro's two motors) or 1 */
    HidVibrationDeviceHandle h[2];
    int failed;
    uint64_t last;               /* the last send */
    unsigned strong, weak;
} vib;
static vib g_vib[NIDS];

int ao_setting(const char *key, int def)
{
    FILE *f = fopen(ao_cfg_path, "r");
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

/* hid's Activate<Device> (with the applet's id and the process id), as
 * libounce sends it, but a refusal comes back instead of ending the game. */
static Result hid_activate(u32 cmd)
{
    u64 aruid = appletGetAppletResourceUserId();
    return serviceDispatchIn(hidGetServiceSession(), cmd, aruid, .in_send_pid = true);
}

static void rumble_off(void *arg);

void input_nx_init(void)
{
    if (g_ready)
        return;
    g_ready = 1;
    int players = ao_setting("controllers", 8);
    players = players < 1 ? 1 : players > 8 ? 8 : players;
    if (players > 1) {
        /* padConfigureInput would end the game on a refusal: the same call,
         * with its result kept. */
        HidNpadIdType ids[9];
        for (int i = 0; i < players; i++)
            ids[i] = (HidNpadIdType)(HidNpadIdType_No1 + i);
        ids[players] = HidNpadIdType_Handheld;
        Result rc = hidSetSupportedNpadIdType(ids, (size_t)players + 1);
        if (R_SUCCEEDED(rc))
            g_players = players;
        else
            klog("input: hid takes one player only (%#x): one controller and the handheld ones", rc);
    }
    for (int i = 0; i < NIDS; i++)
        padInitializeWithMask(&g_np[i], 1UL << g_ids[i]);
    if (ao_setting("usb_keyboard", 1)) {
        Result rc = hid_activate(31);
        g_kbd = R_SUCCEEDED(rc);
        if (!g_kbd)
            klog("input: hid refused the USB keyboard (%#x): it is off", rc);
    }
    if (ao_setting("usb_mouse", 1)) {
        Result rc = hid_activate(21);
        g_mouse = R_SUCCEEDED(rc);
        if (!g_mouse)
            klog("input: hid refused the USB mouse (%#x): it is off", rc);
    }
    g_rumble = ao_setting("rumble", 1);
    k_on_shutdown(rumble_off, NULL);
    klog("input: %d player(s) and the handheld Joy-Cons as gamepads (event%d and up); USB keyboard %s, mouse %s, "
         "rumble %s",
         g_players, IN_FIRST_PAD_EVENT, g_kbd ? "on" : "off", g_mouse ? "on" : "off", g_rumble ? "on" : "off");
}

static int kind_of(u32 style)
{
    if (style & HidNpadStyleTag_NpadHandheld)
        return IN_KIND_HANDHELD;
    if (style & HidNpadStyleTag_NpadJoyDual)
        return IN_KIND_JOYDUAL;
    if (style & HidNpadStyleTag_NpadFullKey)
        return IN_KIND_PRO;
    if (style & HidNpadStyleTag_NpadJoyLeft)
        return IN_KIND_JOYLEFT;
    if (style & HidNpadStyleTag_NpadJoyRight)
        return IN_KIND_JOYRIGHT;
    if (style & HidNpadStyleTag_NpadGc)
        return IN_KIND_GC;
    return style ? IN_KIND_OTHER : IN_KIND_NONE;
}

/* ---- rumble ------------------------------------------------------------------------ */

static void vib_send(int i, unsigned strong, unsigned weak, uint64_t now)
{
    vib *v = &g_vib[i];
    u32 style = g_np[i].style_set;
    if (!style || v->failed)
        return;
    if (v->style != style) {
        /* Two handles for both Joy-Cons or a Pro Controller, one for a
         * Joy-Con alone (hid's rule). */
        u32 tag = style & HidNpadStyleTag_NpadHandheld   ? HidNpadStyleTag_NpadHandheld
                : style & HidNpadStyleTag_NpadJoyDual    ? HidNpadStyleTag_NpadJoyDual
                : style & HidNpadStyleTag_NpadFullKey    ? HidNpadStyleTag_NpadFullKey
                : style & HidNpadStyleTag_NpadJoyLeft    ? HidNpadStyleTag_NpadJoyLeft
                : style & HidNpadStyleTag_NpadJoyRight   ? HidNpadStyleTag_NpadJoyRight
                : style & HidNpadStyleTag_NpadGc         ? HidNpadStyleTag_NpadGc
                                                         : 0;
        int n = tag & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight | HidNpadStyleTag_NpadGc) ? 1 : 2;
        Result rc = tag ? hidInitializeVibrationDevices(v->h, n, g_ids[i], (HidNpadStyleTag)tag)
                        : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (R_FAILED(rc)) {
            v->failed = 1;
            klog("input: controller %d cannot rumble (hidInitializeVibrationDevices %#x)", i, rc);
            return;
        }
        v->style = style;
        v->n = n;
    }
    HidVibrationValue val[2];
    for (int k = 0; k < v->n; k++)
        val[k] = (HidVibrationValue){(float)strong / 65535.0f, 160.0f, (float)weak / 65535.0f, 320.0f};
    Result rc = hidSendVibrationValues(v->h, val, v->n);
    if (R_FAILED(rc)) {
        v->failed = 1;
        klog("input: controller %d: rumble failed (hidSendVibrationValues %#x); it stays still", i, rc);
        return;
    }
    v->last = now;
    v->strong = strong;
    v->weak = weak;
}

/* At the quit: nothing keeps rumbling once the programs are gone. */
static void rumble_off(void *arg)
{
    (void)arg;
    for (int i = 0; i < NIDS; i++)
        if (g_vib[i].style && (g_vib[i].strong || g_vib[i].weak))
            vib_send(i, 0, 0, 0);
}

/* ---- the frame ------------------------------------------------------------------------ */

/* hid's keyboard and mouse rings, newest first (input_ring.c: see above),
 * in the shared memory libounce maps at start (none: nothing to read). */
static size_t keyboard_states(HidKeyboardState *st, size_t max)
{
    HidSharedMemory *shm = hidGetSharedmemAddr();
    if (!shm)
        return 0;
    HidKeyboardLifo *l = &shm->keyboard.lifo;
    return in_ring_read(&l->header.tail, &l->header.count, l->storage, sizeof(l->storage) / sizeof(l->storage[0]),
                        sizeof(l->storage[0]), offsetof(HidKeyboardStateAtomicStorage, state),
                        sizeof(HidKeyboardState), offsetof(HidKeyboardState, sampling_number), st, max);
}

static size_t mouse_states(HidMouseState *st, size_t max)
{
    HidSharedMemory *shm = hidGetSharedmemAddr();
    if (!shm)
        return 0;
    HidMouseLifo *l = &shm->mouse.lifo;
    return in_ring_read(&l->header.tail, &l->header.count, l->storage, sizeof(l->storage) / sizeof(l->storage[0]),
                        sizeof(l->storage[0]), offsetof(HidMouseStateAtomicStorage, state), sizeof(HidMouseState),
                        offsetof(HidMouseState, sampling_number), st, max);
}

static void keyboard_frame(uint64_t now)
{
    HidKeyboardState st[17];
    size_t n = keyboard_states(st, 17);
    if (!n)
        return;
    if (g_kbd_seen && st[0].sampling_number < g_kbd_seq)
        g_kbd_seen = 0;   /* hid started counting again */
    /* Every sample since the last frame, oldest first; the first time
     * only the newest (what is held now, not what came before). */
    for (size_t i = g_kbd_seen ? n : 1; i-- > 0;) {
        if (g_kbd_seen && st[i].sampling_number <= g_kbd_seq)
            continue;
        /* libounce's 64-bit modifiers are hid's modifiers (low half) and
         * attributes (high half: bit 0, a keyboard is connected). */
        int connected = (int)(st[i].modifiers >> 32 & 1);
        in_keyboard(st[i].keys, connected, now);
        g_kbd_seq = st[i].sampling_number;
        g_kbd_seen = 1;
    }
    /* The lock LEDs: the active VT's. */
    unsigned want = in_keyboard_leds();
    if (want != g_leds_sent && !g_leds_failed && (st[0].modifiers >> 32 & 1)) {
        u32 ev = (want & 1 ? HidKeyboardLockKeyEvent_NumLockOn : HidKeyboardLockKeyEvent_NumLockOff) |
                 (want & 2 ? HidKeyboardLockKeyEvent_CapsLockOn : HidKeyboardLockKeyEvent_CapsLockOff) |
                 (want & 4 ? HidKeyboardLockKeyEvent_ScrollLockOn : HidKeyboardLockKeyEvent_ScrollLockOff);
        Result rc = hidSendKeyboardLockKeyEvent(ev);
        if (R_FAILED(rc)) {
            g_leds_failed = 1;
            klog("input: the keyboard's LEDs cannot be set (%#x)", rc);
        }
        g_leds_sent = want;
    }
}

static void mouse_frame(void)
{
    HidMouseState st[17];
    size_t n = mouse_states(st, 17);
    if (!n)
        return;
    if (g_mouse_seen && st[0].sampling_number < g_mouse_seq)
        g_mouse_seen = 0;
    for (size_t i = g_mouse_seen ? n : 1; i-- > 0;) {
        if (g_mouse_seen && st[i].sampling_number <= g_mouse_seq)
            continue;
        in_mouse(st[i].delta_x, st[i].delta_y, st[i].wheel_delta_x, st[i].wheel_delta_y, st[i].buttons,
                 !!(st[i].attributes & HidMouseAttribute_IsConnected));
        g_mouse_seq = st[i].sampling_number;
        g_mouse_seen = 1;
    }
}

PadState *input_nx_frame(uint64_t now)
{
    if (!g_ready)
        input_nx_init();
    if (g_kbd)
        keyboard_frame(now);
    if (g_mouse)
        mouse_frame();
    in_tick(now);
    u64 term = 0;
    HidAnalogStickState sticks[2] = {{0, 0}, {0, 0}};
    for (int i = 0; i < NIDS; i++) {
        if (i > g_players)
            break;   /* (players beyond the ones hid takes are never there) */
        PadState *p = &g_np[i];
        padUpdate(p);
        in_pad s = {IN_KIND_NONE, 0, 0, 0, 0, 0};
        if (padIsConnected(p)) {
            HidAnalogStickState l = padGetStickPos(p, 0), r = padGetStickPos(p, 1);
            s = (in_pad){kind_of(padGetStyleSet(p)), padGetButtons(p), l.x, l.y, r.x, r.y};
        }
        uint64_t b = 0;
        if (in_pad_frame(i, &s, now, &b)) {
            term |= b;
            /* The sticks of the first that moves one, as padUpdate takes them. */
            if (!sticks[0].x && !sticks[0].y)
                sticks[0] = (HidAnalogStickState){s.lx, s.ly};
            if (!sticks[1].x && !sticks[1].y)
                sticks[1] = (HidAnalogStickState){s.rx, s.ry};
        }
        unsigned strong, weak;
        int changed = in_pad_rumble(i, now, &strong, &weak);
        if (g_rumble && (changed || ((strong || weak) && now - g_vib[i].last >= VIB_RESEND_NS)))
            vib_send(i, strong, weak, now);
    }
    g_term.buttons_old = g_term.buttons_cur;
    g_term.buttons_cur = term;
    g_term.sticks[0] = sticks[0];
    g_term.sticks[1] = sticks[1];
    return &g_term;
}
