/* SPDX-License-Identifier: MIT
 *
 * /dev/input/event0-2: Linux's input event devices (linux/input.h), fed by
 * the display's input for virtual terminal 7 (display.h):
 *
 *   event0  ubuntu-ounce keyboard      every key below BTN_MISC (and KEY_OK..),
 *                                  LEDs, autorepeat; the software
 *                                  keyboard's text arrives as key presses
 *                                  (US layout, with Shift or Ctrl)
 *   event1  ubuntu-ounce touchscreen   ABS_X/ABS_Y in screen pixels (the range
 *                                  is the screen's size), BTN_TOUCH
 *   event2  ubuntu-ounce mouse         REL_X/REL_Y, wheels, five buttons
 *   event3-10  the controllers       one Linux gamepad per controller (the
 *                                  Joy-Con pair is one), as hid-nintendo
 *                                  makes them: BTN_SOUTH/EAST/NORTH/WEST by
 *                                  position, the shoulders, the sticks
 *                                  (ABS_X/Y, ABS_RX/RY), the D-pad (HAT0),
 *                                  FF_RUMBLE; input.c fills them in
 *   js0-7   the same controllers through joydev (linux/joystick.h)
 *
 * The USB keyboard and mouse are not devices of their own: input.c turns
 * them into the display's events, so they reach event0 and event2 (and VT
 * 1) as the controller's keys and pointer do. A gamepad slot without a
 * controller keeps its nodes, which then say ENODEV (as an unplugged
 * device's do); hot-plug revokes the readers it had. While a program has a
 * gamepad open, the controller is that program's (input.c): it no longer
 * types into the terminal. Force feedback is ff-memless's: up to
 * FF_EFFECTS FF_RUMBLE effects per gamepad, owned by the file that
 * uploaded them, summed and scaled by FF_GAIN; input.c plays the mix on
 * the controller.
 *
 * Each reader has its own queue (Linux's evdev clients): EVQ events, then
 * SYN_DROPPED. Every packet ends with SYN_REPORT. A keyboard event is a
 * packet of its own at once. Pointer events are gathered into a packet,
 * since the display delivers a frame's events one by one: positions first,
 * then relative motion, then buttons, whatever order they came in. A
 * packet goes out when it has both coordinates, a mouse button changes, an
 * axis comes again, or at the next tick (gfx.c) once 2 ms passed quietly.
 *
 * The display's thread calls in without k_lock: devices and queues have
 * their own lock (g_lock), always taken after k_lock, never before.
 */
#include "gfx.h"
#include "hooks.h"
#include "ao_lock.h"
#include "input.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EVQ 1024
#define NDEV EVDEV_NDEV     /* event0-2, then the gamepad slots (input.h) */
#define NPEND 16
#define QUIET_NS 2000000ULL
#define NWORDS(bits) (((bits) + 63) / 64)
#define KEYWORDS NWORDS(LX_KEY_MAX + 1)

enum { DEV_KBD, DEV_TOUCH, DEV_MOUSE };

/* linux/input-event-codes.h: what the gamepads add (gfx.h has the rest). */
#define LX_BTN_SOUTH 0x130
#define LX_BTN_EAST 0x131
#define LX_BTN_NORTH 0x133
#define LX_BTN_WEST 0x134
#define LX_BTN_TL 0x136
#define LX_BTN_TR 0x137
#define LX_BTN_TL2 0x138
#define LX_BTN_TR2 0x139
#define LX_BTN_SELECT 0x13a
#define LX_BTN_START 0x13b
#define LX_BTN_THUMBL 0x13d
#define LX_BTN_THUMBR 0x13e
#define LX_ABS_RX 0x03
#define LX_ABS_RY 0x04
#define LX_ABS_HAT0X 0x10
#define LX_ABS_HAT0Y 0x11
#define LX_FF_RUMBLE 0x50
#define LX_FF_GAIN 0x60
#define LX_EVIOCSFF LX_IOC(LX_IOC_WRITE, 'E', 0x80, 48)    /* struct ff_effect: 48 bytes on arm64 */
#define LX_EVIOCRMFF LX_IOC(LX_IOC_WRITE, 'E', 0x81, 4)
/* linux/joystick.h */
#define LX_JS_EVENT_BUTTON 0x01
#define LX_JS_EVENT_AXIS 0x02
#define LX_JS_EVENT_INIT 0x80
#define LX_JSIOCGVERSION LX_IOC(LX_IOC_READ, 'j', 0x01, 4)
#define LX_JSIOCGAXES LX_IOC(LX_IOC_READ, 'j', 0x11, 1)
#define LX_JSIOCGBUTTONS LX_IOC(LX_IOC_READ, 'j', 0x12, 1)
#define LX_JSIOCSCORR LX_IOC(LX_IOC_WRITE, 'j', 0x21, 36)
#define LX_JSIOCGCORR LX_IOC(LX_IOC_READ, 'j', 0x22, 36)
#define LX_JSIOC_NAME 0x13      /* JSIOCGNAME(len), read */
#define LX_JSIOC_GAXMAP 0x32    /* read, up to ABS_CNT bytes */
#define LX_JSIOC_SAXMAP 0x31
#define LX_JSIOC_GBTNMAP 0x34   /* read, up to KEY_MAX - BTN_MISC + 1 u16s */
#define LX_JSIOC_SBTNMAP 0x33
#define LX_JS_CORR_NONE 0
#define LX_JS_CORR_BROKEN 1

#define FF_EFFECTS 16           /* EVIOCGEFFECTS: a gamepad's room for effects */
#define JSQ 256                 /* a js reader's queue */
#define NJSKEY (LX_KEY_MAX - LX_BTN_MISC + 1)
#define NPADKEY 16              /* the codes a gamepad has, at most */

typedef struct {
    uint64_t ns;        /* CLOCK_MONOTONIC */
    uint16_t type, code;
    int32_t value;
} kev;

typedef struct evdev evdev;
typedef struct evclient evclient;

/* A force-feedback effect (EVIOCSFF): FF_RUMBLE only, as ff-memless keeps
 * it. Played `count` times from start_ns: each time delay_ms of nothing,
 * then length_ms (0: for ever) of the two magnitudes. */
typedef struct {
    evclient *owner;            /* the file that uploaded it; NULL: free */
    uint16_t strong, weak;
    uint16_t length_ms, delay_ms;
    uint64_t start_ns;
    int32_t count;              /* 0: stopped */
} ffeffect;

/* linux/joystick.h's records. */
typedef struct {
    uint32_t time;              /* milliseconds */
    int16_t value;
    uint8_t type, number;
} lx_js_event;

typedef struct {
    int32_t coef[8];
    int16_t prec;
    uint16_t type;
} lx_js_corr;

_Static_assert(sizeof(lx_js_event) == 8, "js_event");
_Static_assert(sizeof(lx_js_corr) == 36, "js_corr");

typedef struct jsclient jsclient;
struct jsclient {
    struct joydev *js;
    unsigned head, len;
    int startup;                /* INIT events given so far: buttons, then axes */
    int revoked;
    jsclient *next;
    lx_js_event q[JSQ];
};

/* A gamepad's js node (joydev.c's struct joydev): its buttons and axes are
 * numbered in the order Linux gives them, and its axes corrected to
 * -32767..32767 with joydev's default correction. */
struct joydev {
    int nabs, nkey;
    uint8_t absmap[LX_ABS_MAX + 1];     /* ABS code -> axis */
    uint8_t abspam[LX_ABS_MAX + 1];     /* axis -> ABS code (JSIOCGAXMAP) */
    uint16_t keymap[NJSKEY];            /* code - BTN_MISC -> button */
    uint16_t keypam[NJSKEY];            /* button -> code (JSIOCGBTNMAP) */
    lx_js_corr corr[LX_ABS_MAX + 1];    /* per axis */
    int16_t abs[LX_ABS_MAX + 1];        /* per axis: the corrected value */
    jsclient *clients;
    int nclients;
};

struct evclient {
    evdev *dev;
    unsigned head, len;
    int clock;          /* LX_CLOCK_* of the time stamps */
    int revoked;
    evclient *next;
    kev q[EVQ];
};

