/* SPDX-License-Identifier: MIT
 *
 * The terminal emulator (vt.h).
 *
 * Parsing follows the VT500-series state machine (ground, escape, CSI,
 * OSC and the ignored strings), with UTF-8 decoded in the ground state.
 * Semantics follow xterm's where programs depend on them: the deferred
 * wrap at the right margin, background color erase (xterm-256color's
 * "bce"), the alternate screen of modes 47/1047/1049, DEC line drawing
 * through G0/G1 (ncurses draws its borders with it), and the replies to
 * DSR, DA, DECRQM and XTVERSION.
 *
 * Rendering keeps a copy of what each cell of the surface shows and draws
 * only the cells that differ; when the whole screen scrolled, the pixels
 * are moved first, so that scrolling output costs one new line of glyphs.
 */
#include "vt.h"
#include "display.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXP 32
#define DEF_FG 0xd0d0d0u
#define DEF_BG 0x000000u

enum { S_GROUND, S_ESC, S_ESC_INTER, S_CSI, S_CSI_INTER, S_CSI_IGNORE, S_OSC, S_OSC_ESC, S_STR, S_STR_ESC };

/* Modifier keys (vt.mods). */
enum {
    M_LSHIFT = 1, M_RSHIFT = 2, M_LCTRL = 4, M_RCTRL = 8, M_LALT = 16, M_RALT = 32, M_LMETA = 64, M_RMETA = 128,
    M_CAPS = 256,
    M_NUM = 512,        /* Num Lock: the keypad types digits (on from the start) */
    M_SCROLL = 1024,    /* Scroll Lock: only its LED */
};
#define M_SHIFT (M_LSHIFT | M_RSHIFT)
#define M_CTRL (M_LCTRL | M_RCTRL)
#define M_ALT (M_LALT | M_RALT | M_LMETA | M_RMETA)

typedef struct {
    int x, y;
    uint32_t fg, bg;
    uint16_t attr;
    uint8_t wrapnext;
    uint8_t origin;
    uint8_t g[4];       /* designated sets: 'B' ASCII, '0' DEC line drawing, 'A' British */
    uint8_t gl;         /* the set in GL */
} cursor_t;

/* What one cell of the surface shows. */
typedef struct {
    uint32_t ch, fg, bg;
    uint16_t flags;
    uint16_t pad;
} rcell;

enum {
    RF_BOLD = 1, RF_UNDER = 2, RF_STRIKE = 4, RF_WIDE = 8, RF_CONT = 16, RF_CUR_BAR = 32, RF_CUR_UNDER = 64,
    RF_INVALID = 0x8000,
};

struct vt {
    int cols, rows;
    vt_cell *main, *alt, *scr;
    cursor_t c;
    cursor_t saved[2];      /* DECSC: [0] the main screen's, [1] the alternate's */
    int top, bot;           /* the scroll region, inclusive */
    uint8_t *tabs;
    uint32_t modes;
    int cursor_style;       /* DECSCUSR */
    uint32_t last_ch;       /* REP repeats it */
    /* the scrollback: a ring of sb_cap lines, sb_head the oldest */
    vt_cell *sb;
    int sb_cap, sb_len, sb_head;
    int view;               /* lines of scrollback shown above the screen */
    /* the parser */
    int state;
    int p[MAXP];            /* -1: not given */
    uint32_t psub;          /* bit i: p[i] followed a ':' */
    int np;
    char prefix;            /* '<', '=', '>' or '?' */
    char inter[4];
    int ninter;
    char osc[512];
    int osc_len;
    uint32_t ucp, umin;
    int uneed;
    /* replies and requests */
    char reply[1024];
    size_t reply_len;
    int request;
    /* input */
    int mods;
    int touch, touch_x, touch_y, touch_x0, touch_y0, touch_moved, touch_steps;
    int mouse_col, mouse_row, mouse_btn;
    /* A mouse (REL_X/REL_Y and its buttons: a USB mouse, the right stick):
     * a pointer in pixels, drawn as a reversed cell while a program has
     * mouse reporting on, and the buttons it holds (bit 0 left, 1 middle,
     * 2 right, as xterm numbers them). */
    int ptr_x, ptr_y, ptr_shown, ptr_buttons;
    /* rendering */
    rcell *shadow;
    int shift;              /* the screen moved up this many rows since the last render (a hint) */
    int dirty;
    uint32_t palette[256];
};

static const uint32_t g_base16[16] = {
    0x000000, 0xcd3131, 0x0dbc79, 0xe5e510, 0x2472c8, 0xbc3fbc, 0x11a8cd, 0xe5e5e5,
    0x666666, 0xf14c4c, 0x23d18b, 0xf5f543, 0x3b8eea, 0xd670d6, 0x29b8db, 0xffffff,
};

/* DEC Special Graphics, 0x5f-0x7e. */
static const uint16_t g_dec_graphics[32] = {
    0x00a0, 0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0x00b0, 0x00b1, 0x2424, 0x240b,
    0x2518, 0x2510, 0x250c, 0x2514, 0x253c, 0x23ba, 0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c,
    0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265, 0x03c0, 0x2260, 0x00a3, 0x00b7,
};

/* ---- character widths (glibc's rules, Unicode 16) --------------------------- */

/* Generated with Python's unicodedata (Unicode 16.0), as glibc's
 * localedata/unicode-gen does: width 0 for Mn, Me and Cf (but U+00AD),
 * U+1160-11FF and U+200B; width 2 for East Asian Wide and Fullwidth. */
