/* SPDX-License-Identifier: MIT
 *
 * The graphics devices' own interface (gfx.c, fbdev.c, evdev.c, vtdev.c,
 * gfx_host.c): Linux's framebuffer, input-event and virtual-terminal ABIs
 * as the guest sees them, and what the four files share.
 *
 *   /dev/fb0            fbdev.c   one buffer of the loader's memory, shown
 *                                 as virtual terminal 7 (display.h)
 *   /dev/input/event0-2 evdev.c   keyboard, touchscreen, mouse: what the
 *                                 display delivers while VT 7 is active
 *   /dev/tty0, tty1-7   vtdev.c   the VT and KD ioctls (Xorg's VT handling)
 *
 * Locking: system calls hold k_lock as usual. The display's thread never
 * takes k_lock (it would wait for whatever system call runs): input goes
 * through evdev.c's own lock, and the pollers are woken by whoever can
 * take k_lock (the display's thread if it is free, else gfx.c's ticker).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "display.h"
#include "kernel.h"

#define GFX_VT 7            /* the framebuffer's virtual terminal */
#define GFX_TICK_NS 8000000 /* the ticker: input flushing, frame marking */

/* ---- ioctl numbers ------------------------------------------------------- */
#define LX_IOC(dir, type, nr, size) \
    (((unsigned long)(dir) << 30) | ((unsigned long)(size) << 16) | ((unsigned long)(type) << 8) | (unsigned long)(nr))
#define LX_IOC_NONE 0u
#define LX_IOC_WRITE 1u
#define LX_IOC_READ 2u
#define LX_IOC_NR(r) ((unsigned)((r) & 0xff))
#define LX_IOC_TYPE(r) ((unsigned)(((r) >> 8) & 0xff))
#define LX_IOC_SIZE(r) ((unsigned)(((r) >> 16) & 0x3fff))
#define LX_IOC_DIR(r) ((unsigned)(((r) >> 30) & 3))

/* ---- linux/fb.h ---------------------------------------------------------- */
#define LX_FBIOGET_VSCREENINFO 0x4600
#define LX_FBIOPUT_VSCREENINFO 0x4601
#define LX_FBIOGET_FSCREENINFO 0x4602
#define LX_FBIOGETCMAP 0x4604
#define LX_FBIOPUTCMAP 0x4605
#define LX_FBIOPAN_DISPLAY 0x4606
#define LX_FBIOGET_CON2FBMAP 0x460f
#define LX_FBIOPUT_CON2FBMAP 0x4610
#define LX_FBIOBLANK 0x4611
#define LX_FBIOGET_VBLANK LX_IOC(LX_IOC_READ, 'F', 0x12, 32)
#define LX_FBIO_WAITFORVSYNC LX_IOC(LX_IOC_WRITE, 'F', 0x20, 4)

#define LX_FB_TYPE_PACKED_PIXELS 0
#define LX_FB_VISUAL_TRUECOLOR 2
#define LX_FB_ACTIVATE_NOW 0
#define LX_FB_ACTIVATE_NXTOPEN 1
#define LX_FB_ACTIVATE_TEST 2
#define LX_FB_ACTIVATE_MASK 15
#define LX_FB_VBLANK_HAVE_COUNT 0x010
#define LX_FB_VMODE_NONINTERLACED 0

typedef struct {
    uint32_t offset, length, msb_right;
} lx_fb_bitfield;

typedef struct {
    uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset;
    uint32_t bits_per_pixel, grayscale;
    lx_fb_bitfield red, green, blue, transp;
    uint32_t nonstd, activate, height, width, accel_flags;
    uint32_t pixclock, left_margin, right_margin, upper_margin, lower_margin;
    uint32_t hsync_len, vsync_len, sync, vmode, rotate, colorspace;
    uint32_t reserved[4];
} lx_fb_var;

typedef struct {
    char id[16];
    uint64_t smem_start;
    uint32_t smem_len, type, type_aux, visual;
    uint16_t xpanstep, ypanstep, ywrapstep, pad0;
    uint32_t line_length, pad1;
    uint64_t mmio_start;
    uint32_t mmio_len, accel;
    uint16_t capabilities, reserved[2], pad2;
} lx_fb_fix;

typedef struct {
    uint32_t start, len;
    uint64_t red, green, blue, transp;   /* __u16 * in the guest */
} lx_fb_cmap;

typedef struct {
    uint32_t flags, count, vcount, hcount, reserved[4];
} lx_fb_vblank;

typedef struct {
    uint32_t console, framebuffer;
} lx_fb_con2fbmap;

_Static_assert(sizeof(lx_fb_var) == 160, "fb_var_screeninfo");
_Static_assert(sizeof(lx_fb_fix) == 80, "fb_fix_screeninfo");
_Static_assert(offsetof(lx_fb_fix, line_length) == 48, "fb_fix_screeninfo.line_length");
_Static_assert(offsetof(lx_fb_fix, mmio_start) == 56, "fb_fix_screeninfo.mmio_start");
_Static_assert(sizeof(lx_fb_cmap) == 40, "fb_cmap");