struct evdev {
    const char *name, *phys;
    lx_input_id id;
    uint64_t evbit, relbit, absbit, mscbit, ledbit, sndbit, swbit, propbit;
    uint64_t keybit[KEYWORDS], ffbit[2];
    lx_input_absinfo abs[LX_ABS_MAX + 1];
    uint64_t key[KEYWORDS];     /* keys down now */
    uint64_t led, snd, sw;
    uint32_t rep[2];
    evclient *clients, *grab;
    int nclients;
    kev pend[NPEND];            /* the packet being gathered (pointers) */
    int npend;
    uint64_t pend_ns;
    int present;                /* 0: a gamepad slot with no controller (opens say ENODEV) */
    char name_buf[48], phys_buf[24];
    int nff;                    /* EVIOCGEFFECTS: effects it takes (gamepads) */
    ffeffect ff[FF_EFFECTS];
    uint32_t gain;              /* FF_GAIN, 0-0xffff */
    struct joydev *js;          /* its js node (gamepads) */
};

static evdev g_dev[NDEV];
static ao_lock_t g_lock;
static int g_mt_slot;
static struct joydev g_js[IN_MAX_PADS];

static void set_bit(uint64_t *w, unsigned b) { w[b / 64] |= 1ULL << (b % 64); }
static void clr_bit(uint64_t *w, unsigned b) { w[b / 64] &= ~(1ULL << (b % 64)); }
static int get_bit(const uint64_t *w, unsigned b) { return (int)((w[b / 64] >> (b % 64)) & 1); }

int evdev_in_use(void)
{
    int n = 0;
    for (int i = 0; i < NDEV; i++)
        n += g_dev[i].nclients;
    for (int i = 0; i < IN_MAX_PADS; i++)
        n += g_js[i].nclients;
    return n;
}

/* ---- queues ------------------------------------------------------------------ */

static void client_push(evclient *c, kev e)
{
    if (c->revoked)
        return;
    if (c->len == EVQ) {
        /* Overflow: what was queued is dropped, the reader is told. */
        c->head = 0;
        c->len = 1;
        c->q[0] = (kev){e.ns, LX_EV_SYN, LX_SYN_DROPPED, 0};
    }
    c->q[(c->head + c->len) % EVQ] = e;
    c->len++;
}

static void dev_push(evdev *d, uint16_t type, uint16_t code, int32_t value, uint64_t ns)
{
    kev e = {ns, type, code, value};
    if (d->grab) {
        client_push(d->grab, e);
        return;
    }
    for (evclient *c = d->clients; c; c = c->next)
        client_push(c, e);
}

/* An event through the device's state: 1 if it changes something (Linux's
 * input core drops the ones that do not; a key repeat always passes). */
static int dev_apply(evdev *d, const kev *e)
{
    switch (e->type) {
    case LX_EV_KEY:
        if (e->code > LX_KEY_MAX || !get_bit(d->keybit, e->code))
            return 0;
        if (e->value == 2)
            return get_bit(d->key, e->code);
        if (get_bit(d->key, e->code) == (e->value != 0))
            return 0;
        if (e->value)
            set_bit(d->key, e->code);
        else
            clr_bit(d->key, e->code);
        return 1;
    case LX_EV_ABS:
        if (e->code > LX_ABS_MAX || !(d->absbit >> e->code & 1) || d->abs[e->code].value == e->value)
            return 0;
        d->abs[e->code].value = e->value;
        return 1;
    case LX_EV_REL:
        return e->code <= LX_REL_MAX && (d->relbit >> e->code & 1) && e->value != 0;
    case LX_EV_LED:
        if (e->code > LX_LED_MAX || !(d->ledbit >> e->code & 1) || ((d->led >> e->code & 1) == (e->value != 0)))
            return 0;
        d->led = e->value ? d->led | (1ULL << e->code) : d->led & ~(1ULL << e->code);
        return 1;
    }
    return 0;
}

/* Sends a packet: its events that change something, then SYN_REPORT.
 * Returns how many went out. */
static int send_packet(evdev *d, const kev *ev, int n)
{
    int sent = 0;
    uint64_t ns = 0;
    for (int i = 0; i < n; i++) {
        if (!dev_apply(d, &ev[i]))
            continue;
        dev_push(d, ev[i].type, ev[i].code, ev[i].value, ev[i].ns);
        ns = ev[i].ns;
        sent++;
    }
    if (sent)
        dev_push(d, LX_EV_SYN, LX_SYN_REPORT, 0, ns);
    return sent;
}

/* The gathered packet goes out: absolute positions, relative motion, then
 * buttons. */
static int flush(evdev *d)
{
    if (!d->npend)
        return 0;
    kev out[NPEND];
    int n = 0;
    static const uint16_t order[] = {LX_EV_ABS, LX_EV_REL, LX_EV_KEY};
    for (int k = 0; k < 3; k++)
        for (int i = 0; i < d->npend; i++)
            if (d->pend[i].type == order[k])
                out[n++] = d->pend[i];
    d->npend = 0;
    return send_packet(d, out, n);
}

static int pend_has(evdev *d, uint16_t type, uint16_t code)
{
    for (int i = 0; i < d->npend; i++)
        if (d->pend[i].type == type && d->pend[i].code == code)
            return i;
    return -1;
}

/* Adds a pointer event to the gathered packet; returns events sent. */
static int pend_add(evdev *d, uint16_t type, uint16_t code, int32_t value, uint64_t ns)
{
    int sent = 0;
    int i = pend_has(d, type, code);
    if (i >= 0) {
        if (type == LX_EV_REL) {
            d->pend[i].value += value;
            d->pend_ns = ns;
            return 0;
        }
        if (d->pend[i].value == value)
            return 0;   /* the same thing twice (ABS_X and ABS_MT_POSITION_X) */
        sent += flush(d);
    }
    if (d->npend == NPEND)
        sent += flush(d);
    d->pend[d->npend++] = (kev){ns, type, code, value};
    d->pend_ns = ns;
    return sent;
}

/* ---- what the display delivers ------------------------------------------------- */

static int key_event(int code, int value, uint64_t ns)
{
    kev e = {ns, LX_EV_KEY, (uint16_t)code, value};
    return send_packet(&g_dev[DEV_KBD], &e, 1);
}

/* US layout: the key for each ASCII character, and whether it needs Shift. */
static const uint8_t g_ascii_key[128] = {
    [' '] = 57, ['!'] = 2, ['"'] = 40, ['#'] = 4, ['$'] = 5, ['%'] = 6, ['&'] = 8, ['\''] = 40,
    ['('] = 10, [')'] = 11, ['*'] = 9, ['+'] = 13, [','] = 51, ['-'] = 12, ['.'] = 52, ['/'] = 53,
    ['0'] = 11, ['1'] = 2, ['2'] = 3, ['3'] = 4, ['4'] = 5, ['5'] = 6, ['6'] = 7, ['7'] = 8, ['8'] = 9, ['9'] = 10,
    [':'] = 39, [';'] = 39, ['<'] = 51, ['='] = 13, ['>'] = 52, ['?'] = 53, ['@'] = 3,
    ['A'] = 30, ['B'] = 48, ['C'] = 46, ['D'] = 32, ['E'] = 18, ['F'] = 33, ['G'] = 34, ['H'] = 35, ['I'] = 23,
    ['J'] = 36, ['K'] = 37, ['L'] = 38, ['M'] = 50, ['N'] = 49, ['O'] = 24, ['P'] = 25, ['Q'] = 16, ['R'] = 19,
    ['S'] = 31, ['T'] = 20, ['U'] = 22, ['V'] = 47, ['W'] = 17, ['X'] = 45, ['Y'] = 21, ['Z'] = 44,
    ['['] = 26, ['\\'] = 43, [']'] = 27, ['^'] = 7, ['_'] = 12, ['`'] = 41,
    ['a'] = 30, ['b'] = 48, ['c'] = 46, ['d'] = 32, ['e'] = 18, ['f'] = 33, ['g'] = 34, ['h'] = 35, ['i'] = 23,
    ['j'] = 36, ['k'] = 37, ['l'] = 38, ['m'] = 50, ['n'] = 49, ['o'] = 24, ['p'] = 25, ['q'] = 16, ['r'] = 19,
    ['s'] = 31, ['t'] = 20, ['u'] = 22, ['v'] = 47, ['w'] = 17, ['x'] = 45, ['y'] = 21, ['z'] = 44,
    ['{'] = 26, ['|'] = 43, ['}'] = 27, ['~'] = 41,
    ['\n'] = 28, ['\r'] = 28, ['\t'] = 15, ['\b'] = 14, [0x7f] = 14, [0x1b] = 1,
};
static const char g_ascii_shift[] = "!\"#$%&()*+:<>?@ABCDEFGHIJKLMNOPQRSTUVWXYZ^_{|}~";

#define KEY_LEFTCTRL 29
#define KEY_LEFTSHIFT 42

