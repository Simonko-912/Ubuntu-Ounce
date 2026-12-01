/* SPDX-License-Identifier: MIT
 *
 * The console's input devices and the + menu, and what the displays
 * (display_nx.c, display_host.c) and the platforms' mains call of them:
 *
 *   input.c       both platforms: a USB keyboard's and a USB mouse's states
 *                 become Linux key, button and motion events, with Linux's
 *                 autorepeat, for the active VT (display_input); each
 *                 controller is a Linux gamepad (evdev.c: /dev/input/event3
 *                 and up, js0 and up) while a program has it open, and the
 *                 terminal's keyboard and pointer otherwise (display_nx.c's
 *                 mapping); + opens the menu.
 *   input_nx.c    the console: hid's keyboard, mouse and controllers, the
 *                 keyboard's LEDs, rumble, and ubuntu-ounce.cfg's settings.
 *   input_host.c  the PC: the same states from the tests' AO_INPUT and
 *                 AO_DISPLAY_INPUT commands, and settings from AO_CFG.
 *   menu.c        the + menu, which the display draws over the screen.
 *   quit.c        the graceful quit, and VT 1's resume at the next start.
 *   kagent.c      the k_lock agent: what the display's thread needs done
 *                 with k_lock held (typed input, the quit's steps, Save
 *                 now) runs on a thread that waits for it in line.
 *   evdev.c       the gamepads (with joydev and force feedback) beside the
 *                 keyboard, touchscreen and mouse; evdev_sys.c describes
 *                 all of them in /sys/class/input and /proc/bus/input.
 *
 * Threads and locks: the console calls input.c and menu.c on the display's
 * thread, once a frame; the PC from its test threads. None of it ever
 * waits for k_lock: the menu must open, draw and quit while a system call
 * holds it (the agent waits instead, and quit.c gives up on it at its
 * deadlines). input.c's
 * lock is taken before its routing lock (display_input), which is taken
 * before menu.c's, evdev.c's and the terminal's, never after; menu.c's is
 * never held while the display's lock is taken, nor while an event is
 * delivered.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "display.h"

/* ---- settings -------------------------------------------------------------- */
/* ubuntu-ounce.cfg's KEY=number on the console (the file in AO_CFG on the PC),
 * or def. Read when asked: callers keep what they need. */
int  ao_setting(const char *key, int def);

/* ---- the display's own input --------------------------------------------- */
/* An event as the display's input (display.h's types), from the displays'
 * own input and input.c's devices: the + menu takes it while it is open,
 * else it goes to the active VT's subscriber, a key's or button's release
 * to the VT that got its press (input.c). Any thread; it never waits for
 * k_lock. */
void display_input(int type, int code, int value);
/* The display's side of it: the event to VT vt's subscriber, as it is
 * (display_nx.c, display_host.c). */
void display_deliver(int vt, int type, int code, int value);
/* The menu opened: what the VTs were given as held (keys, buttons, a
 * touch) goes up at each, its own release later going nowhere (input.c;
 * menu.c calls it without its lock). */
void in_release_held(void);
/* The display can show the menu (a framebuffer is up): 0 makes + a hold to
 * quit, logged, as there is nothing to see. display_nx.c (the PC: 1, or 0
 * with AO_MENU_SCREEN=0 for the tests). */
int  display_can_show_menu(void);

#ifdef AO_HOST
/* input_host.c: a test's input command (word, then the rest of the line):
 * 1 if it was one of its own (display_host.c and gfx_host.c ask first). */
int  input_host_command(const char *cmd, char *rest);
#endif

/* ---- the USB keyboard and mouse (input.c) ------------------------------------ */
/* The keyboard's state: the HID usages down (keys[u / 64] bit u % 64; the
 * modifiers are usages 224-231), and whether one is connected (logged when
 * that changes). Each new sample, in order; now: k_now_ns(). */
void in_keyboard(const uint64_t keys[4], int connected, uint64_t now);
/* The LEDs the keyboard should show now (LED_NUML bit 0, LED_CAPSL bit 1,
 * LED_SCROLLL bit 2): the active VT's lock keys, as Linux's console has
 * them (VT 1: vt.c's; VT 7: what X wrote to event0). */