/* 368 ranges */
static const uint32_t g_zero_width[][2] = {
    {0x300, 0x36f}, {0x483, 0x489}, {0x591, 0x5bd}, {0x5bf, 0x5bf}, {0x5c1, 0x5c2}, {0x5c4, 0x5c5},
    {0x5c7, 0x5c7}, {0x600, 0x605}, {0x610, 0x61a}, {0x61c, 0x61c}, {0x64b, 0x65f}, {0x670, 0x670},
    {0x6d6, 0x6dd}, {0x6df, 0x6e4}, {0x6e7, 0x6e8}, {0x6ea, 0x6ed}, {0x70f, 0x70f}, {0x711, 0x711},
    {0x730, 0x74a}, {0x7a6, 0x7b0}, {0x7eb, 0x7f3}, {0x7fd, 0x7fd}, {0x816, 0x819}, {0x81b, 0x823},
    {0x825, 0x827}, {0x829, 0x82d}, {0x859, 0x85b}, {0x890, 0x891}, {0x897, 0x89f}, {0x8ca, 0x902},
    {0x93a, 0x93a}, {0x93c, 0x93c}, {0x941, 0x948}, {0x94d, 0x94d}, {0x951, 0x957}, {0x962, 0x963},
    {0x981, 0x981}, {0x9bc, 0x9bc}, {0x9c1, 0x9c4}, {0x9cd, 0x9cd}, {0x9e2, 0x9e3}, {0x9fe, 0x9fe},
    {0xa01, 0xa02}, {0xa3c, 0xa3c}, {0xa41, 0xa42}, {0xa47, 0xa48}, {0xa4b, 0xa4d}, {0xa51, 0xa51},
    {0xa70, 0xa71}, {0xa75, 0xa75}, {0xa81, 0xa82}, {0xabc, 0xabc}, {0xac1, 0xac5}, {0xac7, 0xac8},
    {0xacd, 0xacd}, {0xae2, 0xae3}, {0xafa, 0xaff}, {0xb01, 0xb01}, {0xb3c, 0xb3c}, {0xb3f, 0xb3f},
    {0xb41, 0xb44}, {0xb4d, 0xb4d}, {0xb55, 0xb56}, {0xb62, 0xb63}, {0xb82, 0xb82}, {0xbc0, 0xbc0},
    {0xbcd, 0xbcd}, {0xc00, 0xc00}, {0xc04, 0xc04}, {0xc3c, 0xc3c}, {0xc3e, 0xc40}, {0xc46, 0xc48},
    {0xc4a, 0xc4d}, {0xc55, 0xc56}, {0xc62, 0xc63}, {0xc81, 0xc81}, {0xcbc, 0xcbc}, {0xcbf, 0xcbf},
    {0xcc6, 0xcc6}, {0xccc, 0xccd}, {0xce2, 0xce3}, {0xd00, 0xd01}, {0xd3b, 0xd3c}, {0xd41, 0xd44},
    {0xd4d, 0xd4d}, {0xd62, 0xd63}, {0xd81, 0xd81}, {0xdca, 0xdca}, {0xdd2, 0xdd4}, {0xdd6, 0xdd6},
    {0xe31, 0xe31}, {0xe34, 0xe3a}, {0xe47, 0xe4e}, {0xeb1, 0xeb1}, {0xeb4, 0xebc}, {0xec8, 0xece},
    {0xf18, 0xf19}, {0xf35, 0xf35}, {0xf37, 0xf37}, {0xf39, 0xf39}, {0xf71, 0xf7e}, {0xf80, 0xf84},
    {0xf86, 0xf87}, {0xf8d, 0xf97}, {0xf99, 0xfbc}, {0xfc6, 0xfc6}, {0x102d, 0x1030}, {0x1032, 0x1037},
    {0x1039, 0x103a}, {0x103d, 0x103e}, {0x1058, 0x1059}, {0x105e, 0x1060}, {0x1071, 0x1074},
    {0x1082, 0x1082}, {0x1085, 0x1086}, {0x108d, 0x108d}, {0x109d, 0x109d}, {0x1160, 0x11ff},
    {0x135d, 0x135f}, {0x1712, 0x1714}, {0x1732, 0x1733}, {0x1752, 0x1753}, {0x1772, 0x1773},
    {0x17b4, 0x17b5}, {0x17b7, 0x17bd}, {0x17c6, 0x17c6}, {0x17c9, 0x17d3}, {0x17dd, 0x17dd},
    {0x180b, 0x180f}, {0x1885, 0x1886}, {0x18a9, 0x18a9}, {0x1920, 0x1922}, {0x1927, 0x1928},
    {0x1932, 0x1932}, {0x1939, 0x193b}, {0x1a17, 0x1a18}, {0x1a1b, 0x1a1b}, {0x1a56, 0x1a56},
    {0x1a58, 0x1a5e}, {0x1a60, 0x1a60}, {0x1a62, 0x1a62}, {0x1a65, 0x1a6c}, {0x1a73, 0x1a7c},
    {0x1a7f, 0x1a7f}, {0x1ab0, 0x1ace}, {0x1b00, 0x1b03}, {0x1b34, 0x1b34}, {0x1b36, 0x1b3a},
    {0x1b3c, 0x1b3c}, {0x1b42, 0x1b42}, {0x1b6b, 0x1b73}, {0x1b80, 0x1b81}, {0x1ba2, 0x1ba5},
    {0x1ba8, 0x1ba9}, {0x1bab, 0x1bad}, {0x1be6, 0x1be6}, {0x1be8, 0x1be9}, {0x1bed, 0x1bed},
    {0x1bef, 0x1bf1}, {0x1c2c, 0x1c33}, {0x1c36, 0x1c37}, {0x1cd0, 0x1cd2}, {0x1cd4, 0x1ce0},
    {0x1ce2, 0x1ce8}, {0x1ced, 0x1ced}, {0x1cf4, 0x1cf4}, {0x1cf8, 0x1cf9}, {0x1dc0, 0x1dff},
    {0x200b, 0x200f}, {0x202a, 0x202e}, {0x2060, 0x2064}, {0x2066, 0x206f}, {0x20d0, 0x20f0},
    {0x2cef, 0x2cf1}, {0x2d7f, 0x2d7f}, {0x2de0, 0x2dff}, {0x302a, 0x302d}, {0x3099, 0x309a},
    {0xa66f, 0xa672}, {0xa674, 0xa67d}, {0xa69e, 0xa69f}, {0xa6f0, 0xa6f1}, {0xa802, 0xa802},
    {0xa806, 0xa806}, {0xa80b, 0xa80b}, {0xa825, 0xa826}, {0xa82c, 0xa82c}, {0xa8c4, 0xa8c5},
    {0xa8e0, 0xa8f1}, {0xa8ff, 0xa8ff}, {0xa926, 0xa92d}, {0xa947, 0xa951}, {0xa980, 0xa982},
    {0xa9b3, 0xa9b3}, {0xa9b6, 0xa9b9}, {0xa9bc, 0xa9bd}, {0xa9e5, 0xa9e5}, {0xaa29, 0xaa2e},
    {0xaa31, 0xaa32}, {0xaa35, 0xaa36}, {0xaa43, 0xaa43}, {0xaa4c, 0xaa4c}, {0xaa7c, 0xaa7c},
    {0xaab0, 0xaab0}, {0xaab2, 0xaab4}, {0xaab7, 0xaab8}, {0xaabe, 0xaabf}, {0xaac1, 0xaac1},
    {0xaaec, 0xaaed}, {0xaaf6, 0xaaf6}, {0xabe5, 0xabe5}, {0xabe8, 0xabe8}, {0xabed, 0xabed},
    {0xfb1e, 0xfb1e}, {0xfe00, 0xfe0f}, {0xfe20, 0xfe2f}, {0xfeff, 0xfeff}, {0xfff9, 0xfffb},
    {0x101fd, 0x101fd}, {0x102e0, 0x102e0}, {0x10376, 0x1037a}, {0x10a01, 0x10a03}, {0x10a05, 0x10a06},
    {0x10a0c, 0x10a0f}, {0x10a38, 0x10a3a}, {0x10a3f, 0x10a3f}, {0x10ae5, 0x10ae6}, {0x10d24, 0x10d27},
    {0x10d69, 0x10d6d}, {0x10eab, 0x10eac}, {0x10efc, 0x10eff}, {0x10f46, 0x10f50}, {0x10f82, 0x10f85},
    {0x11001, 0x11001}, {0x11038, 0x11046}, {0x11070, 0x11070}, {0x11073, 0x11074}, {0x1107f, 0x11081},
    {0x110b3, 0x110b6}, {0x110b9, 0x110ba}, {0x110bd, 0x110bd}, {0x110c2, 0x110c2}, {0x110cd, 0x110cd},
    {0x11100, 0x11102}, {0x11127, 0x1112b}, {0x1112d, 0x11134}, {0x11173, 0x11173}, {0x11180, 0x11181},
    {0x111b6, 0x111be}, {0x111c9, 0x111cc}, {0x111cf, 0x111cf}, {0x1122f, 0x11231}, {0x11234, 0x11234},
    {0x11236, 0x11237}, {0x1123e, 0x1123e}, {0x11241, 0x11241}, {0x112df, 0x112df}, {0x112e3, 0x112ea},
    {0x11300, 0x11301}, {0x1133b, 0x1133c}, {0x11340, 0x11340}, {0x11366, 0x1136c}, {0x11370, 0x11374},
    {0x113bb, 0x113c0}, {0x113ce, 0x113ce}, {0x113d0, 0x113d0}, {0x113d2, 0x113d2}, {0x113e1, 0x113e2},
    {0x11438, 0x1143f}, {0x11442, 0x11444}, {0x11446, 0x11446}, {0x1145e, 0x1145e}, {0x114b3, 0x114b8},
    {0x114ba, 0x114ba}, {0x114bf, 0x114c0}, {0x114c2, 0x114c3}, {0x115b2, 0x115b5}, {0x115bc, 0x115bd},
    {0x115bf, 0x115c0}, {0x115dc, 0x115dd}, {0x11633, 0x1163a}, {0x1163d, 0x1163d}, {0x1163f, 0x11640},
    {0x116ab, 0x116ab}, {0x116ad, 0x116ad}, {0x116b0, 0x116b5}, {0x116b7, 0x116b7}, {0x1171d, 0x1171d},
    {0x1171f, 0x1171f}, {0x11722, 0x11725}, {0x11727, 0x1172b}, {0x1182f, 0x11837}, {0x11839, 0x1183a},
    {0x1193b, 0x1193c}, {0x1193e, 0x1193e}, {0x11943, 0x11943}, {0x119d4, 0x119d7}, {0x119da, 0x119db},
    {0x119e0, 0x119e0}, {0x11a01, 0x11a0a}, {0x11a33, 0x11a38}, {0x11a3b, 0x11a3e}, {0x11a47, 0x11a47},
    {0x11a51, 0x11a56}, {0x11a59, 0x11a5b}, {0x11a8a, 0x11a96}, {0x11a98, 0x11a99}, {0x11c30, 0x11c36},
    {0x11c38, 0x11c3d}, {0x11c3f, 0x11c3f}, {0x11c92, 0x11ca7}, {0x11caa, 0x11cb0}, {0x11cb2, 0x11cb3},
    {0x11cb5, 0x11cb6}, {0x11d31, 0x11d36}, {0x11d3a, 0x11d3a}, {0x11d3c, 0x11d3d}, {0x11d3f, 0x11d45},
    {0x11d47, 0x11d47}, {0x11d90, 0x11d91}, {0x11d95, 0x11d95}, {0x11d97, 0x11d97}, {0x11ef3, 0x11ef4},
    {0x11f00, 0x11f01}, {0x11f36, 0x11f3a}, {0x11f40, 0x11f40}, {0x11f42, 0x11f42}, {0x11f5a, 0x11f5a},
    {0x13430, 0x13440}, {0x13447, 0x13455}, {0x1611e, 0x16129}, {0x1612d, 0x1612f}, {0x16af0, 0x16af4},
    {0x16b30, 0x16b36}, {0x16f4f, 0x16f4f}, {0x16f8f, 0x16f92}, {0x16fe4, 0x16fe4}, {0x1bc9d, 0x1bc9e},
    {0x1bca0, 0x1bca3}, {0x1cf00, 0x1cf2d}, {0x1cf30, 0x1cf46}, {0x1d167, 0x1d169}, {0x1d173, 0x1d182},
    {0x1d185, 0x1d18b}, {0x1d1aa, 0x1d1ad}, {0x1d242, 0x1d244}, {0x1da00, 0x1da36}, {0x1da3b, 0x1da6c},
    {0x1da75, 0x1da75}, {0x1da84, 0x1da84}, {0x1da9b, 0x1da9f}, {0x1daa1, 0x1daaf}, {0x1e000, 0x1e006},
    {0x1e008, 0x1e018}, {0x1e01b, 0x1e021}, {0x1e023, 0x1e024}, {0x1e026, 0x1e02a}, {0x1e08f, 0x1e08f},
    {0x1e130, 0x1e136}, {0x1e2ae, 0x1e2ae}, {0x1e2ec, 0x1e2ef}, {0x1e4ec, 0x1e4ef}, {0x1e5ee, 0x1e5ef},
    {0x1e8d0, 0x1e8d6}, {0x1e944, 0x1e94a}, {0xe0001, 0xe0001}, {0xe0020, 0xe007f}, {0xe0100, 0xe01ef},
};
/* 123 ranges */
static const uint32_t g_double_width[][2] = {
    {0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec}, {0x23f0, 0x23f0},
    {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615}, {0x2630, 0x2637}, {0x2648, 0x2653},
    {0x267f, 0x267f}, {0x268a, 0x268f}, {0x2693, 0x2693}, {0x26a1, 0x26a1}, {0x26aa, 0x26ab},
    {0x26bd, 0x26be}, {0x26c4, 0x26c5}, {0x26ce, 0x26ce}, {0x26d4, 0x26d4}, {0x26ea, 0x26ea},
    {0x26f2, 0x26f3}, {0x26f5, 0x26f5}, {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705},
    {0x270a, 0x270b}, {0x2728, 0x2728}, {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755},
    {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf}, {0x2b1b, 0x2b1c},
    {0x2b50, 0x2b50}, {0x2b55, 0x2b55}, {0x2e80, 0x2e99}, {0x2e9b, 0x2ef3}, {0x2f00, 0x2fd5},
    {0x2ff0, 0x3029}, {0x302e, 0x303e}, {0x3041, 0x3096}, {0x309b, 0x30ff}, {0x3105, 0x312f},
    {0x3131, 0x318e}, {0x3190, 0x31e5}, {0x31ef, 0x321e}, {0x3220, 0x3247}, {0x3250, 0xa48c},
    {0xa490, 0xa4c6}, {0xa960, 0xa97c}, {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe10, 0xfe19},
    {0xfe30, 0xfe52}, {0xfe54, 0xfe66}, {0xfe68, 0xfe6b}, {0xff01, 0xff60}, {0xffe0, 0xffe6},
    {0x16fe0, 0x16fe3}, {0x16ff0, 0x16ff1}, {0x17000, 0x187f7}, {0x18800, 0x18cd5}, {0x18cff, 0x18d08},
    {0x1aff0, 0x1aff3}, {0x1aff5, 0x1affb}, {0x1affd, 0x1affe}, {0x1b000, 0x1b122}, {0x1b132, 0x1b132},
    {0x1b150, 0x1b152}, {0x1b155, 0x1b155}, {0x1b164, 0x1b167}, {0x1b170, 0x1b2fb}, {0x1d300, 0x1d356},
    {0x1d360, 0x1d376}, {0x1f004, 0x1f004}, {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e}, {0x1f191, 0x1f19a},
    {0x1f200, 0x1f202}, {0x1f210, 0x1f23b}, {0x1f240, 0x1f248}, {0x1f250, 0x1f251}, {0x1f260, 0x1f265},
    {0x1f300, 0x1f320}, {0x1f32d, 0x1f335}, {0x1f337, 0x1f37c}, {0x1f37e, 0x1f393}, {0x1f3a0, 0x1f3ca},
    {0x1f3cf, 0x1f3d3}, {0x1f3e0, 0x1f3f0}, {0x1f3f4, 0x1f3f4}, {0x1f3f8, 0x1f43e}, {0x1f440, 0x1f440},
    {0x1f442, 0x1f4fc}, {0x1f4ff, 0x1f53d}, {0x1f54b, 0x1f54e}, {0x1f550, 0x1f567}, {0x1f57a, 0x1f57a},
    {0x1f595, 0x1f596}, {0x1f5a4, 0x1f5a4}, {0x1f5fb, 0x1f64f}, {0x1f680, 0x1f6c5}, {0x1f6cc, 0x1f6cc},
    {0x1f6d0, 0x1f6d2}, {0x1f6d5, 0x1f6d7}, {0x1f6dc, 0x1f6df}, {0x1f6eb, 0x1f6ec}, {0x1f6f4, 0x1f6fc},
    {0x1f7e0, 0x1f7eb}, {0x1f7f0, 0x1f7f0}, {0x1f90c, 0x1f93a}, {0x1f93c, 0x1f945}, {0x1f947, 0x1f9ff},
    {0x1fa70, 0x1fa7c}, {0x1fa80, 0x1fa89}, {0x1fa8f, 0x1fac6}, {0x1face, 0x1fadc}, {0x1fadf, 0x1fae9},
    {0x1faf0, 0x1faf8}, {0x20000, 0x2fffd}, {0x30000, 0x3fffd},
};

static int in_ranges(const uint32_t (*r)[2], int n, uint32_t cp)
{
    if (cp < r[0][0] || cp > r[n - 1][1])
        return 0;
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (cp < r[mid][0])
            hi = mid - 1;
        else if (cp > r[mid][1])
            lo = mid + 1;
        else
            return 1;
    }
    return 0;
}

int vt_wcwidth(uint32_t cp)
{
    if (cp == 0)
        return 0;
    if (cp < 0x20 || (cp >= 0x7f && cp < 0xa0))
        return -1;
    if (cp < 0x300)
        return 1;
    if (in_ranges(g_zero_width, (int)(sizeof(g_zero_width) / sizeof(g_zero_width[0])), cp))
        return 0;
    if (in_ranges(g_double_width, (int)(sizeof(g_double_width) / sizeof(g_double_width[0])), cp))
        return 2;
    return 1;
}

/* ---- helpers ------------------------------------------------------------------- */

static inline vt_cell *L(vt *v, int y) { return v->scr + (size_t)y * (size_t)v->cols; }

/* An erased cell: blank, in the current background (bce). */
static inline vt_cell blank_cell(const vt *v)
{
    vt_cell c = {' ', VT_COLOR_DEFAULT, v->c.bg, 0, 0};
    return c;
}

static void fill_cells(vt_cell *p, int n, vt_cell c)
{
    for (int i = 0; i < n; i++)
        p[i] = c;
}

static int P(const vt *v, int i, int def)
{
    return i < v->np && v->p[i] >= 0 ? v->p[i] : def;
}

/* A count: missing or 0 means 1. */
static int N(const vt *v, int i)
{
    int n = P(v, i, 1);
    return n ? n : 1;
}

