/* SPDX-License-Identifier: MIT
 *
 * A terminal emulator over a cell grid, xterm-compatible enough for what
 * TERM=xterm-256color programs send (bash and readline, ncurses programs
 * such as nano, less, htop and vim, ls --color, fastfetch): UTF-8, deferred
 * wrap, CSI cursor movement, erase, insert and delete, scroll regions, SGR
 * with 16, 256 and true colors, DEC private modes (cursor keys, alternate
 * screen, autowrap, cursor visibility, mouse reporting), DEC line drawing,
 * tab stops and the replies programs ask for (cursor position, device
 * attributes). It also renders its grid into an XRGB8888 surface with its
 * own font (vt_font.c), and turns key events (display.h) into the bytes a
 * program reads.
 *
 * It is plain C with no kernel or platform dependency (tests/vt-test.c
 * runs it on the PC). It is not thread-safe: its user locks.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* ---- the font (vt_font.c) ------------------------------------------------ */
typedef struct vt_font {
    int w, h;            /* the cell, in pixels (w <= 16) */
    int baseline;        /* rows above the baseline */
    int count;
    const uint32_t *cp;  /* code points, sorted */
    const uint64_t *rows; /* count * h rows; 4 bits per pixel, pixel x in bits 4x..4x+3 */
} vt_font;
extern const vt_font vt_font_regular, vt_font_bold;

#define VT_CELL_W 16
#define VT_CELL_H 27

/* ---- cells ----------------------------------------------------------------- */
enum {
    VT_ATTR_BOLD = 1 << 0,
    VT_ATTR_DIM = 1 << 1,
    VT_ATTR_ITALIC = 1 << 2,
    VT_ATTR_UNDERLINE = 1 << 3,
    VT_ATTR_BLINK = 1 << 4,
    VT_ATTR_REVERSE = 1 << 5,
    VT_ATTR_INVISIBLE = 1 << 6,
    VT_ATTR_STRIKE = 1 << 7,
    VT_ATTR_WIDE = 1 << 8,      /* the first cell of a double-width character */
    VT_ATTR_WIDE_CONT = 1 << 9, /* the second cell of one */
};

/* Colors: VT_COLOR_DEFAULT, VT_COLOR_INDEX | n (the 256-color palette) or
 * VT_COLOR_RGB | 0xRRGGBB. */
#define VT_COLOR_DEFAULT 0u
#define VT_COLOR_INDEX 0x01000000u
#define VT_COLOR_RGB 0x02000000u

typedef struct vt_cell {
    uint32_t ch;        /* a code point; ' ' is blank, 0 the second cell of a wide one */
    uint32_t fg, bg;
    uint16_t attr;
    uint16_t pad;
} vt_cell;

/* Modes (vt_modes). */
enum {
    VT_MODE_APPCURSOR = 1 << 0,   /* DECCKM: cursor keys send ESC O x */
    VT_MODE_APPKEYPAD = 1 << 1,   /* DECKPAM */
    VT_MODE_AUTOWRAP = 1 << 2,    /* DECAWM */
    VT_MODE_ORIGIN = 1 << 3,      /* DECOM */
    VT_MODE_INSERT = 1 << 4,      /* IRM */
    VT_MODE_LNM = 1 << 5,         /* line feed also returns */
    VT_MODE_CURSOR = 1 << 6,      /* DECTCEM: the cursor is shown */
    VT_MODE_ALTSCREEN = 1 << 7,
    VT_MODE_REVERSE = 1 << 8,     /* DECSCNM */
    VT_MODE_PASTE = 1 << 9,       /* bracketed paste (accepted, not used) */
    VT_MODE_MOUSE_X10 = 1 << 10,  /* 9 */
    VT_MODE_MOUSE_BTN = 1 << 11,  /* 1000 */
    VT_MODE_MOUSE_DRAG = 1 << 12, /* 1002 */
    VT_MODE_MOUSE_ANY = 1 << 13,  /* 1003 */
    VT_MODE_MOUSE_SGR = 1 << 14,  /* 1006 */
    VT_MODE_FOCUS = 1 << 15,      /* 1004 (accepted, not used) */
    VT_MODE_SYNC = 1 << 16,       /* 2026: synchronized output */
    VT_MODE_ALTSCROLL = 1 << 17,  /* 1007: the wheel sends cursor keys on the alternate screen */
};
#define VT_MODE_MOUSE (VT_MODE_MOUSE_X10 | VT_MODE_MOUSE_BTN | VT_MODE_MOUSE_DRAG | VT_MODE_MOUSE_ANY)