unsigned in_keyboard_leds(void);
/* The mouse: motion and wheel turns of one sample, the buttons held
 * (hid's: bit 0 left, 1 right, 2 middle, 3 forward, 4 back), and whether
 * one is connected (logged when that changes). */
void in_mouse(int dx, int dy, int wheel_x, int wheel_y, uint32_t buttons, int connected);
/* Often (every frame on the console, every few ms on the PC): the
 * keyboard's autorepeat. */
void in_tick(uint64_t now);
/* hid's ring of a device's last samples (input_ring.c): the header's tail
 * and count, nentries entries of stride bytes in storage, each a sampling
 * number, then at state_off the state (state_size bytes, its own sampling
 * number at sn_off). Up to max states into out, newest first, consecutive
 * ones only; never waits long (libounce's reader may, for ever). */
size_t in_ring_read(const uint64_t *tail, const uint64_t *count, const void *storage, size_t nentries,
                    size_t stride, size_t state_off, size_t state_size, size_t sn_off, void *out, size_t max);

/* ---- controllers (input.c) ----------------------------------------------------- */
#define IN_MAX_IDS 10       /* the platform's controller ids: 0 .. IN_MAX_IDS - 1 */
#define IN_MAX_PADS 8       /* gamepad slots: /dev/input/event3-10 and js0-7 */
#define IN_FIRST_PAD_EVENT 3

/* Buttons: hid's HidNpadButton bits (input_nx.c checks they are the same). */
enum {
    IN_PAD_A = 1 << 0, IN_PAD_B = 1 << 1, IN_PAD_X = 1 << 2, IN_PAD_Y = 1 << 3,
    IN_PAD_STICKL = 1 << 4, IN_PAD_STICKR = 1 << 5, IN_PAD_L = 1 << 6, IN_PAD_R = 1 << 7,
    IN_PAD_ZL = 1 << 8, IN_PAD_ZR = 1 << 9, IN_PAD_PLUS = 1 << 10, IN_PAD_MINUS = 1 << 11,
    IN_PAD_LEFT = 1 << 12, IN_PAD_UP = 1 << 13, IN_PAD_RIGHT = 1 << 14, IN_PAD_DOWN = 1 << 15,
    IN_PAD_STICKL_UP = 1 << 17, IN_PAD_STICKL_DOWN = 1 << 19,   /* hid's pseudo-buttons */
    IN_PAD_LEFT_SL = 1 << 24, IN_PAD_LEFT_SR = 1 << 25, IN_PAD_RIGHT_SL = 1 << 26, IN_PAD_RIGHT_SR = 1 << 27,
};

/* What a controller is (from its npad style). */
enum {
    IN_KIND_NONE = 0,
    IN_KIND_HANDHELD,       /* the Joy-Cons on the console */
    IN_KIND_JOYDUAL,        /* a pair of Joy-Cons, held apart: one gamepad */
    IN_KIND_PRO,            /* a Pro Controller */
    IN_KIND_JOYLEFT,        /* one Joy-Con alone */
    IN_KIND_JOYRIGHT,
    IN_KIND_GC,             /* a GameCube controller */
    IN_KIND_OTHER,
};

typedef struct {
    int kind;               /* IN_KIND_*; IN_KIND_NONE: nothing is there */
    uint64_t buttons;       /* IN_PAD_* held */
    int lx, ly, rx, ry;     /* the sticks, -32767..32767, up positive (hid's) */
} in_pad;

/* Controller id's state this frame (all of them, every frame: one that is
 * gone has kind IN_KIND_NONE). It is the gamepad of the slot input.c gave
 * it (hot-plug: the slot's nodes appear, logged), and its events go there
 * while a program has that gamepad open; + opens the menu (held for
 * PLUS_HOLD_NS while a program has it). Returns 1 when the controller is
 * the terminal's this frame (not a program's, the menu closed), with the
 * buttons for the terminal's mapping in *term (never +). */