/* ---- linux/input.h --------------------------------------------------------- */
#define LX_EV_SYN 0x00
#define LX_EV_KEY 0x01
#define LX_EV_REL 0x02
#define LX_EV_ABS 0x03
#define LX_EV_MSC 0x04
#define LX_EV_SW 0x05
#define LX_EV_LED 0x11
#define LX_EV_SND 0x12
#define LX_EV_REP 0x14
#define LX_EV_FF 0x15
#define LX_EV_MAX 0x1f
#define LX_SYN_REPORT 0
#define LX_SYN_DROPPED 3
#define LX_KEY_MAX 0x2ff
#define LX_BTN_MISC 0x100
#define LX_BTN_LEFT 0x110
#define LX_BTN_RIGHT 0x111
#define LX_BTN_MIDDLE 0x112
#define LX_BTN_SIDE 0x113
#define LX_BTN_EXTRA 0x114
#define LX_BTN_TASK 0x117
#define LX_BTN_TOUCH 0x14a
#define LX_KEY_OK 0x160
#define LX_REL_X 0x00
#define LX_REL_Y 0x01
#define LX_REL_HWHEEL 0x06
#define LX_REL_WHEEL 0x08
#define LX_REL_MAX 0x0f
#define LX_ABS_X 0x00
#define LX_ABS_Y 0x01
#define LX_ABS_MT_SLOT 0x2f
#define LX_ABS_MT_POSITION_X 0x35
#define LX_ABS_MT_POSITION_Y 0x36
#define LX_ABS_MT_TRACKING_ID 0x39
#define LX_ABS_MAX 0x3f
#define LX_MSC_MAX 0x07
#define LX_LED_NUML 0
#define LX_LED_CAPSL 1
#define LX_LED_SCROLLL 2
#define LX_LED_MAX 0x0f
#define LX_SND_MAX 0x07
#define LX_SW_MAX 0x11
#define LX_FF_MAX 0x7f
#define LX_REP_DELAY 0
#define LX_REP_PERIOD 1
#define LX_INPUT_PROP_DIRECT 0x01
#define LX_INPUT_PROP_MAX 0x1f
#define LX_BUS_HOST 0x19

typedef struct {
    int64_t tv_sec, tv_usec;
    uint16_t type, code;
    int32_t value;
} lx_input_event;

typedef struct {
    uint16_t bustype, vendor, product, version;
} lx_input_id;

typedef struct {
    int32_t value, minimum, maximum, fuzz, flat, resolution;
} lx_input_absinfo;

_Static_assert(sizeof(lx_input_event) == 24, "input_event");
_Static_assert(sizeof(lx_input_absinfo) == 24, "input_absinfo");

/* The 'E' ioctls; the variable-length ones are matched by number. */
#define LX_EVIOCGVERSION LX_IOC(LX_IOC_READ, 'E', 0x01, 4)
#define LX_EVIOCGID LX_IOC(LX_IOC_READ, 'E', 0x02, 8)
#define LX_EVIOCGREP LX_IOC(LX_IOC_READ, 'E', 0x03, 8)
#define LX_EVIOCSREP LX_IOC(LX_IOC_WRITE, 'E', 0x03, 8)
#define LX_EVIOCGKEYCODE LX_IOC(LX_IOC_READ, 'E', 0x04, 8)
#define LX_EVIOCSKEYCODE LX_IOC(LX_IOC_WRITE, 'E', 0x04, 8)
#define LX_EVIOCGRAB LX_IOC(LX_IOC_WRITE, 'E', 0x90, 4)
#define LX_EVIOCREVOKE LX_IOC(LX_IOC_WRITE, 'E', 0x91, 4)
#define LX_EVIOCSCLOCKID LX_IOC(LX_IOC_WRITE, 'E', 0xa0, 4)
#define LX_EVIOCGEFFECTS LX_IOC(LX_IOC_READ, 'E', 0x84, 4)
#define LX_EVIOC_NAME 0x06
#define LX_EVIOC_PHYS 0x07
#define LX_EVIOC_UNIQ 0x08
#define LX_EVIOC_PROP 0x09
#define LX_EVIOC_MTSLOTS 0x0a
#define LX_EVIOC_KEY 0x18
#define LX_EVIOC_LED 0x19
#define LX_EVIOC_SND 0x1a
#define LX_EVIOC_SW 0x1b
#define LX_EVIOC_BIT 0x20      /* 0x20 + event type */
#define LX_EVIOC_GABS 0x40     /* 0x40 + axis, read */
#define LX_EVIOC_SABS 0xc0     /* 0xc0 + axis, write */