static int type_char(uint32_t cp, uint64_t ns)
{
    int sent = 0, mod = 0, key;
    if (cp >= 1 && cp <= 26 && !g_ascii_key[cp]) {
        mod = KEY_LEFTCTRL;                /* Ctrl+letter */
        key = g_ascii_key['a' + cp - 1];
    } else if (cp < 128 && g_ascii_key[cp]) {
        key = g_ascii_key[cp];
        if (cp >= 0x21 && strchr(g_ascii_shift, (int)cp))
            mod = KEY_LEFTSHIFT;
    } else {
        static int told;
        if (!told++)
            klog("input: the software keyboard's U+%04X has no key here (US layout); ignored", (unsigned)cp);
        return 0;
    }
    if (mod)
        sent += key_event(mod, 1, ns);
    sent += key_event(key, 1, ns);
    sent += key_event(key, 0, ns);
    if (mod)
        sent += key_event(mod, 0, ns);
    return sent;
}

static int is_kbd_key(int code)
{
    return (code > 0 && code < LX_BTN_MISC) || (code >= LX_KEY_OK && code < 0x200);
}

void evdev_display_event(const display_event *e, void *arg)
{
    (void)arg;
    uint64_t ns = k_now_ns();
    evdev *touch = &g_dev[DEV_TOUCH], *mouse = &g_dev[DEV_MOUSE];
    int sent = 0;
    ao_lock(&g_lock);
    switch (e->type) {
    case DISPLAY_EV_KEY:
        if (e->code == LX_BTN_TOUCH) {
            sent += pend_add(touch, LX_EV_KEY, LX_BTN_TOUCH, e->value != 0, ns);
            if (!e->value && pend_has(touch, LX_EV_ABS, LX_ABS_X) < 0 && pend_has(touch, LX_EV_ABS, LX_ABS_Y) < 0)
                sent += flush(touch);   /* a release, nothing moved: at once */
        } else if (e->code >= LX_BTN_LEFT && e->code <= LX_BTN_TASK) {
            sent += pend_add(mouse, LX_EV_KEY, (uint16_t)e->code, e->value != 0, ns);
            sent += flush(mouse);
        } else if (is_kbd_key(e->code)) {
            sent += key_event(e->code, e->value, ns);
        }
        break;
    case DISPLAY_EV_REL:
        if (e->code >= 0 && e->code <= LX_REL_MAX)
            sent += pend_add(mouse, LX_EV_REL, (uint16_t)e->code, e->value, ns);
        break;
    case DISPLAY_EV_ABS:
        switch (e->code) {
        case LX_ABS_MT_SLOT:
            g_mt_slot = e->value;
            break;
        case LX_ABS_X:
        case LX_ABS_Y:
        case LX_ABS_MT_POSITION_X:
        case LX_ABS_MT_POSITION_Y:
            if (e->code >= LX_ABS_MT_POSITION_X && g_mt_slot != 0)
                break;
            sent += pend_add(touch, LX_EV_ABS, (e->code == LX_ABS_X || e->code == LX_ABS_MT_POSITION_X) ? LX_ABS_X : LX_ABS_Y,
                             e->value, ns);
            if (pend_has(touch, LX_EV_ABS, LX_ABS_X) >= 0 && pend_has(touch, LX_EV_ABS, LX_ABS_Y) >= 0)
                sent += flush(touch);
            break;
        case LX_ABS_MT_TRACKING_ID:
            if (g_mt_slot == 0)
                sent += pend_add(touch, LX_EV_KEY, LX_BTN_TOUCH, e->value >= 0, ns);
            break;
        }
        break;
    case DISPLAY_EV_TEXT:
        sent += type_char((uint32_t)e->value, ns);
        break;
    }
    ao_unlock(&g_lock);
    if (sent)
        gfx_wake(1);
}

/* The ticker: a packet that stayed quiet for QUIET_NS goes out. Returns
 * how many events went out (the caller wakes the readers). */
int evdev_tick(uint64_t now)
{
    int sent = 0;
    ao_lock(&g_lock);
    for (int i = 0; i < NDEV; i++)
        if (g_dev[i].npend && now - g_dev[i].pend_ns >= QUIET_NS)
            sent += flush(&g_dev[i]);
    ao_unlock(&g_lock);
    return sent;
}

/* ---- force feedback (the gamepads) ------------------------------------------------
 * Linux's rules (input/ff-core.c, ff-memless.c): EVIOCSFF with id -1 takes
 * a free effect and says which (the id is written back), with an id it
 * changes one that this file uploaded (EINVAL for an id not in use, EACCES
 * for another file's), live if it plays; EVIOCRMFF erases one; a write of
 * EV_FF plays effect `code` `value` times (0 stops it), or sets FF_GAIN;
 * the effects a file uploaded go when it closes. Only FF_RUMBLE, which
 * hid-nintendo has too; SDL and the others use it. */

/* struct ff_effect (linux/input.h): 48 bytes on arm64, the union at 16. */
#define FFE_TYPE 0
#define FFE_ID 2
#define FFE_REPLAY_LENGTH 10
#define FFE_REPLAY_DELAY 12
#define FFE_STRONG 16
#define FFE_WEAK 18
#define FFE_SIZE 48

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static long ff_upload(evclient *c, uint64_t arg)
{
    evdev *d = c->dev;
    uint8_t e[FFE_SIZE];
    if (!d->nff)
        return -LX_EINVAL;
    if (copy_from_user(e, arg, sizeof(e)))
        return -LX_EFAULT;
    if (get16(e + FFE_TYPE) != LX_FF_RUMBLE)
        return -LX_EINVAL;
    int16_t id = (int16_t)get16(e + FFE_ID);
    ao_lock(&g_lock);
    if (id == -1) {
        for (int i = 0; i < d->nff && id < 0; i++)
            if (!d->ff[i].owner)
                id = (int16_t)i;
        if (id < 0) {
            ao_unlock(&g_lock);
            return -LX_ENOSPC;
        }
        d->ff[id] = (ffeffect){.owner = c};
    } else if (id < 0 || id >= d->nff || !d->ff[id].owner) {
        ao_unlock(&g_lock);
        return -LX_EINVAL;
    } else if (d->ff[id].owner != c) {
        ao_unlock(&g_lock);
        return -LX_EACCES;
    }
    ffeffect *x = &d->ff[id];
    x->strong = get16(e + FFE_STRONG);
    x->weak = get16(e + FFE_WEAK);
    x->length_ms = get16(e + FFE_REPLAY_LENGTH);
    x->delay_ms = get16(e + FFE_REPLAY_DELAY);
    ao_unlock(&g_lock);
    return copy_to_user(arg + FFE_ID, &id, 2) ? -LX_EFAULT : 0;
}

static long ff_erase(evclient *c, int id)
{
    evdev *d = c->dev;
    long r = 0;
    ao_lock(&g_lock);
    if (id < 0 || id >= d->nff || !d->ff[id].owner)
        r = -LX_EINVAL;
    else if (d->ff[id].owner != c)
        r = -LX_EACCES;
    else
        d->ff[id] = (ffeffect){0};
    ao_unlock(&g_lock);
    return r;
}

/* With g_lock held. */
static void ff_play(evdev *d, unsigned code, int32_t value, uint64_t ns)
{
    if (code == LX_FF_GAIN) {
        if (value >= 0 && value <= 0xffff)
            d->gain = (uint32_t)value;
        return;
    }
    if (code >= (unsigned)d->nff || !d->ff[code].owner)
        return;
    d->ff[code].count = value > 0 ? value : 0;
    d->ff[code].start_ns = ns;
}

/* With g_lock held: the effects of client c go (its last close). */
static void ff_flush(evdev *d, evclient *c)
{
    for (int i = 0; i < d->nff; i++)
        if (d->ff[i].owner == c)
            d->ff[i] = (ffeffect){0};
}

void evdev_pad_rumble(int slot, uint64_t now, unsigned *strong, unsigned *weak)
{
    uint32_t s = 0, w = 0;
    *strong = *weak = 0;
    if (slot < 0 || slot >= IN_MAX_PADS)
        return;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + slot];
    ao_lock(&g_lock);
    for (int i = 0; d->present && i < d->nff; i++) {
        ffeffect *x = &d->ff[i];
        if (!x->owner || x->count <= 0 || now < x->start_ns)
            continue;
        uint64_t ms = (now - x->start_ns) / 1000000ULL;
        int on;
        if (!x->length_ms) {
            on = ms >= x->delay_ms;   /* for ever, after its delay */
        } else {
            uint64_t period = (uint64_t)x->delay_ms + x->length_ms;
            if (ms / period >= (uint64_t)x->count) {
                x->count = 0;   /* played as many times as asked */
                continue;
            }
            on = ms % period >= x->delay_ms;
        }
        if (on) {
            s += (uint32_t)((uint64_t)x->strong * d->gain / 0xffff);
            w += (uint32_t)((uint64_t)x->weak * d->gain / 0xffff);
        }
    }
    ao_unlock(&g_lock);
    *strong = s > 0xffff ? 0xffff : s;
    *weak = w > 0xffff ? 0xffff : w;
}