typedef struct vt vt;

/* A terminal of cols x rows cells, keeping scrollback lines of history. */
vt  *vt_new(int cols, int rows, int scrollback);
void vt_free(vt *v);
/* Full reset (RIS); the scrollback stays. */
void vt_reset(vt *v);

/* What a program writes to the terminal. */
void vt_write(vt *v, const void *buf, size_t len);
/* A line of the loader's own (the log), in color rgb, written where the
 * cursor is but outside the escape-sequence parser: whatever sequence a
 * program was in the middle of is undisturbed, and so are its colors. */
void vt_log(vt *v, const char *text, uint32_t rgb);
/* Takes the bytes the terminal answers with (cursor position, device
 * attributes): they are input for the program. Returns how many. */
size_t vt_take_reply(vt *v, char *buf, size_t len);

/* An input event (display.h's types and Linux key codes) as the bytes the
 * program reads, into out (at least 64 bytes). Returns how many (0: none).
 * Tracks the modifier keys and the lock keys (Caps, Num: on at first, and
 * Scroll); touch (ABS_X/ABS_Y in pixels, BTN_TOUCH) clicks when the program
 * asked for the mouse, else drags the view through the scrollback; a tap
 * without dragging sets vt_take_request's VT_REQUEST_KEYBOARD. A mouse
 * (REL_X/REL_Y, BTN_LEFT/MIDDLE/RIGHT, REL_WHEEL, REL_HWHEEL) moves a
 * pointer, shown and clicking while the program asks for the mouse; its
 * wheel scrolls as the touch screen's drag does. */
int  vt_input(vt *v, int type, int code, int value, char *out, size_t len);
enum { VT_REQUEST_KEYBOARD = 1 };
int  vt_take_request(vt *v);

/* The view of the scrollback: lines > 0 looks further back, < 0 forward. */
void vt_scroll_view(vt *v, int lines);
int  vt_view_offset(vt *v);

/* Renders what changed since the last call into px (XRGB8888, stride in
 * pixels, width x height). force: everything. Returns 1 if a pixel changed. */
int  vt_render(vt *v, uint32_t *px, int stride, int width, int height, int force);
/* 1 if anything changed since the last vt_render (cheap). */
int  vt_dirty(vt *v);
/* Draws text at pixel (x, y) with the terminal's font, outside the grid
 * (overlays). */
void vt_draw_text(uint32_t *px, int stride, int width, int height, int x, int y, const char *utf8, uint32_t fg,
                  uint32_t bg);

/* ---- inspection (tests, the localterm) ------------------------------------ */
int  vt_cols(const vt *v);
int  vt_rows(const vt *v);
const vt_cell *vt_cell_at(const vt *v, int row, int col);  /* the active screen */
void vt_cursor(const vt *v, int *row, int *col);
uint32_t vt_modes(const vt *v);
/* row as UTF-8 text (blanks at the end dropped); returns its length. */
size_t vt_row_text(const vt *v, int row, char *buf, size_t len);
/* The colors a cell's fg/bg values show (palette, defaults) as 0xRRGGBB. */
uint32_t vt_color_rgb(const vt *v, uint32_t color, int fg);
int  vt_wcwidth(uint32_t cp);
/* The scrollback: how many lines it holds, and one of them (0: the oldest). */
int  vt_scrollback_lines(const vt *v);
const vt_cell *vt_scrollback_line(const vt *v, int i);
/* The lock keys' LEDs: Num Lock bit 0, Caps Lock bit 1, Scroll Lock bit 2
 * (linux/input-event-codes.h's LED_NUML, LED_CAPSL, LED_SCROLLL). */
unsigned vt_leds(const vt *v);
/* The scrollback and then the main screen (to its last line that is not
 * blank), oldest first, as UTF-8 with SGR for the colors and attributes and
 * \r\n after each line: vt_write of it draws them again (the localterm's
 * resume after a restart). put gets it piece by piece. */
void vt_save(const vt *v, void (*put)(void *arg, const char *s, size_t n), void *arg);