/* ---- linux/vt.h, linux/kd.h ------------------------------------------------ */
#define LX_VT_OPENQRY 0x5600
#define LX_VT_GETMODE 0x5601
#define LX_VT_SETMODE 0x5602
#define LX_VT_GETSTATE 0x5603
#define LX_VT_SENDSIG 0x5604
#define LX_VT_RELDISP 0x5605
#define LX_VT_ACTIVATE 0x5606
#define LX_VT_WAITACTIVE 0x5607
#define LX_VT_DISALLOCATE 0x5608
#define LX_VT_RESIZE 0x5609
#define LX_VT_RESIZEX 0x560a
#define LX_VT_LOCKSWITCH 0x560b
#define LX_VT_UNLOCKSWITCH 0x560c
#define LX_VT_GETHIFONTMASK 0x560d
#define LX_VT_WAITEVENT 0x560e
#define LX_VT_SETACTIVATE 0x560f
#define LX_VT_AUTO 0
#define LX_VT_PROCESS 1
#define LX_KIOCSOUND 0x4b2f
#define LX_KDMKTONE 0x4b30
#define LX_KDGETLED 0x4b31
#define LX_KDSETLED 0x4b32
#define LX_KDGKBTYPE 0x4b33
#define LX_KDADDIO 0x4b34
#define LX_KDDELIO 0x4b35
#define LX_KDENABIO 0x4b36
#define LX_KDDISABIO 0x4b37
#define LX_KDSETMODE 0x4b3a
#define LX_KDGETMODE 0x4b3b
#define LX_KDGKBMODE 0x4b44
#define LX_KDSKBMODE 0x4b45
#define LX_KDGKBENT 0x4b46
#define LX_KDSKBENT 0x4b47
#define LX_KDGKBSENT 0x4b48
#define LX_KDSKBSENT 0x4b49
#define LX_KDGKBDIACR 0x4b4a
#define LX_KDGETKEYCODE 0x4b4c
#define LX_KDSETKEYCODE 0x4b4d
#define LX_KDSIGACCEPT 0x4b4e
#define LX_KDGKBMETA 0x4b62
#define LX_KDSKBMETA 0x4b63
#define LX_KDGKBLED 0x4b64
#define LX_KDSKBLED 0x4b65
#define LX_KDFONTOP 0x4b72
#define LX_TIOCLINUX 0x541c
#define LX_TIOCNOTTY 0x5422
#define LX_TIOCVHANGUP 0x5437
#define LX_KD_TEXT 0
#define LX_KD_GRAPHICS 1
#define LX_K_RAW 0
#define LX_K_XLATE 1
#define LX_K_MEDIUMRAW 2
#define LX_K_UNICODE 3
#define LX_K_OFF 4
#define LX_KB_101 0x02

typedef struct {
    char mode, waitv;
    int16_t relsig, acqsig, frsig;
} lx_vt_mode;

typedef struct {
    uint16_t v_active, v_signal, v_state;
} lx_vt_stat;

/* ---- gfx.c ------------------------------------------------------------------ */
/* The VT the display shows (display_active(), or the loader's own record
 * when no display module switches VTs: the PC without one). */
int  gfx_vt_active(void);
/* Shows vt (1 or GFX_VT): 0, or -LX_ENXIO. */
int  gfx_vt_switch(int vt);
/* Registers VT 7 (the framebuffer) with the display, once. */
void gfx_vt7_attach(void);
/* The kill rule: the calling task must stop waiting (SIGKILL, or ended). */
int  gfx_must_stop(void);
/* Wakes poll/select/epoll waiters. Under k_lock, or from any thread with
 * from_any = 1: then k_lock is taken only if it is free, else the ticker
 * does it within one tick. */
void gfx_wake(int from_any);
/* Starts the ticker (input flushing, frame marking), once. */
void gfx_start_ticker(void);
/* A host-side sleep for the loader's own threads. */
void gfx_sleep_ns(int64_t ns);

/* ---- fbdev.c ------------------------------------------------------------- */
void fbdev_boot(void);
int  fbdev_open(kfile *f);
/* Makes the buffer (once): 0, or -LX_ENOMEM. */
int  fbdev_alloc(void);
/* The framebuffer's visible surface (NULL before the first open). */
display_surface *fbdev_surface(void);
/* The ticker: marks the surface dirty while VT 7 shows it and anything may
 * have drawn (see fbdev.c). */
void fbdev_tick(uint64_t now);
int  fbdev_in_use(void);
/* The visible mode (for /sys and the input ranges). */
void fbdev_mode(int *w, int *h);

/* ---- evdev.c ------------------------------------------------------------- */
void evdev_boot(void);
/* A display event (display.h), from the display's thread (or the PC's test
 * input, gfx_host.c). */
void evdev_display_event(const display_event *e, void *arg);
/* The ticker: sends the packets that stayed quiet; returns events sent. */
int  evdev_tick(uint64_t now);
int  evdev_in_use(void);

/* ---- vtdev.c --------------------------------------------------------------- */
void vtdev_boot(void);

/* ---- gfx_host.c (PC only; weak no-ops elsewhere) ------------------------------ */
void gfx_host_boot(void);