/* ---- the file -------------------------------------------------------------------- */

static void to_user_event(const evclient *c, const kev *e, lx_input_event *out, int64_t rt_offset)
{
    uint64_t ns = e->ns;
    if (c->clock == LX_CLOCK_REALTIME)
        ns = (uint64_t)((int64_t)ns + rt_offset);
    out->tv_sec = (int64_t)(ns / 1000000000ULL);
    out->tv_usec = (int64_t)(ns % 1000000000ULL / 1000ULL);
    out->type = e->type;
    out->code = e->code;
    out->value = e->value;
}

static long ev_read(kfile *f, void *buf, size_t len)
{
    evclient *c = f->priv;
    if (len < sizeof(lx_input_event))
        return -LX_EINVAL;
    size_t want = len / sizeof(lx_input_event);
    if (want > 128)
        want = 128;
    lx_input_event out[128];
    for (;;) {
        int64_t rt_offset = (int64_t)(k_realtime_ns() - k_now_ns());
        size_t n = 0;
        ao_lock(&g_lock);
        int revoked = c->revoked;
        while (n < want && c->len) {
            to_user_event(c, &c->q[c->head], &out[n++], rt_offset);
            c->head = (c->head + 1) % EVQ;
            c->len--;
        }
        ao_unlock(&g_lock);
        if (revoked)
            return -LX_ENODEV;
        if (n) {
            size_t bytes = n * sizeof(lx_input_event);
            return copy_to_user((uint64_t)(uintptr_t)buf, out, bytes) ? -LX_EFAULT : (long)bytes;
        }
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (gfx_must_stop())
            return -LX_EINTR;
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;   /* (restarted after an SA_RESTART handler) */
        k_poll_sleep(200000000);
    }
}

/* Events written to the device: LEDs (Caps Lock and the rest) and the
 * SYN_REPORTs between them reach every reader; EV_FF plays a gamepad's
 * effects; the rest is accepted and dropped (no sound). */
static void ff_play(evdev *d, unsigned code, int32_t value, uint64_t ns);

static long ev_write(kfile *f, const void *buf, size_t len)
{
    evclient *c = f->priv;
    evdev *d = c->dev;
    if (len && len < sizeof(lx_input_event))
        return -LX_EINVAL;
    size_t n = len / sizeof(lx_input_event);
    const lx_input_event *in = buf;
    uint64_t ns = k_now_ns();
    int sent = 0;
    ao_lock(&g_lock);
    if (c->revoked || !d->present) {
        /* evdev_write: a revoked reader, or a controller that went (its
         * effects and LEDs are not this file's to set any more). */
        ao_unlock(&g_lock);
        return -LX_ENODEV;
    }
    for (size_t i = 0; i < n; i++) {
        lx_input_event e;
        memcpy(&e, &in[i], sizeof(e));
        kev k = {ns, e.type, e.code, e.value};
        if (e.type == LX_EV_LED && dev_apply(d, &k)) {
            dev_push(d, e.type, e.code, e.value, ns);
            sent++;
        } else if (e.type == LX_EV_SYN && e.code == LX_SYN_REPORT && sent) {
            dev_push(d, LX_EV_SYN, LX_SYN_REPORT, 0, ns);
        } else if (e.type == LX_EV_FF && d->nff) {
            ff_play(d, e.code, e.value, ns);   /* play, stop, FF_GAIN (the gamepads) */
        }
    }
    ao_unlock(&g_lock);
    if (sent)
        gfx_wake(0);
    return (long)(n * sizeof(lx_input_event));
}

static int ev_poll(kfile *f)
{
    evclient *c = f->priv;
    ao_lock(&g_lock);
    int r = c->revoked ? LX_POLLHUP | LX_POLLERR : LX_POLLOUT | LX_POLLWRNORM;
    if (c->len)
        r |= LX_POLLIN | LX_POLLRDNORM;
    ao_unlock(&g_lock);
    return r;
}

/* A string to a variable-length ioctl: Linux copies it with its NUL, cut
 * to the buffer, and returns the length copied. */
static long str_to_user(uint64_t arg, unsigned size, const char *s)
{
    if (!s)
        return -LX_ENOENT;
    size_t l = strlen(s) + 1;
    if (l > size)
        l = size;
    return copy_to_user(arg, s, l) ? -LX_EFAULT : (long)l;
}

/* A bitmap of max+1 bits, as whole longs, cut to the buffer. */
static long bits_to_user(uint64_t arg, unsigned size, const uint64_t *bits, unsigned max)
{
    size_t l = NWORDS(max + 1) * 8;
    if (l > size)
        l = size;
    return copy_to_user(arg, bits, l) ? -LX_EFAULT : (long)l;
}