/* ---- Linux input codes (linux/input-event-codes.h), as display.h uses ------ */
#define LXK_ESC 1
#define LXK_1 2
#define LXK_2 3
#define LXK_3 4
#define LXK_4 5
#define LXK_5 6
#define LXK_6 7
#define LXK_7 8
#define LXK_8 9
#define LXK_9 10
#define LXK_0 11
#define LXK_MINUS 12
#define LXK_EQUAL 13
#define LXK_BACKSPACE 14
#define LXK_TAB 15
#define LXK_Q 16
#define LXK_W 17
#define LXK_E 18
#define LXK_R 19
#define LXK_T 20
#define LXK_Y 21
#define LXK_U 22
#define LXK_I 23
#define LXK_O 24
#define LXK_P 25
#define LXK_LEFTBRACE 26
#define LXK_RIGHTBRACE 27
#define LXK_ENTER 28
#define LXK_LEFTCTRL 29
#define LXK_A 30
#define LXK_S 31
#define LXK_D 32
#define LXK_F 33
#define LXK_G 34
#define LXK_H 35
#define LXK_J 36
#define LXK_K 37
#define LXK_L 38
#define LXK_SEMICOLON 39
#define LXK_APOSTROPHE 40
#define LXK_GRAVE 41
#define LXK_LEFTSHIFT 42
#define LXK_BACKSLASH 43
#define LXK_Z 44
#define LXK_X 45
#define LXK_C 46
#define LXK_V 47
#define LXK_B 48
#define LXK_N 49
#define LXK_M 50
#define LXK_COMMA 51
#define LXK_DOT 52
#define LXK_SLASH 53
#define LXK_RIGHTSHIFT 54
#define LXK_KPASTERISK 55
#define LXK_LEFTALT 56
#define LXK_SPACE 57
#define LXK_CAPSLOCK 58
#define LXK_F1 59
#define LXK_F2 60
#define LXK_F3 61
#define LXK_F4 62
#define LXK_F5 63
#define LXK_F6 64
#define LXK_F7 65
#define LXK_F8 66
#define LXK_F9 67
#define LXK_F10 68
#define LXK_NUMLOCK 69
#define LXK_SCROLLLOCK 70
#define LXK_KP7 71
#define LXK_KP8 72
#define LXK_KP9 73
#define LXK_KPMINUS 74
#define LXK_KP4 75
#define LXK_KP5 76
#define LXK_KP6 77
#define LXK_KPPLUS 78
#define LXK_KP1 79
#define LXK_KP2 80
#define LXK_KP3 81
#define LXK_KP0 82
#define LXK_KPDOT 83
#define LXK_102ND 86
#define LXK_F11 87
#define LXK_F12 88
#define LXK_KPENTER 96
#define LXK_RIGHTCTRL 97
#define LXK_KPSLASH 98
#define LXK_SYSRQ 99
#define LXK_RIGHTALT 100
#define LXK_HOME 102
#define LXK_UP 103
#define LXK_PAGEUP 104
#define LXK_LEFT 105
#define LXK_RIGHT 106
#define LXK_END 107
#define LXK_DOWN 108
#define LXK_PAGEDOWN 109
#define LXK_INSERT 110
#define LXK_DELETE 111
#define LXK_KPEQUAL 117
#define LXK_PAUSE 119
#define LXK_KPCOMMA 121
#define LXK_LEFTMETA 125
#define LXK_RIGHTMETA 126
#define LXK_COMPOSE 127
#define LXK_F13 183
#define LXK_F24 194
#define LXK_BTN_LEFT 0x110
#define LXK_BTN_RIGHT 0x111
#define LXK_BTN_MIDDLE 0x112
#define LXK_BTN_TOUCH 0x14a
#define LXK_REL_X 0x00
#define LXK_REL_Y 0x01
#define LXK_REL_HWHEEL 0x06
#define LXK_REL_WHEEL 0x08
#define LXK_ABS_X 0x00
#define LXK_ABS_Y 0x01
#define LXK_ABS_MT_SLOT 0x2f
#define LXK_ABS_MT_POSITION_X 0x35
#define LXK_ABS_MT_POSITION_Y 0x36
#define LXK_ABS_MT_TRACKING_ID 0x39