int  in_pad_frame(int id, const in_pad *p, uint64_t now, uint64_t *term);
/* The rumble controller id should play now (FF_RUMBLE effects, with
 * FF_GAIN; nothing while the menu is open): 0-65535 for the strong (low)
 * and weak (high) motors. 1 when it changed since the last call. */
int  in_pad_rumble(int id, uint64_t now, unsigned *strong, unsigned *weak);
/* The frames stopped for a while (the software keyboard): the buttons held
 * at the next frame count only from their next press. */
void in_swallow_held(void);

/* ---- evdev.c's gamepads ---------------------------------------------------------- */
/* Gamepad slot `slot` (/dev/input/event(3 + slot) and js(slot)) is a
 * controller of this kind from now on: its nodes open, /sys shows it. */
void evdev_pad_attach(int slot, int kind);
/* It went: its readers get ENODEV, as after an unplug; so do new opens. */
void evdev_pad_detach(int slot);
/* A program has the slot's gamepad open (its event node or its js node). */
int  evdev_pad_open(int slot);
/* The controller's state, as gamepad events (what changed, then
 * SYN_REPORT; joydev's events too). No locks needed by the caller. */
void evdev_pad_state(int slot, uint64_t buttons, int lx, int ly, int rx, int ry);
/* The force-feedback mix playing now: FF_RUMBLE effects summed and capped,
 * times FF_GAIN; 0-65535 each. */
void evdev_pad_rumble(int slot, uint64_t now, unsigned *strong, unsigned *weak);
/* event0's autorepeat (EVIOCSREP): the delay and the period in ms. */
void evdev_kbd_rep(int *delay_ms, int *period_ms);
/* event0's LEDs as a program set them (X writes EV_LED): bit LED_NUML... */
unsigned evdev_kbd_leds(void);
/* The kind's name ("Pro Controller"...), for the log. */
const char *in_kind_name(int kind);

/* ---- evdev.c's devices, for evdev_sys.c's /sys and /proc ------------------------- */
typedef struct {
    const char *name, *phys;
    uint16_t bustype, vendor, product, version;
    uint64_t prop, ev, rel, abs, msc, led, snd, sw;
    const uint64_t *key;    /* KEY_MAX + 1 bits */
    const uint64_t *ff;     /* FF_MAX + 1 bits */
    int event;              /* /dev/input/event<event> */
    int js;                 /* /dev/input/js<js>, or -1 */
    int kbd;                /* Linux's kbd and leds handlers would take it */
} evdev_info;
#define EVDEV_NDEV (IN_FIRST_PAD_EVENT + IN_MAX_PADS)
/* Device i (0 .. EVDEV_NDEV - 1, input<i>, event<i>): 1 and *out if it is
 * there now, 0 if not (a gamepad slot without a controller). */
int  evdev_describe(int i, evdev_info *out);
void evdev_sys_boot(void);  /* evdev_sys.c: the /sys and /proc entries */

/* ---- the + menu (menu.c) ------------------------------------------------------------ */
enum { MENU_UP = 1, MENU_DOWN, MENU_A, MENU_B, MENU_PLUS };
int  menu_is_open(void);
void menu_open(void);
/* A controller's button for the menu while it is open (input.c). */
void menu_button(int b);
/* An event display_input would deliver: 1 if the menu took it, which it
 * does with every one while it is open (the keyboard's arrows, Enter and
 * Escape choose; a tap on a line chooses it, a tap outside closes). */
int  menu_filter(int type, int code, int value);
/* The menu's Quit was confirmed (or + held for a quit without a screen):
 * the platform's main ends the programs (quit.c) and leaves. */
int  menu_quit_requested(void);
void menu_request_quit(void);
/* While quitting: the line of progress the menu shows (quit.c). */
void menu_status(const char *text);
/* At a start after a quit that kept VT 1 (quit.c): the box asks whether to
 * show it again (the shell was in dir). menu_ask_answer: 1 show it, 0
 * start fresh, -1 not answered yet; with otherwise >= 0, an unanswered
 * question is closed with that answer. */