static long ev_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    evclient *c = f->priv;
    evdev *d = c->dev;
    if (c->revoked && req != LX_EVIOCGVERSION)
        return -LX_ENODEV;
    switch (req) {
    case LX_EVIOCGVERSION: {
        int v = 0x010001;
        return copy_to_user(arg, &v, 4) ? -LX_EFAULT : 0;
    }
    case LX_EVIOCGID:
        return copy_to_user(arg, &d->id, sizeof(d->id)) ? -LX_EFAULT : 0;
    case LX_EVIOCGREP:
        if (!(d->evbit >> LX_EV_REP & 1))
            return -LX_ENOSYS;
        return copy_to_user(arg, d->rep, 8) ? -LX_EFAULT : 0;
    case LX_EVIOCSREP: {
        uint32_t r[2];
        if (!(d->evbit >> LX_EV_REP & 1))
            return -LX_ENOSYS;
        if (copy_from_user(r, arg, 8))
            return -LX_EFAULT;
        d->rep[0] = r[0];
        d->rep[1] = r[1];
        return 0;
    }
    case LX_EVIOCGKEYCODE:
    case LX_EVIOCSKEYCODE:
        return -LX_EINVAL;
    case LX_EVIOCGEFFECTS: {
        int n = d->nff;
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    case LX_EVIOCSFF:
        return ff_upload(c, arg);
    case LX_EVIOCRMFF:
        return ff_erase(c, (int)arg);
    case LX_EVIOCGRAB: {
        long r = 0;
        ao_lock(&g_lock);
        if (arg) {
            if (d->grab && d->grab != c)
                r = -LX_EBUSY;
            else
                d->grab = c;
        } else {
            if (d->grab != c)
                r = -LX_EINVAL;
            else
                d->grab = NULL;
        }
        ao_unlock(&g_lock);
        return r;
    }
    case LX_EVIOCREVOKE:
        if (arg)
            return -LX_EINVAL;
        ao_lock(&g_lock);
        c->revoked = 1;
        if (d->grab == c)
            d->grab = NULL;
        ao_unlock(&g_lock);
        gfx_wake(0);
        return 0;
    case LX_EVIOCSCLOCKID: {
        int clk;
        if (copy_from_user(&clk, arg, 4))
            return -LX_EFAULT;
        if (clk != LX_CLOCK_REALTIME && clk != LX_CLOCK_MONOTONIC && clk != LX_CLOCK_BOOTTIME)
            return -LX_EINVAL;
        ao_lock(&g_lock);
        if (c->clock != clk && c->len) {
            c->head = 0;   /* time stamps of two clocks never mix */
            c->len = 1;
            c->q[0] = (kev){k_now_ns(), LX_EV_SYN, LX_SYN_DROPPED, 0};
        }
        c->clock = clk;
        ao_unlock(&g_lock);
        return 0;
    }
    }
    if (LX_IOC_TYPE(req) != 'E')
        return -LX_ENOTTY;
    unsigned nr = LX_IOC_NR(req), size = LX_IOC_SIZE(req), dir = LX_IOC_DIR(req);
    if (dir == LX_IOC_WRITE && nr >= LX_EVIOC_SABS && nr <= LX_EVIOC_SABS + LX_ABS_MAX) {
        lx_input_absinfo a;
        unsigned axis = nr - LX_EVIOC_SABS;
        if (!(d->absbit >> axis & 1))
            return -LX_EINVAL;
        memcpy(&a, &d->abs[axis], sizeof(a));
        if (copy_from_user(&a, arg, size < sizeof(a) ? size : sizeof(a)))
            return -LX_EFAULT;
        ao_lock(&g_lock);
        d->abs[axis] = a;
        ao_unlock(&g_lock);
        return 0;
    }
    if (dir != LX_IOC_READ)
        return -LX_EINVAL;
    if (nr >= LX_EVIOC_GABS && nr <= LX_EVIOC_GABS + LX_ABS_MAX) {
        unsigned axis = nr - LX_EVIOC_GABS;
        if (!(d->absbit >> axis & 1))
            return -LX_EINVAL;
        lx_input_absinfo a;
        ao_lock(&g_lock);
        a = d->abs[axis];
        ao_unlock(&g_lock);
        return copy_to_user(arg, &a, size < sizeof(a) ? size : sizeof(a)) ? -LX_EFAULT : 0;
    }
    if (nr >= LX_EVIOC_BIT && nr <= LX_EVIOC_BIT + LX_EV_MAX) {
        unsigned type = nr - LX_EVIOC_BIT;
        uint64_t evbits = d->evbit;
        switch (type) {
        case 0: return bits_to_user(arg, size, &evbits, LX_EV_MAX);
        case LX_EV_KEY: return bits_to_user(arg, size, d->keybit, LX_KEY_MAX);
        case LX_EV_REL: return bits_to_user(arg, size, &d->relbit, LX_REL_MAX);
        case LX_EV_ABS: return bits_to_user(arg, size, &d->absbit, LX_ABS_MAX);
        case LX_EV_MSC: return bits_to_user(arg, size, &d->mscbit, LX_MSC_MAX);
        case LX_EV_LED: return bits_to_user(arg, size, &d->ledbit, LX_LED_MAX);
        case LX_EV_SND: return bits_to_user(arg, size, &d->sndbit, LX_SND_MAX);
        case LX_EV_FF: return bits_to_user(arg, size, d->ffbit, LX_FF_MAX);
        case LX_EV_SW: return bits_to_user(arg, size, &d->swbit, LX_SW_MAX);
        }
        return -LX_EINVAL;
    }
    uint64_t state[KEYWORDS];
    switch (nr) {
    case LX_EVIOC_NAME: return str_to_user(arg, size, d->name);
    case LX_EVIOC_PHYS: return str_to_user(arg, size, d->phys);
    case LX_EVIOC_UNIQ: return str_to_user(arg, size, NULL);
    case LX_EVIOC_PROP: return bits_to_user(arg, size, &d->propbit, LX_INPUT_PROP_MAX);
    case LX_EVIOC_KEY:
        ao_lock(&g_lock);
        memcpy(state, d->key, sizeof(state));
        ao_unlock(&g_lock);
        return bits_to_user(arg, size, state, LX_KEY_MAX);
    case LX_EVIOC_LED:
        ao_lock(&g_lock);
        state[0] = d->led;
        ao_unlock(&g_lock);
        return bits_to_user(arg, size, state, LX_LED_MAX);
    case LX_EVIOC_SND:
        state[0] = d->snd;
        return bits_to_user(arg, size, state, LX_SND_MAX);
    case LX_EVIOC_SW:
        state[0] = d->sw;
        return bits_to_user(arg, size, state, LX_SW_MAX);
    case LX_EVIOC_MTSLOTS:
        return -LX_EINVAL;
    }
    return -LX_EINVAL;
}