static void reply(vt *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void reply(vt *v, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if ((size_t)n > sizeof(buf) - 1)
        n = (int)sizeof(buf) - 1;
    if (v->reply_len + (size_t)n > sizeof(v->reply))
        return;   /* nobody reads the replies: drop new ones */
    memcpy(v->reply + v->reply_len, buf, (size_t)n);
    v->reply_len += (size_t)n;
}

/* ---- the scrollback ---------------------------------------------------------- */

static const vt_cell *sb_line(const vt *v, int i)
{
    return v->sb + (size_t)((v->sb_head + i) % v->sb_cap) * (size_t)v->cols;
}

static void sb_push(vt *v, const vt_cell *line)
{
    if (!v->sb_cap)
        return;
    int idx;
    if (v->sb_len < v->sb_cap) {
        idx = (v->sb_head + v->sb_len) % v->sb_cap;
        v->sb_len++;
    } else {
        idx = v->sb_head;
        v->sb_head = (v->sb_head + 1) % v->sb_cap;
    }
    memcpy(v->sb + (size_t)idx * (size_t)v->cols, line, sizeof(vt_cell) * (size_t)v->cols);
    /* A view into the scrollback stays on the lines it shows. */
    if (v->view && v->view < v->sb_len)
        v->view++;
}

int vt_scrollback_lines(const vt *v) { return v->sb_len; }
const vt_cell *vt_scrollback_line(const vt *v, int i)
{
    return i >= 0 && i < v->sb_len ? sb_line(v, i) : NULL;
}

/* ---- scrolling ------------------------------------------------------------------ */

/* Rows top..bot move up by n; with save, the rows leaving the top of the
 * main screen go to the scrollback. */
static void scroll_up(vt *v, int top, int bot, int n, int save)
{
    int h = bot - top + 1;
    if (n <= 0 || h <= 0)
        return;
    if (n > h)
        n = h;
    if (save && top == 0 && v->scr == v->main)
        for (int i = 0; i < n; i++)
            sb_push(v, L(v, i));
    memmove(L(v, top), L(v, top + n), sizeof(vt_cell) * (size_t)(h - n) * (size_t)v->cols);
    vt_cell b = blank_cell(v);
    for (int y = bot - n + 1; y <= bot; y++)
        fill_cells(L(v, y), v->cols, b);
    if (top == 0 && bot == v->rows - 1 && !v->view)
        v->shift += n;
    v->dirty = 1;
}

static void scroll_down(vt *v, int top, int bot, int n)
{
    int h = bot - top + 1;
    if (n <= 0 || h <= 0)
        return;
    if (n > h)
        n = h;
    memmove(L(v, top + n), L(v, top), sizeof(vt_cell) * (size_t)(h - n) * (size_t)v->cols);
    vt_cell b = blank_cell(v);
    for (int y = top; y < top + n; y++)
        fill_cells(L(v, y), v->cols, b);
    if (top == 0 && bot == v->rows - 1 && !v->view)
        v->shift -= n;
    v->dirty = 1;
}

static void index_down(vt *v)
{
    v->c.wrapnext = 0;
    if (v->c.y == v->bot)
        scroll_up(v, v->top, v->bot, 1, 1);
    else if (v->c.y < v->rows - 1)
        v->c.y++;
}

static void index_up(vt *v)
{
    v->c.wrapnext = 0;
    if (v->c.y == v->top)
        scroll_down(v, v->top, v->bot, 1);
    else if (v->c.y > 0)
        v->c.y--;
}

/* ---- the cursor ------------------------------------------------------------------- */

static void move_to(vt *v, int x, int y)
{
    if (x < 0)
        x = 0;
    if (x >= v->cols)
        x = v->cols - 1;
    if (y < 0)
        y = 0;
    if (y >= v->rows)
        y = v->rows - 1;
    v->c.x = x;
    v->c.y = y;
    v->c.wrapnext = 0;
}

/* CUP and VPA: rows count from the top margin in origin mode. */
static void move_origin(vt *v, int x, int y)
{
    if (v->modes & VT_MODE_ORIGIN) {
        y += v->top;
        if (y > v->bot)
            y = v->bot;
    }
    move_to(v, x, y);
}

static void cursor_home(vt *v) { move_origin(v, 0, 0); }

static void default_cursor(vt *v, cursor_t *c)
{
    memset(c, 0, sizeof(*c));
    c->fg = c->bg = VT_COLOR_DEFAULT;
    c->g[0] = c->g[1] = c->g[2] = c->g[3] = 'B';
    (void)v;
}

static void save_cursor(vt *v)
{
    cursor_t *s = &v->saved[v->scr == v->alt];
    *s = v->c;
    s->origin = !!(v->modes & VT_MODE_ORIGIN);
}

static void restore_cursor(vt *v)
{
    cursor_t *s = &v->saved[v->scr == v->alt];
    v->c = *s;
    if (s->origin)
        v->modes |= VT_MODE_ORIGIN;
    else
        v->modes &= ~VT_MODE_ORIGIN;
    if (v->c.x >= v->cols)
        v->c.x = v->cols - 1;
    if (v->c.y >= v->rows)
        v->c.y = v->rows - 1;
    v->dirty = 1;
}

/* ---- cells ----------------------------------------------------------------------- */

/* Cells x0..x1 of a line are about to change: a wide character that only
 * partly overlaps them loses its other half. */
static void clear_wide(vt *v, vt_cell *l, int x0, int x1)
{
    if (x0 > 0 && (l[x0].attr & VT_ATTR_WIDE_CONT)) {
        l[x0 - 1].ch = ' ';
        l[x0 - 1].attr &= (uint16_t)~VT_ATTR_WIDE;
    }
    if (x1 + 1 < v->cols && (l[x1].attr & VT_ATTR_WIDE)) {
        l[x1 + 1].ch = ' ';
        l[x1 + 1].attr &= (uint16_t)~VT_ATTR_WIDE_CONT;
    }
}

static void erase(vt *v, int y, int x0, int x1)
{
    if (x0 < 0)
        x0 = 0;
    if (x1 >= v->cols)
        x1 = v->cols - 1;
    if (x0 > x1 || y < 0 || y >= v->rows)
        return;
    vt_cell *l = L(v, y);
    clear_wide(v, l, x0, x1);
    fill_cells(l + x0, x1 - x0 + 1, blank_cell(v));
    v->dirty = 1;
}

static void insert_cells(vt *v, int n)
{
    vt_cell *l = L(v, v->c.y);
    int x = v->c.x;
    if (n > v->cols - x)
        n = v->cols - x;
    if (n <= 0)
        return;
    if (l[x].attr & VT_ATTR_WIDE_CONT) {   /* splits a wide character */
        l[x - 1].ch = ' ';
        l[x - 1].attr &= (uint16_t)~VT_ATTR_WIDE;
        l[x].ch = ' ';
        l[x].attr &= (uint16_t)~VT_ATTR_WIDE_CONT;
    }
    memmove(l + x + n, l + x, sizeof(vt_cell) * (size_t)(v->cols - x - n));
    fill_cells(l + x, n, blank_cell(v));
    vt_cell *last = &l[v->cols - 1];
    if (last->attr & VT_ATTR_WIDE) {
        last->ch = ' ';
        last->attr &= (uint16_t)~VT_ATTR_WIDE;
    }
    v->dirty = 1;
}

static void delete_cells(vt *v, int n)
{
    vt_cell *l = L(v, v->c.y);
    int x = v->c.x;
    if (n > v->cols - x)
        n = v->cols - x;
    if (n <= 0)
        return;
    if (l[x].attr & VT_ATTR_WIDE_CONT) {
        l[x - 1].ch = ' ';
        l[x - 1].attr &= (uint16_t)~VT_ATTR_WIDE;
    }
    if (x + n < v->cols && (l[x + n].attr & VT_ATTR_WIDE_CONT)) {
        l[x + n].ch = ' ';
        l[x + n].attr &= (uint16_t)~VT_ATTR_WIDE_CONT;
    }
    memmove(l + x, l + x + n, sizeof(vt_cell) * (size_t)(v->cols - x - n));
    fill_cells(l + v->cols - n, n, blank_cell(v));
    v->dirty = 1;
}

static void print_char(vt *v, uint32_t ch)
{
    if (ch < 0x80) {
        uint8_t set = v->c.g[v->c.gl & 3];
        if (set == '0' && ch >= 0x5f && ch <= 0x7e)
            ch = g_dec_graphics[ch - 0x5f];
        else if (set == 'A' && ch == '#')
            ch = 0xa3;
    }
    int w = vt_wcwidth(ch);
    if (w == 0)
        return;    /* combining marks and the like are not drawn */
    if (w < 0) {
        if (ch >= 0x80 && ch < 0xa0)
            return; /* C1 controls, as code points: nothing */
        w = 1;
    }
    if (w > v->cols)
        return;
    if (v->c.wrapnext) {
        v->c.wrapnext = 0;
        if (v->modes & VT_MODE_AUTOWRAP) {
            v->c.x = 0;
            index_down(v);
        }
    }
    if (w == 2 && v->c.x == v->cols - 1) {
        if (v->modes & VT_MODE_AUTOWRAP) {
            erase(v, v->c.y, v->c.x, v->c.x);
            v->c.x = 0;
            index_down(v);
        } else {
            v->c.x = v->cols - 2;
        }
    }
    if (v->modes & VT_MODE_INSERT)
        insert_cells(v, w);
    vt_cell *l = L(v, v->c.y);
    int x = v->c.x;
    clear_wide(v, l, x, x + w - 1);
    uint16_t a = v->c.attr;
    l[x] = (vt_cell){ch, v->c.fg, v->c.bg, (uint16_t)(a | (w == 2 ? VT_ATTR_WIDE : 0)), 0};
    if (w == 2)
        l[x + 1] = (vt_cell){0, v->c.fg, v->c.bg, (uint16_t)(a | VT_ATTR_WIDE_CONT), 0};
    v->last_ch = ch;
    v->dirty = 1;
    if (x + w >= v->cols) {
        v->c.x = v->cols - 1;
        if (v->modes & VT_MODE_AUTOWRAP)
            v->c.wrapnext = 1;
    } else {
        v->c.x = x + w;
    }
}

/* ---- tabs ------------------------------------------------------------------------ */

static void default_tabs(vt *v)
{
    for (int x = 0; x < v->cols; x++)
        v->tabs[x] = x && x % 8 == 0;
}

static void tab_forward(vt *v, int n)
{
    int x = v->c.x;
    while (n-- > 0 && x < v->cols - 1) {
        x++;
        while (x < v->cols - 1 && !v->tabs[x])
            x++;
    }
    if (x != v->c.x) {
        v->c.x = x;
        v->c.wrapnext = 0;
    }
}

static void tab_back(vt *v, int n)
{
    int x = v->c.x;
    while (n-- > 0 && x > 0) {
        x--;
        while (x > 0 && !v->tabs[x])
            x--;
    }
    v->c.x = x;
    v->c.wrapnext = 0;
}

/* ---- screens and resets ---------------------------------------------------------------- */

static void clear_screen(vt *v, vt_cell *scr)
{
    vt_cell b = {' ', VT_COLOR_DEFAULT, VT_COLOR_DEFAULT, 0, 0};
    fill_cells(scr, v->rows * v->cols, b);
}

static void use_alt(vt *v, int on)
{
    if (!!(v->modes & VT_MODE_ALTSCREEN) == !!on)
        return;
    v->scr = on ? v->alt : v->main;
    v->modes ^= VT_MODE_ALTSCREEN;
    v->view = 0;
    v->shift = 0;
    v->dirty = 1;
}

static void soft_reset(vt *v)
{
    v->modes &= ~(VT_MODE_INSERT | VT_MODE_ORIGIN | VT_MODE_APPCURSOR | VT_MODE_APPKEYPAD);
    v->modes |= VT_MODE_CURSOR | VT_MODE_AUTOWRAP;
    v->top = 0;
    v->bot = v->rows - 1;
    v->c.fg = v->c.bg = VT_COLOR_DEFAULT;
    v->c.attr = 0;
    v->c.g[0] = v->c.g[1] = v->c.g[2] = v->c.g[3] = 'B';
    v->c.gl = 0;
    v->c.wrapnext = 0;
    default_cursor(v, &v->saved[0]);
    default_cursor(v, &v->saved[1]);
    v->cursor_style = 0;
    v->dirty = 1;
}

void vt_reset(vt *v)
{
    v->modes = VT_MODE_AUTOWRAP | VT_MODE_CURSOR;
    v->scr = v->main;
    v->top = 0;
    v->bot = v->rows - 1;
    default_cursor(v, &v->c);
    default_cursor(v, &v->saved[0]);
    default_cursor(v, &v->saved[1]);
    clear_screen(v, v->main);
    clear_screen(v, v->alt);
    default_tabs(v);
    v->cursor_style = 0;
    v->last_ch = 0;
    v->state = S_GROUND;
    v->uneed = 0;
    v->view = 0;
    v->shift = 0;
    v->dirty = 1;
}

vt *vt_new(int cols, int rows, int scrollback)
{
    if (cols < 2 || rows < 2)
        return NULL;
    vt *v = calloc(1, sizeof(*v));
    if (!v)
        return NULL;
    v->cols = cols;
    v->rows = rows;
    v->mods = M_NUM;   /* a keyboard's keypad types digits, its LED lit */
    size_t cells = (size_t)cols * (size_t)rows;
    v->main = malloc(sizeof(vt_cell) * cells);
    v->alt = malloc(sizeof(vt_cell) * cells);
    v->tabs = malloc((size_t)cols);
    v->sb_cap = scrollback > 0 ? scrollback : 0;
    v->sb = v->sb_cap ? malloc(sizeof(vt_cell) * (size_t)cols * (size_t)v->sb_cap) : NULL;
    if (!v->main || !v->alt || !v->tabs || (v->sb_cap && !v->sb)) {
        vt_free(v);
        return NULL;
    }
    for (int i = 0; i < 16; i++)
        v->palette[i] = g_base16[i];
    static const uint8_t lv[6] = {0, 95, 135, 175, 215, 255};
    for (int i = 0; i < 216; i++)
        v->palette[16 + i] = (uint32_t)lv[i / 36] << 16 | (uint32_t)lv[i / 6 % 6] << 8 | lv[i % 6];
    for (int i = 0; i < 24; i++) {
        uint32_t g = (uint32_t)(8 + 10 * i);
        v->palette[232 + i] = g << 16 | g << 8 | g;
    }
    vt_reset(v);
    return v;
}

void vt_free(vt *v)
{
    if (!v)
        return;
    free(v->main);
    free(v->alt);
    free(v->tabs);
    free(v->sb);
    free(v->shadow);
    free(v);
}

/* ---- modes ------------------------------------------------------------------------- */

static int mode_bit(int priv, int mode)
{
    if (!priv)
        return mode == 4 ? VT_MODE_INSERT : mode == 20 ? VT_MODE_LNM : 0;
    switch (mode) {
    case 1: return VT_MODE_APPCURSOR;
    case 5: return VT_MODE_REVERSE;
    case 6: return VT_MODE_ORIGIN;
    case 7: return VT_MODE_AUTOWRAP;
    case 9: return VT_MODE_MOUSE_X10;
    case 25: return VT_MODE_CURSOR;
    case 47: case 1047: case 1049: return VT_MODE_ALTSCREEN;
    case 66: return VT_MODE_APPKEYPAD;
    case 1000: return VT_MODE_MOUSE_BTN;
    case 1002: return VT_MODE_MOUSE_DRAG;
    case 1003: return VT_MODE_MOUSE_ANY;
    case 1004: return VT_MODE_FOCUS;
    case 1006: return VT_MODE_MOUSE_SGR;
    case 1007: return VT_MODE_ALTSCROLL;
    case 2004: return VT_MODE_PASTE;
    case 2026: return VT_MODE_SYNC;
    }
    return 0;
}

static void set_mode(vt *v, int priv, int mode, int on)
{
    if (priv && (mode == 47 || mode == 1047 || mode == 1048 || mode == 1049)) {
        if (mode == 1048) {
            if (on)
                save_cursor(v);
            else
                restore_cursor(v);
        } else if (on) {
            if (mode == 1049)
                save_cursor(v);
            use_alt(v, 1);
            if (mode == 1049)
                clear_screen(v, v->alt);
        } else {
            if (mode == 1047 && (v->modes & VT_MODE_ALTSCREEN))
                clear_screen(v, v->alt);
            use_alt(v, 0);
            if (mode == 1049)
                restore_cursor(v);
        }
        v->dirty = 1;
        return;
    }
    int bit = mode_bit(priv, mode);
    if (!bit)
        return;
    if (bit & VT_MODE_MOUSE) {
        v->modes &= ~(uint32_t)VT_MODE_MOUSE;   /* one tracking mode at a time */
        if (on)
            v->modes |= (uint32_t)bit;
        return;
    }
    if (on)
        v->modes |= (uint32_t)bit;
    else
        v->modes &= ~(uint32_t)bit;
    if (bit == VT_MODE_ORIGIN)
        cursor_home(v);
    if (bit == VT_MODE_AUTOWRAP && !on)
        v->c.wrapnext = 0;
    v->dirty = 1;
}

static void report_mode(vt *v, int priv, int mode)
{
    int st;
    if (priv && mode == 1048) {
        st = 1;   /* always "set" in xterm's sense: available */
    } else {
        int bit = mode_bit(priv, mode);
        st = bit ? ((v->modes & (uint32_t)bit) ? 1 : 2) : 0;
        if (priv && (mode == 12 || mode == 3))
            st = 2;
    }
    reply(v, "\033[%s%d;%d$y", priv ? "?" : "", mode, st);
}

/* ---- SGR ----------------------------------------------------------------------------- */

/* 38/48/58: the color after them, in either the ';' or the ':' form.
 * Returns the index of the last parameter used. */
static int ext_color(vt *v, int i, int nsub, uint32_t *out, int *ok)
{
    *ok = 0;
    if (nsub) {
        int kind = P(v, i + 1, -1);
        if (kind == 5 && nsub >= 2) {
            *out = VT_COLOR_INDEX | (uint32_t)(P(v, i + 2, 0) & 255);
            *ok = 1;
        } else if (kind == 2 && nsub >= 4) {
            int o = nsub >= 5 ? i + 3 : i + 2;   /* 38:2:<colorspace>:r:g:b or 38:2:r:g:b */
            *out = VT_COLOR_RGB | (uint32_t)(P(v, o, 0) & 255) << 16 | (uint32_t)(P(v, o + 1, 0) & 255) << 8 |
                   (uint32_t)(P(v, o + 2, 0) & 255);
            *ok = 1;
        }
        return i + nsub;
    }
    int kind = P(v, i + 1, -1);
    if (kind == 5) {
        if (i + 2 < v->np) {
            *out = VT_COLOR_INDEX | (uint32_t)(P(v, i + 2, 0) & 255);
            *ok = 1;
        }
        return i + 2;
    }
    if (kind == 2) {
        if (i + 4 < v->np) {
            *out = VT_COLOR_RGB | (uint32_t)(P(v, i + 2, 0) & 255) << 16 | (uint32_t)(P(v, i + 3, 0) & 255) << 8 |
                   (uint32_t)(P(v, i + 4, 0) & 255);
            *ok = 1;
        }
        return i + 4;
    }
    return i + 1;
}

static void sgr(vt *v)
{
    cursor_t *c = &v->c;
    if (!v->np) {
        c->fg = c->bg = VT_COLOR_DEFAULT;
        c->attr = 0;
        return;
    }
    for (int i = 0; i < v->np; i++) {
        int p = P(v, i, 0);
        int nsub = 0;
        while (i + 1 + nsub < v->np && (v->psub >> (i + 1 + nsub) & 1))
            nsub++;
        uint32_t col;
        int ok;
        switch (p) {
        case 0: c->fg = c->bg = VT_COLOR_DEFAULT; c->attr = 0; break;
        case 1: c->attr |= VT_ATTR_BOLD; break;
        case 2: c->attr |= VT_ATTR_DIM; break;
        case 3: c->attr |= VT_ATTR_ITALIC; break;
        case 4:
            if (nsub && P(v, i + 1, 1) == 0)
                c->attr &= (uint16_t)~VT_ATTR_UNDERLINE;
            else
                c->attr |= VT_ATTR_UNDERLINE;
            break;
        case 5: case 6: c->attr |= VT_ATTR_BLINK; break;
        case 7: c->attr |= VT_ATTR_REVERSE; break;
        case 8: c->attr |= VT_ATTR_INVISIBLE; break;
        case 9: c->attr |= VT_ATTR_STRIKE; break;
        case 21: c->attr |= VT_ATTR_UNDERLINE; break;
        case 22: c->attr &= (uint16_t)~(VT_ATTR_BOLD | VT_ATTR_DIM); break;
        case 23: c->attr &= (uint16_t)~VT_ATTR_ITALIC; break;
        case 24: c->attr &= (uint16_t)~VT_ATTR_UNDERLINE; break;
        case 25: c->attr &= (uint16_t)~VT_ATTR_BLINK; break;
        case 27: c->attr &= (uint16_t)~VT_ATTR_REVERSE; break;
        case 28: c->attr &= (uint16_t)~VT_ATTR_INVISIBLE; break;
        case 29: c->attr &= (uint16_t)~VT_ATTR_STRIKE; break;
        case 38: case 48: case 58:
            i = ext_color(v, i, nsub, &col, &ok);
            if (ok && p == 38)
                c->fg = col;
            else if (ok && p == 48)
                c->bg = col;
            continue;
        case 39: c->fg = VT_COLOR_DEFAULT; break;
        case 49: c->bg = VT_COLOR_DEFAULT; break;
        default:
            if (p >= 30 && p <= 37)
                c->fg = VT_COLOR_INDEX | (uint32_t)(p - 30);
            else if (p >= 40 && p <= 47)
                c->bg = VT_COLOR_INDEX | (uint32_t)(p - 40);
            else if (p >= 90 && p <= 97)
                c->fg = VT_COLOR_INDEX | (uint32_t)(p - 90 + 8);
            else if (p >= 100 && p <= 107)
                c->bg = VT_COLOR_INDEX | (uint32_t)(p - 100 + 8);
            break;
        }
        i += nsub;
    }
}

/* ---- CSI ------------------------------------------------------------------------------- */

static void decaln(vt *v)
{
    vt_cell e = {'E', VT_COLOR_DEFAULT, VT_COLOR_DEFAULT, 0, 0};
    fill_cells(v->scr, v->rows * v->cols, e);
    v->top = 0;
    v->bot = v->rows - 1;
    move_to(v, 0, 0);
    v->dirty = 1;
}

static void csi_dispatch(vt *v, uint8_t f)
{
    cursor_t *c = &v->c;
    int in0 = v->ninter ? v->inter[0] : 0;
    v->dirty = 1;
    if (v->prefix == '?') {
        if (in0 == '$' && f == 'p') {
            report_mode(v, 1, P(v, 0, 0));
            return;
        }
        if (in0)
            return;
        switch (f) {
        case 'h':
        case 'l':
            for (int i = 0; i < v->np; i++)
                set_mode(v, 1, P(v, i, 0), f == 'h');
            break;
        case 'n':
            if (P(v, 0, 0) == 6) {
                int row = c->y + 1 - ((v->modes & VT_MODE_ORIGIN) ? v->top : 0);
                reply(v, "\033[?%d;%dR", row, c->x + 1);
            } else if (P(v, 0, 0) == 15) {
                reply(v, "\033[?13n");
            } else if (P(v, 0, 0) == 26) {
                reply(v, "\033[?27;1;0;0n");
            }
            break;
        case 'J': /* DECSED: no protected cells here */
        case 'K':
            v->prefix = 0;
            csi_dispatch(v, f);
            break;
        }
        return;
    }
    if (v->prefix == '>') {
        if (f == 'c' && !in0)
            reply(v, "\033[>1;10;0c");
        else if (f == 'q' && !in0)
            reply(v, "\033P>|ubuntu-ounce vt 1.0\033\\");
        return;
    }
    if (v->prefix)
        return;     /* '<' and '=': nothing */
    if (in0) {
        if (in0 == ' ' && f == 'q') {
            int s = P(v, 0, 0);
            v->cursor_style = s <= 6 ? s : 0;
        } else if (in0 == '!' && f == 'p') {
            soft_reset(v);
        } else if (in0 == '$' && f == 'p') {
            report_mode(v, 0, P(v, 0, 0));
        }
        return;
    }
    int n = N(v, 0);
    switch (f) {
    case '@': insert_cells(v, n); c->wrapnext = 0; break;
    case 'A': {
        int lim = c->y >= v->top ? v->top : 0;
        move_to(v, c->x, c->y - n < lim ? lim : c->y - n);
        break;
    }
    case 'B':
    case 'e': {
        int lim = c->y <= v->bot ? v->bot : v->rows - 1;
        move_to(v, c->x, c->y + n > lim ? lim : c->y + n);
        break;
    }
    case 'C':
    case 'a': move_to(v, c->x + n, c->y); break;
    case 'D': move_to(v, c->x - n, c->y); break;
    case 'E': {
        int lim = c->y <= v->bot ? v->bot : v->rows - 1;
        move_to(v, 0, c->y + n > lim ? lim : c->y + n);
        break;
    }
    case 'F': {
        int lim = c->y >= v->top ? v->top : 0;
        move_to(v, 0, c->y - n < lim ? lim : c->y - n);
        break;
    }
    case 'G':
    case '`': move_to(v, n - 1, c->y); break;
    case 'H':
    case 'f': move_origin(v, N(v, 1) - 1, n - 1); break;
    case 'I': tab_forward(v, n); break;
    case 'J':
        switch (P(v, 0, 0)) {
        case 0:
            erase(v, c->y, c->x, v->cols - 1);
            for (int y = c->y + 1; y < v->rows; y++)
                erase(v, y, 0, v->cols - 1);
            break;
        case 1:
            for (int y = 0; y < c->y; y++)
                erase(v, y, 0, v->cols - 1);
            erase(v, c->y, 0, c->x);
            break;
        case 2:
            for (int y = 0; y < v->rows; y++)
                erase(v, y, 0, v->cols - 1);
            break;
        case 3:
            v->sb_len = 0;
            v->sb_head = 0;
            v->view = 0;
            break;
        }
        break;
    case 'K':
        switch (P(v, 0, 0)) {
        case 0: erase(v, c->y, c->x, v->cols - 1); break;
        case 1: erase(v, c->y, 0, c->x); break;
        case 2: erase(v, c->y, 0, v->cols - 1); break;
        }
        break;
    case 'L':
        if (c->y >= v->top && c->y <= v->bot) {
            scroll_down(v, c->y, v->bot, n);
            c->x = 0;
            c->wrapnext = 0;
        }
        break;
    case 'M':
        if (c->y >= v->top && c->y <= v->bot) {
            scroll_up(v, c->y, v->bot, n, 0);
            c->x = 0;
            c->wrapnext = 0;
        }
        break;
    case 'P': delete_cells(v, n); c->wrapnext = 0; break;
    case 'S': scroll_up(v, v->top, v->bot, n, 1); break;
    case 'T':
        if (v->np <= 1)
            scroll_down(v, v->top, v->bot, n);
        break;
    case 'X': erase(v, c->y, c->x, c->x + n - 1); c->wrapnext = 0; break;
    case 'Z': tab_back(v, n); break;
    case 'b':
        if (v->last_ch)
            for (int i = 0; i < n && i < 65536; i++)
                print_char(v, v->last_ch);
        break;
    case 'c':
        if (P(v, 0, 0) == 0)
            reply(v, "\033[?62;22c");
        break;
    case 'd': move_origin(v, c->x, n - 1); break;
    case 'g':
        if (P(v, 0, 0) == 0)
            v->tabs[c->x] = 0;
        else if (P(v, 0, 0) == 3)
            memset(v->tabs, 0, (size_t)v->cols);
        break;
    case 'h':
    case 'l':
        for (int i = 0; i < v->np; i++)
            set_mode(v, 0, P(v, i, 0), f == 'h');
        break;
    case 'm': sgr(v); break;
    case 'n':
        if (P(v, 0, 0) == 5) {
            reply(v, "\033[0n");
        } else if (P(v, 0, 0) == 6) {
            int row = c->y + 1 - ((v->modes & VT_MODE_ORIGIN) ? v->top : 0);
            reply(v, "\033[%d;%dR", row, c->x + 1);
        }
        break;
    case 'r': {
        int t = P(v, 0, 1), b = P(v, 1, v->rows);
        if (t < 1)
            t = 1;
        if (b > v->rows || b < 1)
            b = v->rows;
        if (t < b) {
            v->top = t - 1;
            v->bot = b - 1;
            cursor_home(v);
        }
        break;
    }
    case 's': save_cursor(v); break;
    case 'u': restore_cursor(v); break;
    case 't':
        switch (P(v, 0, 0)) {
        case 14: reply(v, "\033[4;%d;%dt", v->rows * VT_CELL_H, v->cols * VT_CELL_W); break;
        case 16: reply(v, "\033[6;%d;%dt", VT_CELL_H, VT_CELL_W); break;
        case 18: reply(v, "\033[8;%d;%dt", v->rows, v->cols); break;
        case 19: reply(v, "\033[9;%d;%dt", v->rows, v->cols); break;
        }
        break;
    }
}

/* ---- OSC ------------------------------------------------------------------------------ */

static void color_reply(vt *v, const char *what, uint32_t rgb, int bel)
{
    unsigned r = rgb >> 16 & 255, g = rgb >> 8 & 255, b = rgb & 255;
    reply(v, "\033]%s;rgb:%02x%02x/%02x%02x/%02x%02x%s", what, r, r, g, g, b, b, bel ? "\a" : "\033\\");
}

static void osc_end(vt *v, int bel)
{
    v->osc[v->osc_len] = 0;
    v->state = S_GROUND;
    char *s = v->osc;
    int n = atoi(s);
    char *arg = strchr(s, ';');
    if (!arg)
        return;
    arg++;
    if ((n == 10 || n == 11 || n == 12) && !strcmp(arg, "?")) {
        char what[4];
        snprintf(what, sizeof(what), "%d", n);
        color_reply(v, what, n == 11 ? DEF_BG : DEF_FG, bel);
    } else if (n == 4) {
        /* 4;index;? pairs */
        while (arg && *arg) {
            int idx = atoi(arg);
            char *q = strchr(arg, ';');
            if (!q)
                break;
            q++;
            if (q[0] == '?' && (q[1] == ';' || !q[1]) && idx >= 0 && idx < 256) {
                char what[16];
                snprintf(what, sizeof(what), "4;%d", idx);
                color_reply(v, what, v->palette[idx], bel);
            }
            arg = strchr(q, ';');
            if (arg)
                arg++;
        }
    }
    /* Titles (0, 1, 2), the working directory (7), hyperlinks (8), the
     * clipboard (52) and the rest: accepted and ignored. */
}

/* ---- the parser ------------------------------------------------------------------------ */

static void control(vt *v, uint8_t b)
{
    switch (b) {
    case 0x08:
        if (v->c.x > 0)
            v->c.x--;
        v->c.wrapnext = 0;
        break;
    case 0x09: tab_forward(v, 1); break;
    case 0x0a:
    case 0x0b:
    case 0x0c:
        index_down(v);
        if (v->modes & VT_MODE_LNM)
            v->c.x = 0;
        break;
    case 0x0d:
        v->c.x = 0;
        v->c.wrapnext = 0;
        break;
    case 0x0e: v->c.gl = 1; break;
    case 0x0f: v->c.gl = 0; break;
    }
}

static void ground_byte(vt *v, uint8_t b)
{
    if (b < 0x80) {
        if (v->uneed) {
            v->uneed = 0;
            print_char(v, 0xfffd);
        }
        print_char(v, b);
        return;
    }
    if (b < 0xc0) {
        if (!v->uneed) {
            print_char(v, 0xfffd);
            return;
        }
        v->ucp = v->ucp << 6 | (b & 0x3f);
        if (--v->uneed == 0) {
            uint32_t cp = v->ucp;
            if (cp < v->umin || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
                cp = 0xfffd;
            print_char(v, cp);
        }
        return;
    }
    if (v->uneed) {
        v->uneed = 0;
        print_char(v, 0xfffd);
    }
    if (b < 0xe0) {
        v->ucp = b & 0x1f;
        v->uneed = 1;
        v->umin = 0x80;
    } else if (b < 0xf0) {
        v->ucp = b & 0x0f;
        v->uneed = 2;
        v->umin = 0x800;
    } else if (b < 0xf8) {
        v->ucp = b & 0x07;
        v->uneed = 3;
        v->umin = 0x10000;
    } else {
        print_char(v, 0xfffd);
    }
}

static void csi_start(vt *v)
{
    v->np = 0;
    v->psub = 0;
    v->p[0] = -1;
    v->prefix = 0;
    v->ninter = 0;
    v->state = S_CSI;
}

static void designate(vt *v, int g, uint8_t f)
{
    v->c.g[g & 3] = f == '0' ? '0' : f == 'A' ? 'A' : 'B';
}

static void esc_dispatch(vt *v, uint8_t b)
{
    v->state = S_GROUND;
    if (v->ninter) {
        switch (v->inter[0]) {
        case '(': designate(v, 0, b); break;
        case ')': case '-': designate(v, 1, b); break;
        case '*': case '.': designate(v, 2, b); break;
        case '+': case '/': designate(v, 3, b); break;
        case '#': if (b == '8') decaln(v); break;
        }
        return;
    }
    v->dirty = 1;
    switch (b) {
    case '[': csi_start(v); break;
    case ']': v->osc_len = 0; v->state = S_OSC; break;
    case 'P': case 'X': case '^': case '_': v->state = S_STR; break;
    case '7': save_cursor(v); break;
    case '8': restore_cursor(v); break;
    case 'D': index_down(v); break;
    case 'E': v->c.x = 0; index_down(v); break;
    case 'H': v->tabs[v->c.x] = 1; break;
    case 'M': index_up(v); break;
    case 'c': vt_reset(v); break;
    case '=': v->modes |= VT_MODE_APPKEYPAD; break;
    case '>': v->modes &= ~(uint32_t)VT_MODE_APPKEYPAD; break;
    case 'Z': reply(v, "\033[?62;22c"); break;
    case 'n': v->c.gl = 2; break;
    case 'o': v->c.gl = 3; break;
    }
}

void vt_write(vt *v, const void *buf, size_t len)
{
    const uint8_t *s = buf;
    if (len)
        v->dirty = 1;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = s[i];
        switch (v->state) {
        case S_OSC:
            if (b == 0x07) {
                osc_end(v, 1);
            } else if (b == 0x1b) {
                v->state = S_OSC_ESC;
            } else if (b == 0x18 || b == 0x1a) {
                v->state = S_GROUND;
            } else if (b >= 0x20 && v->osc_len < (int)sizeof(v->osc) - 1) {
                v->osc[v->osc_len++] = (char)b;
            }
            continue;
        case S_OSC_ESC:
            osc_end(v, 0);
            if (b == '\\')
                continue;
            v->state = S_ESC;   /* ESC began something else */
            v->ninter = 0;
            if (b >= 0x20 && b <= 0x2f) {
                v->inter[0] = (char)b;
                v->ninter = 1;
                v->state = S_ESC_INTER;
            } else if (b >= 0x30 && b < 0x7f) {
                esc_dispatch(v, b);
            } else {
                v->state = S_GROUND;
            }
            continue;
        case S_STR:
            if (b == 0x1b)
                v->state = S_STR_ESC;
            else if (b == 0x18 || b == 0x1a)
                v->state = S_GROUND;
            continue;
        case S_STR_ESC:
            v->state = b == '\\' ? S_GROUND : b == 0x1b ? S_STR_ESC : S_STR;
            continue;
        }
        if (b < 0x20 || b == 0x7f) {
            if (b == 0x1b) {
                if (v->uneed) {
                    v->uneed = 0;
                    print_char(v, 0xfffd);
                }
                v->state = S_ESC;
                v->ninter = 0;
            } else if (b == 0x18 || b == 0x1a) {
                v->state = S_GROUND;
            } else if (b != 0x7f) {
                if (v->uneed) {
                    v->uneed = 0;
                    print_char(v, 0xfffd);
                }
                control(v, b);   /* C0 controls act even inside a sequence */
            }
            continue;
        }
        switch (v->state) {
        case S_GROUND:
            ground_byte(v, b);
            break;
        case S_ESC:
            if (b >= 0x80) {
                v->state = S_GROUND;
                ground_byte(v, b);
            } else if (b >= 0x20 && b <= 0x2f) {
                v->inter[0] = (char)b;
                v->ninter = 1;
                v->state = S_ESC_INTER;
            } else {
                esc_dispatch(v, b);
            }
            break;
        case S_ESC_INTER:
            if (b >= 0x80) {
                v->state = S_GROUND;
                ground_byte(v, b);
            } else if (b >= 0x20 && b <= 0x2f) {
                if (v->ninter < 4)
                    v->inter[v->ninter++] = (char)b;
            } else {
                esc_dispatch(v, b);
            }
            break;
        case S_CSI:
            if (b >= '0' && b <= '9') {
                if (!v->np)
                    v->np = 1;
                int *q = &v->p[v->np - 1];
                if (*q < 0)
                    *q = 0;
                if (*q < 100000)
                    *q = *q * 10 + (b - '0');
            } else if (b == ';' || b == ':') {
                if (!v->np)
                    v->np = 1;
                if (v->np < MAXP) {
                    v->p[v->np] = -1;
                    if (b == ':')
                        v->psub |= 1u << v->np;
                    v->np++;
                }
            } else if (b >= '<' && b <= '?') {
                if (!v->np && !v->prefix)
                    v->prefix = (char)b;
                else
                    v->state = S_CSI_IGNORE;
            } else if (b >= 0x20 && b <= 0x2f) {
                v->inter[0] = (char)b;
                v->ninter = 1;
                v->state = S_CSI_INTER;
            } else if (b >= 0x40 && b <= 0x7e) {
                v->state = S_GROUND;
                csi_dispatch(v, b);
            } else {
                v->state = b >= 0x80 ? S_GROUND : S_CSI_IGNORE;
            }
            break;
        case S_CSI_INTER:
            if (b >= 0x20 && b <= 0x2f) {
                if (v->ninter < 4)
                    v->inter[v->ninter++] = (char)b;
            } else if (b >= 0x40 && b <= 0x7e) {
                v->state = S_GROUND;
                csi_dispatch(v, b);
            } else {
                v->state = b >= 0x80 ? S_GROUND : S_CSI_IGNORE;
            }
            break;
        case S_CSI_IGNORE:
            if ((b >= 0x40 && b <= 0x7e) || b >= 0x80)
                v->state = S_GROUND;
            break;
        }
    }
}

size_t vt_take_reply(vt *v, char *buf, size_t len)
{
    size_t n = v->reply_len < len ? v->reply_len : len;
    memcpy(buf, v->reply, n);
    memmove(v->reply, v->reply + n, v->reply_len - n);
    v->reply_len -= n;
    return n;
}

int vt_take_request(vt *v)
{
    int r = v->request;
    v->request = 0;
    return r;
}

/* ---- the log --------------------------------------------------------------------------- */

static int line_blank(const vt *v, const vt_cell *l)
{
    for (int x = 0; x < v->cols; x++)
        if (l[x].ch != ' ' || (l[x].attr & (VT_ATTR_WIDE | VT_ATTR_WIDE_CONT)))
            return 0;
    return 1;
}

/* Lays text out into rows of cells, calling put for each finished row. */
static void log_rows(vt *v, const char *text, uint32_t rgb, void (*put)(vt *v, const vt_cell *row, void *arg),
                     void *arg)
{
    vt_cell *row = malloc(sizeof(vt_cell) * (size_t)v->cols);
    if (!row)
        return;
    vt_cell b = {' ', VT_COLOR_DEFAULT, VT_COLOR_DEFAULT, 0, 0};
    fill_cells(row, v->cols, b);
    int x = 0, any = 0;
    const uint8_t *s = (const uint8_t *)text;
    while (*s) {
        uint32_t cp = *s++;
        if (cp >= 0x80) {
            int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : cp >= 0xc0 ? 1 : 0;
            cp &= more == 3 ? 0x07 : more == 2 ? 0x0f : 0x1f;
            if (!more)
                cp = 0xfffd;
            for (; more && (*s & 0xc0) == 0x80; more--)
                cp = cp << 6 | (*s++ & 0x3f);
            if (more)
                cp = 0xfffd;
        }
        if (cp == '\n') {
            put(v, row, arg);
            fill_cells(row, v->cols, b);
            x = 0;
            any = 0;
            continue;
        }
        if (cp == '\t')
            cp = ' ';
        int w = vt_wcwidth(cp);
        if (w <= 0)
            continue;
        if (x + w > v->cols) {
            put(v, row, arg);
            fill_cells(row, v->cols, b);
            x = 0;
        }
        row[x] = (vt_cell){cp, VT_COLOR_RGB | (rgb & 0xffffff), VT_COLOR_DEFAULT, (uint16_t)(w == 2 ? VT_ATTR_WIDE : 0), 0};
        if (w == 2)
            row[x + 1] = (vt_cell){0, VT_COLOR_RGB | (rgb & 0xffffff), VT_COLOR_DEFAULT, VT_ATTR_WIDE_CONT, 0};
        x += w;
        any = 1;
    }
    if (any || x)
        put(v, row, arg);
    free(row);
}

/* One log row onto the screen v->scr whose cursor is *c: on the cursor's
 * row when it is empty and the cursor at its start (the cursor moves down,
 * as if the row had been printed), else inserted above the cursor's row,
 * so that a prompt being edited stays where its program thinks it is (on
 * the top row, the rows from the cursor's down make room, the cursor with
 * them: a program that moves its cursor relatively still finds its line). */
static void log_put(vt *v, const vt_cell *row, void *arg)
{
    cursor_t *c = arg;
    int cols = v->cols;
    if (c->x == 0 && !c->wrapnext && line_blank(v, L(v, c->y))) {
        memcpy(L(v, c->y), row, sizeof(vt_cell) * (size_t)cols);
        if (c->y == v->rows - 1) {
            if (v->scr == v->main)
                sb_push(v, L(v, 0));
            memmove(L(v, 0), L(v, 1), sizeof(vt_cell) * (size_t)(v->rows - 1) * (size_t)cols);
            vt_cell b = {' ', VT_COLOR_DEFAULT, VT_COLOR_DEFAULT, 0, 0};
            fill_cells(L(v, v->rows - 1), cols, b);
            if (!v->view)
                v->shift++;
        } else {
            c->y++;
        }
    } else if (c->y > 0) {
        if (v->scr == v->main)
            sb_push(v, L(v, 0));
        memmove(L(v, 0), L(v, 1), sizeof(vt_cell) * (size_t)(c->y - 1) * (size_t)cols);
        memcpy(L(v, c->y - 1), row, sizeof(vt_cell) * (size_t)cols);
    } else {
        memmove(L(v, 1), L(v, 0), sizeof(vt_cell) * (size_t)(v->rows - 1) * (size_t)cols);
        memcpy(L(v, 0), row, sizeof(vt_cell) * (size_t)cols);
        c->y = 1;
    }
    v->dirty = 1;
}

void vt_log(vt *v, const char *text, uint32_t rgb)
{
    if (v->modes & VT_MODE_ALTSCREEN) {
        /* A full-screen program owns the screen: the main screen gets the
         * lines, above where its cursor was saved; they show after. */
        vt_cell *keep = v->scr;
        int view = v->view, shift = v->shift;
        v->scr = v->main;
        log_rows(v, text, rgb, log_put, &v->saved[0]);
        v->scr = keep;
        v->view = view;
        v->shift = shift;
        return;
    }
    log_rows(v, text, rgb, log_put, &v->c);
}

/* ---- input ---------------------------------------------------------------------------- */

static const char g_keys[128][2] = {
    [LXK_1] = {'1', '!'}, [LXK_2] = {'2', '@'}, [LXK_3] = {'3', '#'}, [LXK_4] = {'4', '$'},
    [LXK_5] = {'5', '%'}, [LXK_6] = {'6', '^'}, [LXK_7] = {'7', '&'}, [LXK_8] = {'8', '*'},
    [LXK_9] = {'9', '('}, [LXK_0] = {'0', ')'}, [LXK_MINUS] = {'-', '_'}, [LXK_EQUAL] = {'=', '+'},
    [LXK_Q] = {'q', 'Q'}, [LXK_W] = {'w', 'W'}, [LXK_E] = {'e', 'E'}, [LXK_R] = {'r', 'R'},
    [LXK_T] = {'t', 'T'}, [LXK_Y] = {'y', 'Y'}, [LXK_U] = {'u', 'U'}, [LXK_I] = {'i', 'I'},
    [LXK_O] = {'o', 'O'}, [LXK_P] = {'p', 'P'}, [LXK_LEFTBRACE] = {'[', '{'}, [LXK_RIGHTBRACE] = {']', '}'},
    [LXK_A] = {'a', 'A'}, [LXK_S] = {'s', 'S'}, [LXK_D] = {'d', 'D'}, [LXK_F] = {'f', 'F'},
    [LXK_G] = {'g', 'G'}, [LXK_H] = {'h', 'H'}, [LXK_J] = {'j', 'J'}, [LXK_K] = {'k', 'K'},
    [LXK_L] = {'l', 'L'}, [LXK_SEMICOLON] = {';', ':'}, [LXK_APOSTROPHE] = {'\'', '"'},
    [LXK_GRAVE] = {'`', '~'}, [LXK_BACKSLASH] = {'\\', '|'}, [LXK_Z] = {'z', 'Z'}, [LXK_X] = {'x', 'X'},
    [LXK_C] = {'c', 'C'}, [LXK_V] = {'v', 'V'}, [LXK_B] = {'b', 'B'}, [LXK_N] = {'n', 'N'},
    [LXK_M] = {'m', 'M'}, [LXK_COMMA] = {',', '<'}, [LXK_DOT] = {'.', '>'}, [LXK_SLASH] = {'/', '?'},
    [LXK_SPACE] = {' ', ' '}, [LXK_102ND] = {'\\', '|'}, [LXK_KPASTERISK] = {'*', '*'},
    [LXK_KP7] = {'7', '7'}, [LXK_KP8] = {'8', '8'}, [LXK_KP9] = {'9', '9'}, [LXK_KPMINUS] = {'-', '-'},
    [LXK_KP4] = {'4', '4'}, [LXK_KP5] = {'5', '5'}, [LXK_KP6] = {'6', '6'}, [LXK_KPPLUS] = {'+', '+'},
    [LXK_KP1] = {'1', '1'}, [LXK_KP2] = {'2', '2'}, [LXK_KP3] = {'3', '3'}, [LXK_KP0] = {'0', '0'},
    [LXK_KPDOT] = {'.', '.'}, [LXK_KPSLASH] = {'/', '/'}, [LXK_KPEQUAL] = {'=', '='}, [LXK_KPCOMMA] = {',', ','},
};

/* The control character Ctrl+c types, or -1. */
static int ctrl_char(uint32_t c)
{
    if (c >= 'a' && c <= 'z')
        return (int)(c - 'a' + 1);
    if (c >= 'A' && c <= 'Z')
        return (int)(c - 'A' + 1);
    switch (c) {
    case '@': case ' ': case '2': case '`': return 0;
    case '[': case '3': case '{': return 27;
    case '\\': case '4': case '|': return 28;
    case ']': case '5': case '}': return 29;
    case '^': case '6': case '~': return 30;
    case '_': case '7': case '/': case '-': return 31;
    case '?': case '8': return 127;
    }
    return -1;
}

static int put_utf8(char *o, uint32_t cp)
{
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xc0 | cp >> 6);
        o[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xe0 | cp >> 12);
        o[1] = (char)(0x80 | (cp >> 6 & 0x3f));
        o[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    o[0] = (char)(0xf0 | cp >> 18);
    o[1] = (char)(0x80 | (cp >> 12 & 0x3f));
    o[2] = (char)(0x80 | (cp >> 6 & 0x3f));
    o[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

/* A typed character with the modifiers held. */
static int type_char(vt *v, uint32_t cp, char *out)
{
    int n = 0;
    if (v->mods & M_ALT)
        out[n++] = 0x1b;
    if (v->mods & M_CTRL) {
        int cc = ctrl_char(cp);
        if (cc >= 0) {
            out[n++] = (char)cc;
            return n;
        }
    }
    return n + put_utf8(out + n, cp);
}

static int mods_param(const vt *v)
{
    return 1 + ((v->mods & M_SHIFT) ? 1 : 0) + ((v->mods & M_ALT) ? 2 : 0) + ((v->mods & M_CTRL) ? 4 : 0);
}

/* Cursor keys and the ones xterm sends like them (Home, End, F1-F4). */
static int key_ss3(vt *v, char final, int app, char *out)
{
    int m = mods_param(v);
    if (m > 1)
        return sprintf(out, "\033[1;%d%c", m, final);
    return sprintf(out, app ? "\033O%c" : "\033[%c", final);
}

static int key_tilde(vt *v, int num, char *out)
{
    int m = mods_param(v);
    return m > 1 ? sprintf(out, "\033[%d;%d~", num, m) : sprintf(out, "\033[%d~", num);
}

static int mouse_report(vt *v, int btn, int col, int row, int release, char *out)
{
    if (v->modes & VT_MODE_MOUSE_SGR)
        return sprintf(out, "\033[<%d;%d;%d%c", btn, col + 1, row + 1, release ? 'm' : 'M');
    if (release && (v->modes & VT_MODE_MOUSE_X10))
        return 0;
    if (col > 222 || row > 222)
        return 0;
    int b = release ? 3 : btn;
    if (v->modes & VT_MODE_MOUSE_X10)
        b &= 3;
    out[0] = 0x1b;
    out[1] = '[';
    out[2] = 'M';
    out[3] = (char)(32 + b);
    out[4] = (char)(33 + col);
    out[5] = (char)(33 + row);
    return 6;
}

static void cell_of(const vt *v, int px, int py, int *col, int *row)
{
    int c = px / VT_CELL_W, r = py / VT_CELL_H;
    *col = c < 0 ? 0 : c >= v->cols ? v->cols - 1 : c;
    *row = r < 0 ? 0 : r >= v->rows ? v->rows - 1 : r;
}

/* Lines of scrolling: through the scrollback, or (a full-screen program
 * that does not take the mouse) as cursor keys. */
static int scroll_lines(vt *v, int lines, char *out, size_t len)
{
    if (v->modes & VT_MODE_MOUSE) {
        int n = 0;
        for (int i = 0; i < (lines < 0 ? -lines : lines) && i < 8 && n + 16 < (int)len; i++)
            n += mouse_report(v, lines > 0 ? 64 : 65, v->mouse_col, v->mouse_row, 0, out + n);
        return n;
    }
    if (v->modes & VT_MODE_ALTSCREEN) {
        int n = 0;
        int app = !!(v->modes & VT_MODE_APPCURSOR);
        for (int i = 0; i < (lines < 0 ? -lines : lines) && i < 8 && n + 8 < (int)len; i++)
            n += sprintf(out + n, app ? "\033O%c" : "\033[%c", lines > 0 ? 'A' : 'B');
        return n;
    }
    vt_scroll_view(v, lines);
    return 0;
}

/* A mouse button (a USB mouse's, a stick's click): a report at the
 * pointer's cell for a program that asked for the mouse, else nothing. */
static int mouse_button(vt *v, int code, int value, char *out)
{
    int b = code == LXK_BTN_LEFT ? 0 : code == LXK_BTN_MIDDLE ? 1 : 2;
    if (value == 2)
        return 0;
    if (value)
        v->ptr_buttons |= 1 << b;
    else
        v->ptr_buttons &= ~(1 << b);
    if (!(v->modes & VT_MODE_MOUSE))
        return 0;
    if (!v->ptr_shown) {
        v->ptr_shown = 1;
        v->dirty = 1;
    }
    cell_of(v, v->ptr_x, v->ptr_y, &v->mouse_col, &v->mouse_row);
    return mouse_report(v, b, v->mouse_col, v->mouse_row, !value, out);
}

/* The mouse moved: the pointer follows (shown while a program takes the
 * mouse), with a motion report when the program asked for those (1002
 * while a button is held, 1003 always) and the cell changed. */
static int mouse_move(vt *v, int dx, int dy, char *out)
{
    int w = v->cols * VT_CELL_W, h = v->rows * VT_CELL_H;
    int ocol, orow;
    cell_of(v, v->ptr_x, v->ptr_y, &ocol, &orow);
    v->ptr_x += dx;
    v->ptr_y += dy;
    v->ptr_x = v->ptr_x < 0 ? 0 : v->ptr_x >= w ? w - 1 : v->ptr_x;
    v->ptr_y = v->ptr_y < 0 ? 0 : v->ptr_y >= h ? h - 1 : v->ptr_y;
    if (!(v->modes & VT_MODE_MOUSE)) {
        v->ptr_shown = 0;
        return 0;
    }
    int col, row;
    cell_of(v, v->ptr_x, v->ptr_y, &col, &row);
    if (!v->ptr_shown || col != ocol || row != orow) {
        v->ptr_shown = 1;
        v->dirty = 1;
    }
    if (col == v->mouse_col && row == v->mouse_row)
        return 0;
    v->mouse_col = col;
    v->mouse_row = row;
    if ((v->modes & VT_MODE_MOUSE_ANY) || ((v->modes & VT_MODE_MOUSE_DRAG) && v->ptr_buttons)) {
        int b = v->ptr_buttons & 1 ? 0 : v->ptr_buttons & 2 ? 1 : v->ptr_buttons & 4 ? 2 : 3;
        return mouse_report(v, 32 + b, col, row, 0, out);
    }
    return 0;
}

/* The keypad with Num Lock off: the editing keys printed under its digits. */
static int keypad_edit(int code)
{
    switch (code) {
    case LXK_KP7: return LXK_HOME;
    case LXK_KP8: return LXK_UP;
    case LXK_KP9: return LXK_PAGEUP;
    case LXK_KP4: return LXK_LEFT;
    case LXK_KP6: return LXK_RIGHT;
    case LXK_KP1: return LXK_END;
    case LXK_KP2: return LXK_DOWN;
    case LXK_KP3: return LXK_PAGEDOWN;
    case LXK_KP0: return LXK_INSERT;
    case LXK_KPDOT: return LXK_DELETE;
    }
    return 0;
}

static int key_event(vt *v, int code, int value, char *out, size_t len)
{
    int bit = 0;
    switch (code) {
    case LXK_LEFTSHIFT: bit = M_LSHIFT; break;
    case LXK_RIGHTSHIFT: bit = M_RSHIFT; break;
    case LXK_LEFTCTRL: bit = M_LCTRL; break;
    case LXK_RIGHTCTRL: bit = M_RCTRL; break;
    case LXK_LEFTALT: bit = M_LALT; break;
    case LXK_RIGHTALT: bit = M_RALT; break;
    case LXK_LEFTMETA: bit = M_LMETA; break;
    case LXK_RIGHTMETA: bit = M_RMETA; break;
    }
    if (bit) {
        if (value)
            v->mods |= bit;
        else
            v->mods &= ~bit;
        return 0;
    }
    if (code == LXK_CAPSLOCK) {
        if (value == 1)
            v->mods ^= M_CAPS;
        return 0;
    }
    if (code == LXK_BTN_TOUCH) {
        if (value == 1) {
            v->touch = 1;
            v->touch_x0 = v->touch_x;
            v->touch_y0 = v->touch_y;
            v->touch_moved = 0;
            v->touch_steps = 0;
            if (v->modes & VT_MODE_MOUSE) {
                cell_of(v, v->touch_x, v->touch_y, &v->mouse_col, &v->mouse_row);
                return mouse_report(v, 0, v->mouse_col, v->mouse_row, 0, out);
            }
        } else if (value == 0 && v->touch) {
            v->touch = 0;
            if (v->modes & VT_MODE_MOUSE)
                return mouse_report(v, 0, v->mouse_col, v->mouse_row, 1, out);
            if (!v->touch_moved)
                v->request |= VT_REQUEST_KEYBOARD;
        }
        return 0;
    }
    if (code == LXK_NUMLOCK || code == LXK_SCROLLLOCK) {
        if (value == 1)
            v->mods ^= code == LXK_NUMLOCK ? M_NUM : M_SCROLL;
        return 0;
    }
    if (code == LXK_BTN_LEFT || code == LXK_BTN_MIDDLE || code == LXK_BTN_RIGHT)
        return mouse_button(v, code, value, out);
    if (code >= 0x100 || value == 0)
        return 0;   /* other buttons; releases */
    if (!(v->mods & M_NUM)) {
        int ed = keypad_edit(code);
        if (ed)
            return key_event(v, ed, value, out, len);
        if (code == LXK_KP5) {
            v->view = 0;
            return sprintf(out, "\033[E");   /* xterm's KP_Begin */
        }
    }
    int app = !!(v->modes & VT_MODE_APPCURSOR);
    int shift = !!(v->mods & M_SHIFT);
    int n = 0;
    switch (code) {
    case LXK_ENTER:
    case LXK_KPENTER:
        if (code == LXK_KPENTER && (v->modes & VT_MODE_APPKEYPAD)) {
            n = sprintf(out, "\033OM");   /* DECKPAM: the keypad's own Enter */
            break;
        }
        if (v->mods & M_ALT)
            out[n++] = 0x1b;
        out[n++] = '\r';
        break;
    case LXK_BACKSPACE:
        if (v->mods & M_ALT)
            out[n++] = 0x1b;
        out[n++] = (v->mods & M_CTRL) ? 0x08 : 0x7f;
        break;
    case LXK_TAB:
        n = shift ? sprintf(out, "\033[Z") : (out[0] = '\t', 1);
        break;
    case LXK_ESC: out[n++] = 0x1b; break;
    case LXK_UP: n = key_ss3(v, 'A', app, out); break;
    case LXK_DOWN: n = key_ss3(v, 'B', app, out); break;
    case LXK_RIGHT: n = key_ss3(v, 'C', app, out); break;
    case LXK_LEFT: n = key_ss3(v, 'D', app, out); break;
    case LXK_HOME: n = key_ss3(v, 'H', app, out); break;
    case LXK_END: n = key_ss3(v, 'F', app, out); break;
    case LXK_F1: n = key_ss3(v, 'P', 1, out); break;
    case LXK_F2: n = key_ss3(v, 'Q', 1, out); break;
    case LXK_F3: n = key_ss3(v, 'R', 1, out); break;
    case LXK_F4: n = key_ss3(v, 'S', 1, out); break;
    case LXK_INSERT: n = key_tilde(v, 2, out); break;
    case LXK_DELETE: n = key_tilde(v, 3, out); break;
    case LXK_PAGEUP:
    case LXK_PAGEDOWN:
        if (shift && !(v->modes & VT_MODE_ALTSCREEN)) {
            vt_scroll_view(v, (code == LXK_PAGEUP ? 1 : -1) * (v->rows - 1));
            return 0;
        }
        n = key_tilde(v, code == LXK_PAGEUP ? 5 : 6, out);
        break;
    case LXK_F5: n = key_tilde(v, 15, out); break;
    case LXK_F6: n = key_tilde(v, 17, out); break;
    case LXK_F7: n = key_tilde(v, 18, out); break;
    case LXK_F8: n = key_tilde(v, 19, out); break;
    case LXK_F9: n = key_tilde(v, 20, out); break;
    case LXK_F10: n = key_tilde(v, 21, out); break;
    case LXK_F11: n = key_tilde(v, 23, out); break;
    case LXK_F12: n = key_tilde(v, 24, out); break;
    default:
        if (code < 128 && g_keys[code][0]) {
            char ch = g_keys[code][shift];
            if ((v->mods & M_CAPS) && ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')))
                ch ^= 0x20;
            n = type_char(v, (uint8_t)ch, out);
        }
        break;
    }
    (void)len;
    if (n)
        v->view = 0;
    return n;
}

int vt_input(vt *v, int type, int code, int value, char *out, size_t len)
{
    if (len < 64)
        return 0;
    switch (type) {
    case DISPLAY_EV_KEY:
        return key_event(v, code, value, out, len);
    case DISPLAY_EV_TEXT: {
        uint32_t cp = (uint32_t)value;
        if (cp == '\n')
            cp = '\r';
        if (cp > 0x10ffff)
            return 0;
        v->view = 0;
        return type_char(v, cp, out);
    }
    case DISPLAY_EV_REL:
        if (code == LXK_REL_WHEEL && value)
            return scroll_lines(v, value, out, len);
        if (code == LXK_REL_HWHEEL && value && (v->modes & VT_MODE_MOUSE)) {
            /* The sideways wheel: buttons 6 and 7 (left, right), as xterm's. */
            int n = 0;
            for (int i = 0; i < (value < 0 ? -value : value) && i < 8 && n + 16 < (int)len; i++)
                n += mouse_report(v, value < 0 ? 66 : 67, v->mouse_col, v->mouse_row, 0, out + n);
            return n;
        }
        if (code == LXK_REL_X || code == LXK_REL_Y)
            return mouse_move(v, code == LXK_REL_X ? value : 0, code == LXK_REL_Y ? value : 0, out);
        return 0;
    case DISPLAY_EV_ABS:
        if (code == LXK_ABS_X || code == LXK_ABS_MT_POSITION_X)
            v->touch_x = value;
        else if (code == LXK_ABS_Y || code == LXK_ABS_MT_POSITION_Y)
            v->touch_y = value;
        else
            return 0;
        if (!v->touch)
            return 0;
        if (v->modes & VT_MODE_MOUSE) {
            int col, row;
            cell_of(v, v->touch_x, v->touch_y, &col, &row);
            if ((col != v->mouse_col || row != v->mouse_row) && (v->modes & (VT_MODE_MOUSE_DRAG | VT_MODE_MOUSE_ANY))) {
                v->mouse_col = col;
                v->mouse_row = row;
                return mouse_report(v, 32, col, row, 0, out);
            }
            return 0;
        }
        {
            int dx = v->touch_x - v->touch_x0, dy = v->touch_y - v->touch_y0;
            if (!v->touch_moved && (dy > VT_CELL_H / 2 || dy < -VT_CELL_H / 2 || dx > VT_CELL_W || dx < -VT_CELL_W))
                v->touch_moved = 1;
            if (!v->touch_moved)
                return 0;
            /* Dragging down shows what is above, as on a phone. */
            int steps = dy / VT_CELL_H;
            int delta = steps - v->touch_steps;
            v->touch_steps = steps;
            return delta ? scroll_lines(v, delta, out, len) : 0;
        }
    }
    return 0;
}

/* ---- the view ------------------------------------------------------------------------ */

void vt_scroll_view(vt *v, int lines)
{
    if (v->modes & VT_MODE_ALTSCREEN)
        return;
    int nv = v->view + lines;
    if (nv > v->sb_len)
        nv = v->sb_len;
    if (nv < 0)
        nv = 0;
    if (nv != v->view) {
        v->shift -= nv - v->view;
        v->view = nv;
        v->dirty = 1;
    }
}

int vt_view_offset(vt *v) { return v->view; }

/* Row r of what is shown: scrollback lines above the screen while the
 * view is scrolled back. */
static const vt_cell *shown_line(const vt *v, int r)
{
    if (v->view > 0 && r < v->view)
        return sb_line(v, v->sb_len - v->view + r);
    return v->scr + (size_t)(r - v->view) * (size_t)v->cols;
}

/* ---- rendering ------------------------------------------------------------------------- */

uint32_t vt_color_rgb(const vt *v, uint32_t color, int fg)
{
    if (color & VT_COLOR_RGB)
        return color & 0xffffff;
    if (color & VT_COLOR_INDEX)
        return v->palette[color & 255];
    return fg ? DEF_FG : DEF_BG;
}

static uint32_t mix(uint32_t a, uint32_t b, unsigned num, unsigned den)
{
    uint32_t r = 0;
    for (int s = 0; s < 24; s += 8) {
        unsigned ca = a >> s & 255, cb = b >> s & 255;
        r |= (uint32_t)((ca * (den - num) + cb * num + den / 2) / den) << s;
    }
    return r;
}

static void resolve(const vt *v, const vt_cell *cell, int cursor, rcell *o)
{
    uint16_t a = cell->attr;
    uint32_t fg = vt_color_rgb(v, cell->fg, 1), bg = vt_color_rgb(v, cell->bg, 0);
    if ((a & VT_ATTR_BOLD) && (cell->fg & VT_COLOR_INDEX) && (cell->fg & 255) < 8)
        fg = v->palette[(cell->fg & 255) + 8];   /* bold brightens the first eight colors */
    if (a & VT_ATTR_DIM)
        fg = mix(bg, fg, 3, 5);
    if (a & VT_ATTR_REVERSE) {
        uint32_t t = fg;
        fg = bg;
        bg = t;
    }
    if (v->modes & VT_MODE_REVERSE) {
        uint32_t t = fg;
        fg = bg;
        bg = t;
    }
    if (a & VT_ATTR_INVISIBLE)
        fg = bg;
    o->ch = cell->ch;
    o->flags = (uint16_t)(((a & VT_ATTR_BOLD) ? RF_BOLD : 0) | ((a & VT_ATTR_UNDERLINE) ? RF_UNDER : 0) |
                          ((a & VT_ATTR_STRIKE) ? RF_STRIKE : 0) | ((a & VT_ATTR_WIDE) ? RF_WIDE : 0) |
                          ((a & VT_ATTR_WIDE_CONT) ? RF_CONT : 0));
    o->pad = 0;
    if (cursor) {
        int st = v->cursor_style;
        if (st == 3 || st == 4) {
            o->flags |= RF_CUR_UNDER;
        } else if (st == 5 || st == 6) {
            o->flags |= RF_CUR_BAR;
        } else {
            uint32_t t = fg;
            fg = bg;
            bg = t;
            if (fg == bg)
                bg = DEF_FG;
        }
    }
    o->fg = fg;
    o->bg = bg;
}

/* The mouse pointer's cell: its colors swapped, as the block cursor's. */
static void pointer_look(rcell *o)
{
    uint32_t t = o->fg;
    o->fg = o->bg;
    o->bg = t;
    if (o->fg == o->bg)
        o->bg = DEF_FG;
}

static const uint64_t *glyph(const vt_font *f, uint32_t cp)
{
    if (cp >= 0x20 && cp < 0x7f && (int)(cp - 0x20) < f->count && f->cp[cp - 0x20] == cp)
        return f->rows + (size_t)(cp - 0x20) * (size_t)f->h;
    int lo = 0, hi = f->count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f->cp[mid] == cp)
            return f->rows + (size_t)mid * (size_t)f->h;
        if (f->cp[mid] < cp)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return NULL;
}

typedef struct {
    uint32_t *px;
    int stride, width, height;
} surface_t;

static void fill_rect(surface_t *s, int x0, int y0, int w, int h, uint32_t c)
{
    if (x0 < 0) {
        w += x0;
        x0 = 0;
    }
    if (y0 < 0) {
        h += y0;
        y0 = 0;
    }
    if (x0 + w > s->width)
        w = s->width - x0;
    if (y0 + h > s->height)
        h = s->height - y0;
    if (w <= 0 || h <= 0)
        return;
    for (int y = y0; y < y0 + h; y++) {
        uint32_t *d = s->px + (size_t)y * (size_t)s->stride + x0;
        for (int x = 0; x < w; x++)
            d[x] = c;
    }
}

/* A glyph of the font, blended over the background already there. */
static void draw_glyph(surface_t *s, int x0, int y0, const uint64_t *rows, uint32_t fg, uint32_t bg, int embolden)
{
    uint32_t lut[16];
    for (unsigned i = 0; i < 16; i++)
        lut[i] = mix(bg, fg, i, 15);
    for (int y = 0; y < VT_CELL_H; y++) {
        uint64_t r = rows[y];
        if (!r || y0 + y < 0 || y0 + y >= s->height)
            continue;
        uint32_t *d = s->px + (size_t)(y0 + y) * (size_t)s->stride + x0;
        unsigned prev = 0;
        for (int x = 0; x < VT_CELL_W; x++) {
            unsigned a = (unsigned)(r >> (4 * x)) & 15;
            if (embolden) {
                unsigned cur = a;
                if (prev > a)
                    a = prev;
                prev = cur;
            }
            if (a && x0 + x >= 0 && x0 + x < s->width)
                d[x] = lut[a];
        }
    }
}

/* Block elements, braille, DEC's scan lines and powerline's triangles:
 * drawn to fill the cell. Returns 0 for the rest. */
static int draw_special(surface_t *s, int x0, int y0, uint32_t ch, uint32_t fg, uint32_t bg)
{
    const int W = VT_CELL_W, H = VT_CELL_H;
    if (ch >= 0x2580 && ch <= 0x259f) {
        if (ch == 0x2580) {
            fill_rect(s, x0, y0, W, (H + 1) / 2, fg);
        } else if (ch >= 0x2581 && ch <= 0x2588) {
            int h = (int)(ch - 0x2580) * H / 8;
            fill_rect(s, x0, y0 + H - h, W, h, fg);
        } else if (ch >= 0x2589 && ch <= 0x258f) {
            int w = (int)(0x2590 - ch) * W / 8;
            fill_rect(s, x0, y0, w, H, fg);
        } else if (ch == 0x2590) {
            fill_rect(s, x0 + W / 2, y0, W - W / 2, H, fg);
        } else if (ch >= 0x2591 && ch <= 0x2593) {
            fill_rect(s, x0, y0, W, H, mix(bg, fg, ch - 0x2590, 4));
        } else if (ch == 0x2594) {
            fill_rect(s, x0, y0, W, H / 8, fg);
        } else if (ch == 0x2595) {
            fill_rect(s, x0 + W - W / 8, y0, W / 8, H, fg);
        } else {
            static const uint8_t q[] = {4, 8, 1, 1 | 4 | 8, 1 | 8, 1 | 2 | 4, 1 | 2 | 8, 2, 2 | 4, 2 | 4 | 8};
            int m = q[ch - 0x2596];
            int hw = W / 2, hh = (H + 1) / 2;
            if (m & 1) fill_rect(s, x0, y0, hw, hh, fg);
            if (m & 2) fill_rect(s, x0 + hw, y0, W - hw, hh, fg);
            if (m & 4) fill_rect(s, x0, y0 + hh, hw, H - hh, fg);
            if (m & 8) fill_rect(s, x0 + hw, y0 + hh, W - hw, H - hh, fg);
        }
        return 1;
    }
    if (ch >= 0x2800 && ch <= 0x28ff) {
        static const uint8_t bit[4][2] = {{0x01, 0x08}, {0x02, 0x10}, {0x04, 0x20}, {0x40, 0x80}};
        unsigned m = ch - 0x2800;
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 2; c++)
                if (m & bit[r][c])
                    fill_rect(s, x0 + 3 + c * 7, y0 + 2 + r * 6 + r / 2, 4, 4, fg);
        return 1;
    }
    if (ch >= 0x23ba && ch <= 0x23bd) {
        static const int at[4] = {1, 7, 18, 24};
        fill_rect(s, x0, y0 + at[ch - 0x23ba], W, 2, fg);
        return 1;
    }
    if (ch >= 0xe0b0 && ch <= 0xe0b3) {
        /* the triangle's edge, x as a function of y, at 1/16 pixel */
        for (int y = 0; y < H; y++) {
            int dy = 2 * y + 1 - H;
            if (dy < 0)
                dy = -dy;
            int ext = W * 16 * (H - dy) / H;   /* how far the point reaches on this row */
            uint32_t *d = y0 + y >= 0 && y0 + y < s->height ? s->px + (size_t)(y0 + y) * (size_t)s->stride + x0 : NULL;
            if (!d)
                continue;
            for (int x = 0; x < W; x++) {
                int xx = (ch == 0xe0b0 || ch == 0xe0b1) ? x : W - 1 - x;
                int cov;   /* 0..16 */
                if (ch == 0xe0b0 || ch == 0xe0b2) {
                    cov = ext - xx * 16;
                } else {
                    int dist = ext - xx * 16 - 8;
                    cov = dist < 0 ? 16 + dist : 24 - dist;
                    if (cov > 16)
                        cov = 16;
                }
                if (cov > 16)
                    cov = 16;
                if (cov > 0 && x0 + x >= 0 && x0 + x < s->width)
                    d[x] = mix(bg, fg, (unsigned)cov, 16);
            }
        }
        return 1;
    }
    return 0;
}

static void draw_cell(surface_t *s, int x0, int y0, const rcell *rc, int ncells)
{
    const int W = VT_CELL_W * ncells, H = VT_CELL_H;
    fill_rect(s, x0, y0, W, H, rc->bg);
    uint32_t ch = rc->ch;
    if (ch > ' ' && ch != 0xa0 && !draw_special(s, x0, y0, ch, rc->fg, rc->bg)) {
        const uint64_t *g = NULL;
        int embolden = 0;
        if (rc->flags & RF_BOLD) {
            g = glyph(&vt_font_bold, ch);
            if (!g) {
                g = glyph(&vt_font_regular, ch);
                embolden = 1;
            }
        } else {
            g = glyph(&vt_font_regular, ch);
        }
        if (g) {
            draw_glyph(s, x0 + (W - VT_CELL_W) / 2, y0, g, rc->fg, rc->bg, embolden);
        } else {
            /* not in the font: a box */
            uint32_t c = mix(rc->bg, rc->fg, 2, 3);
            fill_rect(s, x0 + 2, y0 + 4, W - 4, 1, c);
            fill_rect(s, x0 + 2, y0 + H - 5, W - 4, 1, c);
            fill_rect(s, x0 + 2, y0 + 4, 1, H - 8, c);
            fill_rect(s, x0 + W - 3, y0 + 4, 1, H - 8, c);
        }
    }
    if (rc->flags & RF_UNDER)
        fill_rect(s, x0, y0 + vt_font_regular.baseline + 2, W, 2, rc->fg);
    if (rc->flags & RF_STRIKE)
        fill_rect(s, x0, y0 + vt_font_regular.baseline - 7, W, 2, rc->fg);
    if (rc->flags & RF_CUR_BAR)
        fill_rect(s, x0, y0, 2, H, DEF_FG);
    if (rc->flags & RF_CUR_UNDER)
        fill_rect(s, x0, y0 + H - 3, W, 3, DEF_FG);
}

int vt_dirty(vt *v) { return v->dirty; }

int vt_render(vt *v, uint32_t *px, int stride, int width, int height, int force)
{
    const int cols = v->cols, rows = v->rows;
    surface_t s = {px, stride, width, height};
    if (!v->shadow) {
        v->shadow = malloc(sizeof(rcell) * (size_t)cols * (size_t)rows);
        if (!v->shadow)
            return 0;
        force = 1;
    }
    int changed = 0;
    if (force) {
        for (int i = 0; i < cols * rows; i++)
            v->shadow[i].flags = RF_INVALID;
        /* outside the grid */
        fill_rect(&s, cols * VT_CELL_W, 0, width - cols * VT_CELL_W, height, DEF_BG);
        fill_rect(&s, 0, rows * VT_CELL_H, cols * VT_CELL_W, height - rows * VT_CELL_H, DEF_BG);
        changed = 1;
    } else if (v->shift && v->shift < rows && v->shift > -rows) {
        /* The screen scrolled: move the pixels and what they show. */
        int n = v->shift > 0 ? v->shift : -v->shift;
        int lines = (rows - n) * VT_CELL_H, w = cols * VT_CELL_W;
        if (v->shift > 0) {
            for (int y = 0; y < lines; y++)
                memmove(px + (size_t)y * (size_t)stride, px + (size_t)(y + n * VT_CELL_H) * (size_t)stride,
                        sizeof(uint32_t) * (size_t)w);
            memmove(v->shadow, v->shadow + (size_t)n * (size_t)cols, sizeof(rcell) * (size_t)(rows - n) * (size_t)cols);
            for (int i = (rows - n) * cols; i < rows * cols; i++)
                v->shadow[i].flags = RF_INVALID;
        } else {
            for (int y = lines - 1; y >= 0; y--)
                memmove(px + (size_t)(y + n * VT_CELL_H) * (size_t)stride, px + (size_t)y * (size_t)stride,
                        sizeof(uint32_t) * (size_t)w);
            memmove(v->shadow + (size_t)n * (size_t)cols, v->shadow, sizeof(rcell) * (size_t)(rows - n) * (size_t)cols);
            for (int i = 0; i < n * cols; i++)
                v->shadow[i].flags = RF_INVALID;
        }
        changed = 1;
    }
    v->shift = 0;
    int cur_row = -1, cur_col = -1;
    if ((v->modes & VT_MODE_CURSOR) && v->view == 0) {
        cur_row = v->c.y;
        cur_col = v->c.x;
        if (cur_col > 0 && (L(v, cur_row)[cur_col].attr & VT_ATTR_WIDE_CONT))
            cur_col--;
    }
    /* The mouse's pointer, for a program that takes the mouse: its cell
     * reversed (again, over the cursor). */
    int ptr_row = -1, ptr_col = -1;
    if (v->ptr_shown && (v->modes & VT_MODE_MOUSE) && v->view == 0)
        cell_of(v, v->ptr_x, v->ptr_y, &ptr_col, &ptr_row);
    for (int r = 0; r < rows; r++) {
        const vt_cell *line = shown_line(v, r);
        rcell *sh = v->shadow + (size_t)r * (size_t)cols;
        for (int c = 0; c < cols; c++) {
            const vt_cell *cell = &line[c];
            rcell want;
            int is_cur = r == cur_row && c == cur_col;
            int is_ptr = r == ptr_row && c == ptr_col;
            if ((cell->attr & VT_ATTR_WIDE) && c + 1 < cols && (line[c + 1].attr & VT_ATTR_WIDE_CONT)) {
                rcell want2;
                resolve(v, cell, is_cur, &want);
                if (is_ptr)
                    pointer_look(&want);
                want2 = want;
                want2.ch = 0;
                want2.flags = (uint16_t)((want.flags & ~RF_WIDE) | RF_CONT);
                if (!memcmp(&want, &sh[c], sizeof(rcell)) && !memcmp(&want2, &sh[c + 1], sizeof(rcell))) {
                    c++;
                    continue;
                }
                sh[c] = want;
                sh[c + 1] = want2;
                draw_cell(&s, c * VT_CELL_W, r * VT_CELL_H, &want, 2);
                changed = 1;
                c++;
                continue;
            }
            if (cell->attr & (VT_ATTR_WIDE | VT_ATTR_WIDE_CONT)) {
                /* half of a wide character whose other half is gone */
                vt_cell b = *cell;
                b.ch = ' ';
                b.attr &= (uint16_t)~(VT_ATTR_WIDE | VT_ATTR_WIDE_CONT);
                resolve(v, &b, is_cur, &want);
            } else {
                resolve(v, cell, is_cur, &want);
            }
            if (is_ptr)
                pointer_look(&want);
            if (!memcmp(&want, &sh[c], sizeof(rcell)))
                continue;
            sh[c] = want;
            draw_cell(&s, c * VT_CELL_W, r * VT_CELL_H, &want, 1);
            changed = 1;
        }
    }
    /* Looking back: where the view is, top right. */
    if (v->view > 0) {
        char tag[48];
        snprintf(tag, sizeof(tag), " -%d/%d ", v->view, v->sb_len);
        int len = (int)strlen(tag);
        int x = (cols - len) * VT_CELL_W;
        vt_draw_text(px, stride, width, height, x, 0, tag, 0x000000, 0xe5e510);
        for (int i = 0; i < len && cols - len + i >= 0; i++)
            v->shadow[cols - len + i].flags = RF_INVALID;   /* drawn over: redraw when it goes */
        changed = 1;
    }
    v->dirty = 0;
    return changed;
}

void vt_draw_text(uint32_t *px, int stride, int width, int height, int x, int y, const char *utf8, uint32_t fg,
                  uint32_t bg)
{
    surface_t s = {px, stride, width, height};
    const uint8_t *p = (const uint8_t *)utf8;
    while (*p) {
        uint32_t cp = *p++;
        if (cp >= 0x80) {
            int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : 1;
            cp &= more == 3 ? 0x07 : more == 2 ? 0x0f : 0x1f;
            for (; more && (*p & 0xc0) == 0x80; more--)
                cp = cp << 6 | (*p++ & 0x3f);
        }
        if (x + VT_CELL_W > width)
            break;
        if (x >= 0) {
            rcell rc = {cp, fg, bg, 0, 0};
            draw_cell(&s, x, y, &rc, 1);
        }
        x += VT_CELL_W;
    }
}

/* ---- inspection ------------------------------------------------------------------------- */

int vt_cols(const vt *v) { return v->cols; }
int vt_rows(const vt *v) { return v->rows; }
uint32_t vt_modes(const vt *v) { return v->modes; }

const vt_cell *vt_cell_at(const vt *v, int row, int col)
{
    if (row < 0 || row >= v->rows || col < 0 || col >= v->cols)
        return NULL;
    return v->scr + (size_t)row * (size_t)v->cols + col;
}

void vt_cursor(const vt *v, int *row, int *col)
{
    *row = v->c.y;
    *col = v->c.x;
}

static size_t line_text(const vt *v, const vt_cell *l, char *buf, size_t len)
{
    size_t n = 0;
    int end = v->cols;
    while (end > 0 && l[end - 1].ch == ' ')
        end--;
    for (int x = 0; x < end; x++) {
        if (l[x].attr & VT_ATTR_WIDE_CONT)
            continue;
        char u[4];
        int k = put_utf8(u, l[x].ch ? l[x].ch : ' ');
        if (n + (size_t)k + 1 > len)
            break;
        memcpy(buf + n, u, (size_t)k);
        n += (size_t)k;
    }
    if (len)
        buf[n] = 0;
    return n;
}

size_t vt_row_text(const vt *v, int row, char *buf, size_t len)
{
    if (row < 0 || row >= v->rows) {
        if (len)
            buf[0] = 0;
        return 0;
    }
    return line_text(v, v->scr + (size_t)row * (size_t)v->cols, buf, len);
}

unsigned vt_leds(const vt *v)
{
    return ((v->mods & M_NUM) ? 1u : 0u) | ((v->mods & M_CAPS) ? 2u : 0u) | ((v->mods & M_SCROLL) ? 4u : 0u);
}

/* ---- the resume (vt_save) ---------------------------------------------------------- */

/* A color as SGR parameters: fg (30-37, 90-97, 38;5, 38;2) or bg. */
static int sgr_color(char *o, uint32_t c, int fg)
{
    if (c & VT_COLOR_RGB)
        return sprintf(o, ";%d;2;%u;%u;%u", fg ? 38 : 48, (unsigned)(c >> 16 & 255), (unsigned)(c >> 8 & 255),
                       (unsigned)(c & 255));
    if (c & VT_COLOR_INDEX) {
        unsigned n = c & 255;
        if (n < 8)
            return sprintf(o, ";%u", (fg ? 30u : 40u) + n);
        if (n < 16)
            return sprintf(o, ";%u", (fg ? 90u : 100u) + n - 8);
        return sprintf(o, ";%d;5;%u", fg ? 38 : 48, n);
    }
    return 0;
}

/* One line as the bytes that draw it again: its text, an SGR wherever the
 * colors or attributes change, \r\n. Blank cells at its end go. */
static void save_line(const vt *v, const vt_cell *l, void (*put)(void *, const char *, size_t), void *arg)
{
    static const struct {
        uint16_t bit;
        char p;
    } attrs[] = {
        {VT_ATTR_BOLD, '1'},  {VT_ATTR_DIM, '2'},     {VT_ATTR_ITALIC, '3'},    {VT_ATTR_UNDERLINE, '4'},
        {VT_ATTR_BLINK, '5'}, {VT_ATTR_REVERSE, '7'}, {VT_ATTR_INVISIBLE, '8'}, {VT_ATTR_STRIKE, '9'},
    };
    int end = v->cols;
    while (end > 0 && l[end - 1].ch == ' ' && l[end - 1].bg == VT_COLOR_DEFAULT &&
           !(l[end - 1].attr & (VT_ATTR_REVERSE | VT_ATTR_UNDERLINE | VT_ATTR_WIDE_CONT)))
        end--;
    uint32_t fg = VT_COLOR_DEFAULT, bg = VT_COLOR_DEFAULT;
    uint16_t attr = 0;
    for (int x = 0; x < end; x++) {
        const vt_cell *c = &l[x];
        if (c->attr & VT_ATTR_WIDE_CONT)
            continue;   /* (the wide character before it covers it) */
        uint16_t a = c->attr & (uint16_t)~(VT_ATTR_WIDE | VT_ATTR_WIDE_CONT);
        if (c->fg != fg || c->bg != bg || a != attr) {
            char sgr[96];
            int n = sprintf(sgr, "\033[0");
            for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
                if (a & attrs[i].bit)
                    n += sprintf(sgr + n, ";%c", attrs[i].p);
            n += sgr_color(sgr + n, c->fg, 1);
            n += sgr_color(sgr + n, c->bg, 0);
            sgr[n++] = 'm';
            put(arg, sgr, (size_t)n);
            fg = c->fg;
            bg = c->bg;
            attr = a;
        }
        char u[4];
        int k = put_utf8(u, c->ch ? c->ch : ' ');
        put(arg, u, (size_t)k);
    }
    if (fg != VT_COLOR_DEFAULT || bg != VT_COLOR_DEFAULT || attr)
        put(arg, "\033[0m", 4);
    put(arg, "\r\n", 2);
}

void vt_save(const vt *v, void (*put)(void *arg, const char *s, size_t n), void *arg)
{
    for (int i = 0; i < v->sb_len; i++)
        save_line(v, sb_line(v, i), put, arg);
    /* The main screen down to its last line with anything on it; never the
     * alternate one (a full-screen program's, not the session's history). */
    int last = v->rows - 1;
    while (last >= 0 && line_blank(v, v->main + (size_t)last * (size_t)v->cols))
        last--;
    for (int r = 0; r <= last; r++)
        save_line(v, v->main + (size_t)r * (size_t)v->cols, put, arg);
}