void menu_ask_resume(const char *dir);
int  menu_ask_answer(int otherwise);
/* The menu as the display draws it: its box on the 1920x1080 screen and
 * the box's XRGB8888 pixels; NULL while closed. version changes whenever
 * the pixels do. The display's thread, before it composes a frame, without
 * the display's lock (the pixels are drawn here when they changed). */
typedef struct {
    int x, y, w, h, stride;
    const uint32_t *px;
    unsigned version;
} menu_overlay;
const menu_overlay *menu_overlay_get(void);
/* The menu's lines as text, one per line, '>' before the chosen one (the
 * tests); "" while closed. Returns the length. */
size_t menu_text(char *buf, size_t len);

/* ---- the k_lock agent (kagent.c) ---------------------------------------------------- */
/* Work with k_lock held for a thread that must not wait for it (the
 * display's): run by the agent's thread, which waits for k_lock in line
 * with the system calls. A job is static, and runs once per post. */
enum { KJOB_IDLE, KJOB_QUEUED, KJOB_RUNNING, KJOB_DONE, KJOB_EXPIRED };
#define KJOB_NOLOCK 1               /* the job takes k_lock itself */
typedef struct kjob {
    void (*fn)(void *arg);          /* with k_lock held, unless KJOB_NOLOCK */
    void *arg;
    int flags;
    int state;                      /* KJOB_*, under the agent's lock (kagent_state) */
    int queued, again;              /* the agent's */
    struct kjob *next;
} kjob;
/* At boot, before any guest thread: the agent's thread. kagent_stop: no
 * job starts from now on (the console's freeze and shutdown). */
void kagent_start(void);
void kagent_stop(void);
/* k_lock now, if it is free: 1 (the caller unlocks it), else 0 at once. */
int  kagent_try(void);
/* The job runs on the agent, after the ones queued before it; posted
 * while queued, nothing more; while running, once more afterwards. */
void kagent_post(kjob *j);
int  kagent_state(kjob *j);
/* The job at once if k_lock is free, else on the agent, waited for until
 * deadline (k_now_ns), frame(arg) about every 16 ms meanwhile (NULL:
 * none). 1 when it ran; 0 when it had not started by then: it never will. */
int  kagent_run(kjob *j, uint64_t deadline, void (*frame)(void *), void *arg);

/* ---- the graceful quit and the terminal's resume (quit.c) -------------------------- */
#define QUIT_GRACE_NS 3000000000LL   /* how long programs get to save and exit */
/* First, before any signal: VT 1's screen and scrollback and the login
 * shell's directory go into the state folder (resume_terminal=1); frame(arg)
 * runs while k_lock is waited for (NULL: none). */
void quit_save_terminal(void (*frame)(void *), void *arg);
/* SIGHUP and SIGCONT to every process of a session with a terminal (its
 * hang-up), SIGTERM to every process, then up to grace_ns for them to end;
 * frame(arg) runs every 50 ms meanwhile (the console keeps the screen and
 * the menu's progress line going). k_lock through the agent (kagent.c),
 * never waited for past the deadline. Returns how many processes are left
 * (-1: k_lock could not be had at all), for nx/main.c's SIGKILL and
 * freeze. */
int  quit_programs(int64_t grace_ns, void (*frame)(void *), void *arg);
/* Before the first shell, k_state_dir set: if the last session quit with
 * VT 1 kept, the menu asks whether to show it again (resume_terminal=1;
 * 2 shows it without asking, 0 never), frame(arg) running meanwhile (the
 * console's screen; NULL on the PC, whose own threads run the frames).
 * Then VT 1 shows the saved screen and the first shell starts in the saved
 * directory, or nothing comes back. */
void quit_resume_boot(void (*frame)(void *), void *arg);
/* Just before the first shell starts: the log's line about it. */
void quit_resume_notice(void);
/* init.c: the directory the next pid 1 starts in, once (NULL: /). */
extern const char *k_init_cwd;