static void ev_close(kfile *f)
{
    evclient *c = f->priv;
    evdev *d = c->dev;
    ao_lock(&g_lock);
    for (evclient **p = &d->clients; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    if (d->grab == c)
        d->grab = NULL;
    d->nclients--;
    ff_flush(d, c);
    ao_unlock(&g_lock);
    free(c);
}

static const fops ev_fops = {
    .read = ev_read,
    .write = ev_write,
    .ioctl = ev_ioctl,
    .poll = ev_poll,
    .close = ev_close,
};

static int ev_open(kfile *f, int i)
{
    evclient *c = calloc(1, sizeof(*c));
    if (!c)
        return -LX_ENOMEM;
    c->dev = &g_dev[i];
    c->clock = LX_CLOCK_REALTIME;
    ao_lock(&g_lock);
    if (!g_dev[i].present) {
        /* A gamepad slot with no controller: Linux would have no node. */
        ao_unlock(&g_lock);
        free(c);
        return -LX_ENODEV;
    }
    c->next = g_dev[i].clients;
    g_dev[i].clients = c;
    g_dev[i].nclients++;
    ao_unlock(&g_lock);
    f->ops = &ev_fops;
    f->priv = c;
    gfx_start_ticker();
    return 0;
}

static int ev_open0(kfile *f) { return ev_open(f, 0); }
static int ev_open1(kfile *f) { return ev_open(f, 1); }
static int ev_open2(kfile *f) { return ev_open(f, 2); }
#define PAD_OPEN(n) static int ev_open_pad##n(kfile *f) { return ev_open(f, IN_FIRST_PAD_EVENT + n); }
PAD_OPEN(0) PAD_OPEN(1) PAD_OPEN(2) PAD_OPEN(3) PAD_OPEN(4) PAD_OPEN(5) PAD_OPEN(6) PAD_OPEN(7)
_Static_assert(IN_MAX_PADS == 8, "one ev_open_pad and js_open per slot");

/* ---- the gamepads (input.c fills them in) ------------------------------------------ */

/* As hid-nintendo names and numbers them (vendor 0x057e). */
static const struct {
    const char *name;
    uint16_t product;
} g_pad_ids[] = {
    [IN_KIND_HANDHELD] = {"Nintendo Switch Joy-Cons (handheld)", 0x2008},
    [IN_KIND_JOYDUAL] = {"Nintendo Switch Combined Joy-Cons", 0x2008},
    [IN_KIND_PRO] = {"Nintendo Switch Pro Controller", 0x2009},
    [IN_KIND_JOYLEFT] = {"Nintendo Switch Left Joy-Con", 0x2006},
    [IN_KIND_JOYRIGHT] = {"Nintendo Switch Right Joy-Con", 0x2007},
    [IN_KIND_GC] = {"Nintendo GameCube Controller", 0x2073},
    [IN_KIND_OTHER] = {"Nintendo Switch Controller", 0x2000},
};

const char *in_kind_name(int kind)
{
    static const char *const names[] = {
        [IN_KIND_HANDHELD] = "Joy-Cons (handheld)", [IN_KIND_JOYDUAL] = "Joy-Con pair",
        [IN_KIND_PRO] = "Pro Controller",           [IN_KIND_JOYLEFT] = "Joy-Con (L)",
        [IN_KIND_JOYRIGHT] = "Joy-Con (R)",         [IN_KIND_GC] = "GameCube controller",
        [IN_KIND_OTHER] = "controller",
    };
    return kind > 0 && kind <= IN_KIND_OTHER ? names[kind] : "nothing";
}

/* The buttons, by position as the kernel's gamepad spec has them: B is the
 * bottom one (BTN_SOUTH), A the right (BTN_EAST), as in hid-nintendo. */
static const struct {
    uint64_t bit;
    uint16_t code;
} g_pad_keys[] = {
    {IN_PAD_B, LX_BTN_SOUTH},      {IN_PAD_A, LX_BTN_EAST},       {IN_PAD_X, LX_BTN_NORTH},
    {IN_PAD_Y, LX_BTN_WEST},       {IN_PAD_L, LX_BTN_TL},         {IN_PAD_R, LX_BTN_TR},
    {IN_PAD_ZL, LX_BTN_TL2},       {IN_PAD_ZR, LX_BTN_TR2},       {IN_PAD_MINUS, LX_BTN_SELECT},
    {IN_PAD_PLUS, LX_BTN_START},   {IN_PAD_STICKL, LX_BTN_THUMBL}, {IN_PAD_STICKR, LX_BTN_THUMBR},
    /* One Joy-Con held sideways: its SL and SR are the shoulders. */
    {IN_PAD_LEFT_SL, LX_BTN_TL},   {IN_PAD_RIGHT_SL, LX_BTN_TL},  {IN_PAD_LEFT_SR, LX_BTN_TR},
    {IN_PAD_RIGHT_SR, LX_BTN_TR},
};

static int single_joycon(int kind) { return kind == IN_KIND_JOYLEFT || kind == IN_KIND_JOYRIGHT; }

/* joydev's default correction for an axis (joydev_connect). */
static void js_corr_default(lx_js_corr *c, const lx_input_absinfo *a)
{
    memset(c, 0, sizeof(*c));
    c->type = LX_JS_CORR_BROKEN;
    c->prec = (int16_t)a->fuzz;
    c->coef[0] = (a->maximum + a->minimum) / 2 - a->flat;
    c->coef[1] = (a->maximum + a->minimum) / 2 + a->flat;
    int t = (a->maximum - a->minimum) / 2 - 2 * a->flat;
    if (t) {
        c->coef[2] = (1 << 29) / t;
        c->coef[3] = (1 << 29) / t;
    }
}

/* joydev_correct. */
static int js_correct(int value, const lx_js_corr *c)
{
    switch (c->type) {
    case LX_JS_CORR_NONE:
        break;
    case LX_JS_CORR_BROKEN:
        value = value > c->coef[0] ? (value < c->coef[1] ? 0 : (int)(((int64_t)c->coef[3] * (value - c->coef[1])) >> 14))
                                   : (int)(((int64_t)c->coef[2] * (value - c->coef[0])) >> 14);
        break;
    default:
        return 0;
    }
    return value < -32767 ? -32767 : value > 32767 ? 32767 : value;
}

/* The js numbering (joydev_connect): buttons from BTN_JOYSTICK up to
 * KEY_MAX, then BTN_MISC up to BTN_JOYSTICK; axes in ABS order. With
 * g_lock held. */
static void js_build(struct joydev *j, const evdev *d)
{
    j->nabs = j->nkey = 0;
    memset(j->absmap, 0, sizeof(j->absmap));
    memset(j->keymap, 0, sizeof(j->keymap));
    for (unsigned a = 0; a <= LX_ABS_MAX; a++)
        if (d->absbit >> a & 1) {
            j->absmap[a] = (uint8_t)j->nabs;
            j->abspam[j->nabs] = (uint8_t)a;
            js_corr_default(&j->corr[j->nabs], &d->abs[a]);
            j->abs[j->nabs] = (int16_t)js_correct(d->abs[a].value, &j->corr[j->nabs]);
            j->nabs++;
        }
    const unsigned joystick = 0x120 - LX_BTN_MISC;   /* BTN_JOYSTICK */
    for (unsigned k = joystick; k < NJSKEY; k++)
        if (get_bit(d->keybit, k + LX_BTN_MISC)) {
            j->keymap[k] = (uint16_t)j->nkey;
            j->keypam[j->nkey++] = (uint16_t)(k + LX_BTN_MISC);
        }
    for (unsigned k = 0; k < joystick; k++)
        if (get_bit(d->keybit, k + LX_BTN_MISC)) {
            j->keymap[k] = (uint16_t)j->nkey;
            j->keypam[j->nkey++] = (uint16_t)(k + LX_BTN_MISC);
        }
}

static void js_push(struct joydev *j, uint8_t type, uint8_t number, int16_t value, uint64_t ns)
{
    lx_js_event e = {(uint32_t)(ns / 1000000ULL), value, type, number};
    for (jsclient *c = j->clients; c; c = c->next) {
        if (c->revoked)
            continue;
        if (c->len == JSQ) {   /* joydev drops the oldest */
            c->head = (c->head + 1) % JSQ;
            c->len--;
        }
        c->q[(c->head + c->len) % JSQ] = e;
        c->len++;
    }
}

/* An event of gamepad d that changed its state, for its js node. With
 * g_lock held. */
static void js_event(evdev *d, const kev *e)
{
    struct joydev *j = d->js;
    if (!j)
        return;
    if (e->type == LX_EV_KEY && e->code >= LX_BTN_MISC && e->code <= LX_KEY_MAX) {
        js_push(j, LX_JS_EVENT_BUTTON, (uint8_t)j->keymap[e->code - LX_BTN_MISC], (int16_t)(e->value != 0), e->ns);
    } else if (e->type == LX_EV_ABS && e->code <= LX_ABS_MAX) {
        int n = j->absmap[e->code];
        int v = js_correct(e->value, &j->corr[n]);
        if (v == j->abs[n])
            return;
        j->abs[n] = (int16_t)v;
        js_push(j, LX_JS_EVENT_AXIS, (uint8_t)n, (int16_t)v, e->ns);
    }
}

static void pad_axis(evdev *d, unsigned axis, int min, int max, int fuzz, int flat)
{
    d->absbit |= 1ULL << axis;
    d->abs[axis] = (lx_input_absinfo){0, min, max, fuzz, flat, 0};
}

void evdev_pad_attach(int slot, int kind)
{
    if (slot < 0 || slot >= IN_MAX_PADS || kind <= IN_KIND_NONE || kind > IN_KIND_OTHER)
        return;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + slot];
    ao_lock(&g_lock);
    memset(d->keybit, 0, sizeof(d->keybit));
    memset(d->key, 0, sizeof(d->key));
    memset(d->abs, 0, sizeof(d->abs));
    memset(d->ff, 0, sizeof(d->ff));
    d->absbit = 0;
    snprintf(d->name_buf, sizeof(d->name_buf), "%s", g_pad_ids[kind].name);
    snprintf(d->phys_buf, sizeof(d->phys_buf), "ubuntu-ounce/pad%d", slot);
    d->name = d->name_buf;
    d->phys = d->phys_buf;
    d->id = (lx_input_id){LX_BUS_HOST, 0x057e, g_pad_ids[kind].product, 1};
    d->evbit = 1ULL << LX_EV_SYN | 1ULL << LX_EV_KEY | 1ULL << LX_EV_ABS | 1ULL << LX_EV_FF;
    for (size_t i = 0; i < sizeof(g_pad_keys) / sizeof(g_pad_keys[0]); i++)
        if (g_pad_keys[i].bit < IN_PAD_LEFT_SL || single_joycon(kind))   /* SL and SR: one Joy-Con's */
            set_bit(d->keybit, g_pad_keys[i].code);
    /* hid-nintendo's ranges: the sticks' full travel, with its fuzz and flat. */
    pad_axis(d, LX_ABS_X, -32767, 32767, 250, 500);
    pad_axis(d, LX_ABS_Y, -32767, 32767, 250, 500);
    if (!single_joycon(kind)) {
        pad_axis(d, LX_ABS_RX, -32767, 32767, 250, 500);
        pad_axis(d, LX_ABS_RY, -32767, 32767, 250, 500);
    }
    pad_axis(d, LX_ABS_HAT0X, -1, 1, 0, 0);
    pad_axis(d, LX_ABS_HAT0Y, -1, 1, 0, 0);
    d->ffbit[0] = d->ffbit[1] = 0;
    set_bit(d->ffbit, LX_FF_RUMBLE);
    set_bit(d->ffbit, LX_FF_GAIN);
    d->nff = FF_EFFECTS;
    d->gain = 0xffff;
    d->js = &g_js[slot];
    js_build(d->js, d);
    d->present = 1;
    ao_unlock(&g_lock);
}

void evdev_pad_detach(int slot)
{
    if (slot < 0 || slot >= IN_MAX_PADS)
        return;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + slot];
    ao_lock(&g_lock);
    d->present = 0;
    /* Its readers see ENODEV from now on, as after Linux's unplug. */
    for (evclient *c = d->clients; c; c = c->next)
        c->revoked = 1;
    d->grab = NULL;
    for (jsclient *c = g_js[slot].clients; c; c = c->next)
        c->revoked = 1;
    memset(d->ff, 0, sizeof(d->ff));
    memset(d->key, 0, sizeof(d->key));
    ao_unlock(&g_lock);
    gfx_wake(1);
}

int evdev_pad_open(int slot)
{
    if (slot < 0 || slot >= IN_MAX_PADS)
        return 0;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + slot];
    int n = 0;
    ao_lock(&g_lock);
    for (evclient *c = d->clients; c; c = c->next)
        n += !c->revoked;
    for (jsclient *c = g_js[slot].clients; c; c = c->next)
        n += !c->revoked;
    ao_unlock(&g_lock);
    return n > 0;
}

void evdev_pad_state(int slot, uint64_t buttons, int lx, int ly, int rx, int ry)
{
    if (slot < 0 || slot >= IN_MAX_PADS)
        return;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + slot];
    uint64_t ns = k_now_ns();
    kev ev[NPADKEY + 6];
    int n = 0;
    int sent = 0;
    ao_lock(&g_lock);
    if (!d->present) {
        ao_unlock(&g_lock);
        return;
    }
    /* A key that two bits share (L and a sideways Joy-Con's SL) is down
     * while either is; SL and SR count for one Joy-Con alone (the gamepad
     * without a right stick), not for a pair's rails. */
    int single = !(d->absbit >> LX_ABS_RX & 1);
    uint64_t want[KEYWORDS] = {0};
    for (size_t i = 0; i < sizeof(g_pad_keys) / sizeof(g_pad_keys[0]); i++)
        if ((buttons & g_pad_keys[i].bit) && (g_pad_keys[i].bit < IN_PAD_LEFT_SL || single))
            set_bit(want, g_pad_keys[i].code);
    for (size_t i = 0; i < sizeof(g_pad_keys) / sizeof(g_pad_keys[0]) && n < NPADKEY; i++) {
        uint16_t code = g_pad_keys[i].code;
        int seen = 0;
        for (int k = 0; k < n; k++)
            seen |= ev[k].code == code;
        if (!seen && get_bit(d->keybit, code))
            ev[n++] = (kev){ns, LX_EV_KEY, code, get_bit(want, code)};
    }
    /* Linux's axes grow down and to the right: hid's y is up. */
    int hx = !!(buttons & IN_PAD_RIGHT) - !!(buttons & IN_PAD_LEFT);
    int hy = !!(buttons & IN_PAD_DOWN) - !!(buttons & IN_PAD_UP);
    int sx = lx, sy = ly;
    if (!(d->absbit >> LX_ABS_RX & 1) && (rx || ry))
        sx = rx, sy = ry;   /* one right Joy-Con: its stick is the only one */
    ev[n++] = (kev){ns, LX_EV_ABS, LX_ABS_X, sx};
    ev[n++] = (kev){ns, LX_EV_ABS, LX_ABS_Y, -sy};
    if (d->absbit >> LX_ABS_RX & 1) {
        ev[n++] = (kev){ns, LX_EV_ABS, LX_ABS_RX, rx};
        ev[n++] = (kev){ns, LX_EV_ABS, LX_ABS_RY, -ry};
    }
    ev[n++] = (kev){ns, LX_EV_ABS, LX_ABS_HAT0X, hx};
    ev[n++] = (kev){ns, LX_EV_ABS, LX_ABS_HAT0Y, hy};
    for (int i = 0; i < n; i++) {
        if (ev[i].type == LX_EV_ABS) {
            int v = ev[i].value;
            lx_input_absinfo *a = &d->abs[ev[i].code];
            ev[i].value = v < a->minimum ? a->minimum : v > a->maximum ? a->maximum : v;
        }
        if (!dev_apply(d, &ev[i]))
            continue;
        dev_push(d, ev[i].type, ev[i].code, ev[i].value, ns);
        js_event(d, &ev[i]);
        sent++;
    }
    if (sent)
        dev_push(d, LX_EV_SYN, LX_SYN_REPORT, 0, ns);
    ao_unlock(&g_lock);
    if (sent)
        gfx_wake(1);
}

void evdev_kbd_rep(int *delay_ms, int *period_ms)
{
    ao_lock(&g_lock);
    *delay_ms = (int)g_dev[DEV_KBD].rep[LX_REP_DELAY];
    *period_ms = (int)g_dev[DEV_KBD].rep[LX_REP_PERIOD];
    ao_unlock(&g_lock);
}

unsigned evdev_kbd_leds(void)
{
    ao_lock(&g_lock);
    unsigned l = (unsigned)g_dev[DEV_KBD].led;
    ao_unlock(&g_lock);
    return l & 7;
}

int evdev_describe(int i, evdev_info *out)
{
    if (i < 0 || i >= NDEV)
        return 0;
    evdev *d = &g_dev[i];
    ao_lock(&g_lock);
    int there = d->present;
    if (there) {
        out->name = d->name;
        out->phys = d->phys;
        out->bustype = d->id.bustype;
        out->vendor = d->id.vendor;
        out->product = d->id.product;
        out->version = d->id.version;
        out->prop = d->propbit;
        out->ev = d->evbit;
        out->rel = d->relbit;
        out->abs = d->absbit;
        out->msc = d->mscbit;
        out->led = d->ledbit;
        out->snd = d->sndbit;
        out->sw = d->swbit;
        out->key = d->keybit;   /* fixed while it is there */
        out->ff = d->ffbit;
        out->event = i;
        out->js = d->js ? i - IN_FIRST_PAD_EVENT : -1;
        out->kbd = i == DEV_KBD;
    }
    ao_unlock(&g_lock);
    return there;
}

/* ---- the js nodes (joydev) -------------------------------------------------------- */

/* With g_lock held: the next INIT event of a newly opened reader (joydev's
 * startup: each button's state, then each axis's value). */
static int js_startup(jsclient *c, lx_js_event *e)
{
    struct joydev *j = c->js;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + (j - g_js)];
    if (c->startup >= j->nkey + j->nabs)
        return 0;
    e->time = (uint32_t)(k_now_ns() / 1000000ULL);
    if (c->startup < j->nkey) {
        e->type = LX_JS_EVENT_BUTTON | LX_JS_EVENT_INIT;
        e->number = (uint8_t)c->startup;
        e->value = (int16_t)get_bit(d->key, j->keypam[c->startup]);
    } else {
        e->type = LX_JS_EVENT_AXIS | LX_JS_EVENT_INIT;
        e->number = (uint8_t)(c->startup - j->nkey);
        e->value = j->abs[e->number];
    }
    c->startup++;
    return 1;
}

static long js_read(kfile *f, void *buf, size_t len)
{
    jsclient *c = f->priv;
    if (len < sizeof(lx_js_event))
        return -LX_EINVAL;   /* (the old JS_DATA_TYPE reads are not kept) */
    size_t want = len / sizeof(lx_js_event);
    if (want > 64)
        want = 64;
    lx_js_event out[64];
    for (;;) {
        size_t n = 0;
        ao_lock(&g_lock);
        int revoked = c->revoked;
        while (n < want && js_startup(c, &out[n]))
            n++;
        while (n < want && c->len) {
            out[n++] = c->q[c->head];
            c->head = (c->head + 1) % JSQ;
            c->len--;
        }
        ao_unlock(&g_lock);
        if (revoked)
            return -LX_ENODEV;
        if (n) {
            size_t bytes = n * sizeof(lx_js_event);
            return copy_to_user((uint64_t)(uintptr_t)buf, out, bytes) ? -LX_EFAULT : (long)bytes;
        }
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (gfx_must_stop())
            return -LX_EINTR;
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;   /* (restarted after an SA_RESTART handler, as ev_read) */
        k_poll_sleep(200000000);
    }
}

static int js_poll(kfile *f)
{
    jsclient *c = f->priv;
    ao_lock(&g_lock);
    struct joydev *j = c->js;
    int r = c->revoked ? LX_POLLHUP | LX_POLLERR : 0;
    if (c->len || c->startup < j->nkey + j->nabs)
        r |= LX_POLLIN | LX_POLLRDNORM;
    ao_unlock(&g_lock);
    return r;
}

static long js_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    jsclient *c = f->priv;
    struct joydev *j = c->js;
    evdev *d = &g_dev[IN_FIRST_PAD_EVENT + (j - g_js)];
    if (c->revoked)
        return -LX_ENODEV;
    switch (req) {
    case LX_JSIOCGVERSION: {
        uint32_t v = 0x020100;   /* JS_VERSION */
        return copy_to_user(arg, &v, 4) ? -LX_EFAULT : 0;
    }
    case LX_JSIOCGAXES: {
        uint8_t n = (uint8_t)j->nabs;
        return copy_to_user(arg, &n, 1) ? -LX_EFAULT : 0;
    }
    case LX_JSIOCGBUTTONS: {
        uint8_t n = (uint8_t)j->nkey;
        return copy_to_user(arg, &n, 1) ? -LX_EFAULT : 0;
    }
    case LX_JSIOCSCORR: {
        lx_js_corr corr[LX_ABS_MAX + 1];
        size_t sz = sizeof(lx_js_corr) * (size_t)j->nabs;
        if (copy_from_user(corr, arg, sz))
            return -LX_EFAULT;
        ao_lock(&g_lock);
        for (int i = 0; i < j->nabs; i++) {
            j->corr[i] = corr[i];
            j->abs[i] = (int16_t)js_correct(d->abs[j->abspam[i]].value, &j->corr[i]);
        }
        ao_unlock(&g_lock);
        return 0;
    }
    case LX_JSIOCGCORR: {
        lx_js_corr corr[LX_ABS_MAX + 1];
        ao_lock(&g_lock);
        memcpy(corr, j->corr, sizeof(lx_js_corr) * (size_t)j->nabs);
        ao_unlock(&g_lock);
        return copy_to_user(arg, corr, sizeof(lx_js_corr) * (size_t)j->nabs) ? -LX_EFAULT : 0;
    }
    }
    if (LX_IOC_TYPE(req) != 'j')
        return -LX_ENOTTY;
    unsigned nr = LX_IOC_NR(req), size = LX_IOC_SIZE(req), dir = LX_IOC_DIR(req);
    if (dir == LX_IOC_READ && nr == LX_JSIOC_NAME)
        return str_to_user(arg, size, d->name);
    if (dir == LX_IOC_READ && nr == LX_JSIOC_GAXMAP) {
        size_t l = size < sizeof(j->abspam) ? size : sizeof(j->abspam);
        return copy_to_user(arg, j->abspam, l) ? -LX_EFAULT : (long)l;
    }
    if (dir == LX_IOC_READ && nr == LX_JSIOC_GBTNMAP) {
        size_t l = size < sizeof(j->keypam) ? size : sizeof(j->keypam);
        return copy_to_user(arg, j->keypam, l) ? -LX_EFAULT : (long)l;
    }
    if (dir == LX_IOC_WRITE && nr == LX_JSIOC_SAXMAP) {
        uint8_t m[LX_ABS_MAX + 1];
        size_t l = size < sizeof(m) ? size : sizeof(m);
        if (copy_from_user(m, arg, l))
            return -LX_EFAULT;
        for (int i = 0; i < j->nabs && i < (int)l; i++)
            if (m[i] > LX_ABS_MAX)
                return -LX_EINVAL;
        ao_lock(&g_lock);
        for (int i = 0; i < j->nabs && i < (int)l; i++) {
            j->abspam[i] = m[i];
            j->absmap[m[i]] = (uint8_t)i;
        }
        ao_unlock(&g_lock);
        return 0;
    }
    if (dir == LX_IOC_WRITE && nr == LX_JSIOC_SBTNMAP) {
        uint16_t m[NJSKEY];
        size_t l = size < sizeof(m) ? size : sizeof(m);
        if (copy_from_user(m, arg, l))
            return -LX_EFAULT;
        for (int i = 0; i < j->nkey && i < (int)(l / 2); i++)
            if (m[i] > LX_KEY_MAX || m[i] < LX_BTN_MISC)
                return -LX_EINVAL;
        ao_lock(&g_lock);
        for (int i = 0; i < j->nkey && i < (int)(l / 2); i++) {
            j->keypam[i] = m[i];
            j->keymap[m[i] - LX_BTN_MISC] = (uint16_t)i;
        }
        ao_unlock(&g_lock);
        return 0;
    }
    return -LX_EINVAL;
}

static void js_close(kfile *f)
{
    jsclient *c = f->priv;
    struct joydev *j = c->js;
    ao_lock(&g_lock);
    for (jsclient **p = &j->clients; *p; p = &(*p)->next)
        if (*p == c) {
            *p = c->next;
            break;
        }
    j->nclients--;
    ao_unlock(&g_lock);
    free(c);
}

static const fops js_fops = {
    .read = js_read,
    .ioctl = js_ioctl,
    .poll = js_poll,
    .close = js_close,
};

static int js_open(kfile *f, int slot)
{
    jsclient *c = calloc(1, sizeof(*c));
    if (!c)
        return -LX_ENOMEM;
    c->js = &g_js[slot];
    ao_lock(&g_lock);
    if (!g_dev[IN_FIRST_PAD_EVENT + slot].present) {
        ao_unlock(&g_lock);
        free(c);
        return -LX_ENODEV;
    }
    c->next = g_js[slot].clients;
    g_js[slot].clients = c;
    g_js[slot].nclients++;
    ao_unlock(&g_lock);
    f->ops = &js_fops;
    f->priv = c;
    gfx_start_ticker();
    return 0;
}

#define JS_OPEN(n) static int js_open##n(kfile *f) { return js_open(f, n); }
JS_OPEN(0) JS_OPEN(1) JS_OPEN(2) JS_OPEN(3) JS_OPEN(4) JS_OPEN(5) JS_OPEN(6) JS_OPEN(7)

/* ---- the devices ------------------------------------------------------------------ */

static void absaxis(evdev *d, unsigned axis, int max, int res)
{
    d->absbit |= 1ULL << axis;
    d->abs[axis] = (lx_input_absinfo){0, 0, max, 0, 0, res};
}

void evdev_boot(void)
{
    ao_lock_init(&g_lock);
    int sw = 1920, sh = 1080;
    display_size(&sw, &sh);
    if (sw <= 0 || sh <= 0)
        sw = 1920, sh = 1080;

    evdev *k = &g_dev[DEV_KBD];
    k->name = "ubuntu-ounce keyboard";
    k->phys = "ubuntu-ounce/input0";
    k->id = (lx_input_id){LX_BUS_HOST, 0, 1, 1};
    k->evbit = 1ULL << LX_EV_SYN | 1ULL << LX_EV_KEY | 1ULL << LX_EV_LED | 1ULL << LX_EV_REP;
    for (int c = 1; c < 0x100; c++)
        set_bit(k->keybit, (unsigned)c);
    for (int c = LX_KEY_OK; c < 0x200; c++)
        set_bit(k->keybit, (unsigned)c);
    k->ledbit = 1ULL << LX_LED_NUML | 1ULL << LX_LED_CAPSL | 1ULL << LX_LED_SCROLLL;
    k->rep[LX_REP_DELAY] = 250;
    k->rep[LX_REP_PERIOD] = 33;

    evdev *t = &g_dev[DEV_TOUCH];
    t->name = "ubuntu-ounce touchscreen";
    t->phys = "ubuntu-ounce/input1";
    t->id = (lx_input_id){LX_BUS_HOST, 0, 2, 1};
    t->evbit = 1ULL << LX_EV_SYN | 1ULL << LX_EV_KEY | 1ULL << LX_EV_ABS;
    set_bit(t->keybit, LX_BTN_TOUCH);
    /* Screen pixels; about 11 of them to the millimetre in the hand. */
    absaxis(t, LX_ABS_X, sw - 1, (sw + 87) / 175);
    absaxis(t, LX_ABS_Y, sh - 1, (sw + 87) / 175);
    t->propbit = 1ULL << LX_INPUT_PROP_DIRECT;

    evdev *m = &g_dev[DEV_MOUSE];
    m->name = "ubuntu-ounce mouse";
    m->phys = "ubuntu-ounce/input2";
    m->id = (lx_input_id){LX_BUS_HOST, 0, 3, 1};
    m->evbit = 1ULL << LX_EV_SYN | 1ULL << LX_EV_KEY | 1ULL << LX_EV_REL;
    for (int b = LX_BTN_LEFT; b <= LX_BTN_EXTRA; b++)
        set_bit(m->keybit, (unsigned)b);
    m->relbit = 1ULL << LX_REL_X | 1ULL << LX_REL_Y | 1ULL << LX_REL_WHEEL | 1ULL << LX_REL_HWHEEL;

    k->present = t->present = m->present = 1;

    /* The gamepad slots (input.c attaches the controllers): event3-10 and
     * js0-7, each saying ENODEV while no controller is there. */
    static int (*const opens[NDEV])(kfile *) = {ev_open0,     ev_open1,     ev_open2,     ev_open_pad0,
                                                ev_open_pad1, ev_open_pad2, ev_open_pad3, ev_open_pad4,
                                                ev_open_pad5, ev_open_pad6, ev_open_pad7};
    static int (*const js_opens[IN_MAX_PADS])(kfile *) = {js_open0, js_open1, js_open2, js_open3,
                                                          js_open4, js_open5, js_open6, js_open7};
    for (int i = 0; i < NDEV; i++) {
        char path[32];
        snprintf(path, sizeof(path), "input/event%d", i);
        if (synth_register_dev(path, 0666, opens[i], 13, 64 + (unsigned)i))
            klog("gfx: /dev/%s exists already", path);
    }
    for (int i = 0; i < IN_MAX_PADS; i++) {
        char path[32];
        snprintf(path, sizeof(path), "input/js%d", i);
        if (synth_register_dev(path, 0666, js_opens[i], 13, (unsigned)i))
            klog("gfx: /dev/%s exists already", path);
    }
    display_subscribe(GFX_VT, evdev_display_event, NULL);
    evdev_sys_boot();
}
