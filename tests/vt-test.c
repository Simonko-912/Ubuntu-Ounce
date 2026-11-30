/* SPDX-License-Identifier: MIT
 *
 * Tests of the terminal emulator (loader/src/vt.c) on the PC:
 *
 *   cc -O2 -Wall -Iloader/src -o build/vt-test tests/vt-test.c loader/src/vt.c loader/src/vt_font.c
 *   build/vt-test [tests/vt-data]        (from the arch-ounce directory)
 *
 * Escape sequences one by one, the replies, the keys, the log lines, the
 * renderer (drawing only what changed must give the same pixels as drawing
 * everything), and real programs' output (tests/vt-data's captures, made
 * with tests/vt-capture.py: bash's prompt and ls --color, nano, less and
 * top from the arch-ounce rootfs, fastfetch's logo and colors, an ncurses
 * screen shaped like htop's).
 */
#include "display.h"
#include "vt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_pass, g_fail;
static const char *g_data = "tests/vt-data";

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (cond) {                                       \
            g_pass++;                                     \
        } else {                                          \
            g_fail++;                                     \
            printf("FAIL %s:%d: ", __func__, __LINE__);   \
            printf(__VA_ARGS__);                          \
            printf("\n");                                 \
        }                                                 \
    } while (0)

static void feed(vt *v, const char *s) { vt_write(v, s, strlen(s)); }

static const char *row(vt *v, int r)
{
    static char buf[8][2048];
    static int k;
    char *b = buf[k++ & 7];
    vt_row_text(v, r, b, 2048);
    return b;
}

#define ROW(v, r, want) CHECK(!strcmp(row(v, r), want), "row %d is \"%s\", not \"%s\"", r, row(v, r), want)
#define CUR(v, R, C)                                                                   \
    do {                                                                               \
        int r_, c_;                                                                    \
        vt_cursor(v, &r_, &c_);                                                        \
        CHECK(r_ == (R) && c_ == (C), "cursor at %d,%d, not %d,%d", r_, c_, (R), (C)); \
    } while (0)

static uint32_t ch_at(vt *v, int r, int c) { return vt_cell_at(v, r, c)->ch; }
static uint32_t fg_at(vt *v, int r, int c) { return vt_cell_at(v, r, c)->fg; }
static uint32_t bg_at(vt *v, int r, int c) { return vt_cell_at(v, r, c)->bg; }
static uint16_t attr_at(vt *v, int r, int c) { return vt_cell_at(v, r, c)->attr; }

static int reply(vt *v, const char *want)
{
    char buf[256];
    size_t n = vt_take_reply(v, buf, sizeof(buf) - 1);
    buf[n] = 0;
    if (strcmp(buf, want)) {
        printf("     reply was \"");
        for (size_t i = 0; i < n; i++)
            printf(buf[i] == 27 ? "\\e" : "%c", buf[i]);
        printf("\"\n");
        return 0;
    }
    return 1;
}

static int keys_n(vt *v, int type, int code, int value, const char *want, size_t wlen)
{
    char out[128];
    int n = vt_input(v, type, code, value, out, sizeof(out));
    if (n < 0 || (size_t)n != wlen || memcmp(out, want, (size_t)n)) {
        printf("     key %d/%d/%d gave \"", type, code, value);
        for (int i = 0; i < n; i++)
            printf(out[i] == 27 ? "\\e" : (unsigned char)out[i] < 32 ? "^%c" : "%c",
                   (unsigned char)out[i] < 32 && out[i] != 27 ? out[i] + '@' : out[i]);
        printf("\"\n");
        return 0;
    }
    return 1;
}

static int keys(vt *v, int type, int code, int value, const char *want)
{
    return keys_n(v, type, code, value, want, strlen(want));
}

/* ---- sequences -------------------------------------------------------------- */

static void test_text(void)
{
    vt *v = vt_new(10, 5, 10);
    feed(v, "hello\r\nworld");
    ROW(v, 0, "hello");
    ROW(v, 1, "world");
    CUR(v, 1, 5);
    feed(v, "\r\nabc\bX");
    ROW(v, 2, "abX");
    feed(v, "\r\na\tb");
    CHECK(ch_at(v, 3, 8) == 'b', "tab to column 8");
    vt_free(v);

    /* the deferred wrap: the last column fills, the cursor waits there */
    v = vt_new(10, 5, 10);
    feed(v, "0123456789");
    CUR(v, 0, 9);
    feed(v, "\r\n");
    CUR(v, 1, 0);
    ROW(v, 1, "");
    feed(v, "0123456789A");
    ROW(v, 1, "0123456789");
    ROW(v, 2, "A");
    /* without autowrap the last column is written over */
    feed(v, "\r\n\033[?7l0123456789AB\033[?7h");
    ROW(v, 3, "012345678B");
    vt_free(v);

    /* scrolling at the bottom, into the scrollback */
    v = vt_new(10, 3, 10);
    feed(v, "1\r\n2\r\n3\r\n4");
    ROW(v, 0, "2");
    ROW(v, 2, "4");
    CHECK(vt_scrollback_lines(v) == 1 && vt_scrollback_line(v, 0)[0].ch == '1', "line 1 in the scrollback");
    vt_free(v);
}

static void test_cursor(void)
{
    vt *v = vt_new(20, 10, 0);
    feed(v, "\033[5;10H");
    CUR(v, 4, 9);
    feed(v, "\033[2A");
    CUR(v, 2, 9);
    feed(v, "\033[3B\033[4C\033[2D");
    CUR(v, 5, 11);
    feed(v, "\033[99C\033[99B");
    CUR(v, 9, 19);
    feed(v, "\033[3G\033[2d");
    CUR(v, 1, 2);
    feed(v, "\033[2E");
    CUR(v, 3, 0);
    feed(v, "\033[F");
    CUR(v, 2, 0);
    feed(v, "\033[H\033[0;0H");
    CUR(v, 0, 0);
    feed(v, "\033[3;5f\033[2a\033[e");
    CUR(v, 3, 6);
    /* origin mode: rows count from the top margin */
    feed(v, "\033[3;6r\033[?6h\033[1;1H");
    CUR(v, 2, 0);
    feed(v, "\033[9;1H");
    CUR(v, 5, 0);
    feed(v, "\033[6n");
    CHECK(reply(v, "\033[4;1R"), "the cursor's position, relative to the margin");
    feed(v, "\033[?6l\033[r");
    CUR(v, 0, 0);
    vt_free(v);
}

static void test_erase(void)
{
    vt *v = vt_new(10, 4, 0);
    feed(v, "aaaaaaaaaa\r\nbbbbbbbbbb\r\ncccccccccc\r\ndddddddddd");
    feed(v, "\033[2;5H\033[K");
    ROW(v, 1, "bbbb");
    feed(v, "\033[1K");
    ROW(v, 1, "");
    feed(v, "\033[3;3H\033[1J");
    ROW(v, 0, "");
    ROW(v, 2, "   ccccccc");
    feed(v, "\033[4;4H\033[3X");
    ROW(v, 3, "ddd   dddd");
    feed(v, "\033[J");
    ROW(v, 3, "ddd");
    /* bce: erased cells take the current background */
    feed(v, "\033[41m\033[2J\033[m");
    CHECK(bg_at(v, 0, 0) == (VT_COLOR_INDEX | 1) && ch_at(v, 0, 0) == ' ', "erase in red");
    vt_free(v);
}

static void test_insert_delete(void)
{
    vt *v = vt_new(10, 5, 0);
    feed(v, "abcdefghij\033[1;3H\033[2@");
    ROW(v, 0, "ab  cdefgh");
    feed(v, "\033[3P");
    ROW(v, 0, "abdefgh");
    feed(v, "\033[1;1H\033[4h12\033[4l");
    ROW(v, 0, "12abdefgh");
    feed(v, "\033[2;1H1\r\n2\r\n3\r\n4");
    feed(v, "\033[2;4r\033[3;1H\033[L");
    ROW(v, 1, "1");
    ROW(v, 2, "");
    ROW(v, 3, "2");
    ROW(v, 4, "4");
    feed(v, "\033[2;1H\033[2M");
    ROW(v, 1, "2");
    ROW(v, 2, "");
    ROW(v, 3, "");
    ROW(v, 4, "4");
    vt_free(v);
}

static void test_scroll_region(void)
{
    vt *v = vt_new(10, 6, 10);
    feed(v, "0\r\n1\r\n2\r\n3\r\n4\r\n5");
    feed(v, "\033[2;4r\033[4;1H\nX");
    ROW(v, 0, "0");
    ROW(v, 1, "2");
    ROW(v, 2, "3");
    ROW(v, 3, "X");
    ROW(v, 5, "5");
    CHECK(vt_scrollback_lines(v) == 0, "a region's lines are not saved");
    feed(v, "\033[2;1H\033M");
    ROW(v, 1, "");
    ROW(v, 2, "2");
    feed(v, "\033[2S");
    ROW(v, 1, "3");
    ROW(v, 2, "");
    ROW(v, 3, "");
    feed(v, "\033[T");
    ROW(v, 1, "");
    ROW(v, 2, "3");
    feed(v, "\033[r");
    CUR(v, 0, 0);
    vt_free(v);
}

static void test_sgr(void)
{
    vt *v = vt_new(20, 3, 0);
    feed(v, "\033[1;4;31mA\033[22;24;39mB\033[38;5;200;48;5;17mC\033[0m");
    feed(v, "\033[38;2;10;20;30mD\033[48:2::1:2:3mE\033[38:5:99mF\033[m\033[7mG\033[27;2;9mH\033[m");
    feed(v, "\033[92;104mI\033[m\033[4:3mJ\033[4:0mK\033[m");
    CHECK(fg_at(v, 0, 0) == (VT_COLOR_INDEX | 1) && (attr_at(v, 0, 0) & (VT_ATTR_BOLD | VT_ATTR_UNDERLINE)) ==
                                                         (VT_ATTR_BOLD | VT_ATTR_UNDERLINE),
          "bold underlined red");
    CHECK(fg_at(v, 0, 1) == VT_COLOR_DEFAULT && !attr_at(v, 0, 1), "22;24;39 reset them");
    CHECK(fg_at(v, 0, 2) == (VT_COLOR_INDEX | 200) && bg_at(v, 0, 2) == (VT_COLOR_INDEX | 17), "256 colors");
    CHECK(fg_at(v, 0, 3) == (VT_COLOR_RGB | 0x0a141e), "truecolor with ;");
    CHECK(bg_at(v, 0, 4) == (VT_COLOR_RGB | 0x010203), "truecolor with : and a color space");
    CHECK(fg_at(v, 0, 5) == (VT_COLOR_INDEX | 99), "38:5:n");
    CHECK(attr_at(v, 0, 6) == VT_ATTR_REVERSE, "reverse");
    CHECK(attr_at(v, 0, 7) == (VT_ATTR_DIM | VT_ATTR_STRIKE), "dim, crossed out");
    CHECK(fg_at(v, 0, 8) == (VT_COLOR_INDEX | 10) && bg_at(v, 0, 8) == (VT_COLOR_INDEX | 12), "bright colors");
    CHECK(attr_at(v, 0, 9) & VT_ATTR_UNDERLINE, "4:3 underlines");
    CHECK(!(attr_at(v, 0, 10) & VT_ATTR_UNDERLINE), "4:0 does not");
    vt_free(v);
}

static void test_save_restore_alt(void)
{
    vt *v = vt_new(20, 5, 10);
    feed(v, "main\033[31m\0337\033[3;3H\033[mx\0338y");
    CHECK(fg_at(v, 0, 4) == (VT_COLOR_INDEX | 1), "DECRC brings the color back");
    CUR(v, 0, 5);
    feed(v, "\033[2;2H\033[s\033[5;5H\033[uz");
    CHECK(ch_at(v, 1, 1) == 'z', "CSI s / u");
    feed(v, "\033[?1049h");
    ROW(v, 0, "");
    feed(v, "alt screen\033[2J\033[Hfull");
    ROW(v, 0, "full");
    CHECK(vt_modes(v) & VT_MODE_ALTSCREEN, "on the alternate screen");
    feed(v, "\033[?1049l");
    ROW(v, 0, "mainy");
    CUR(v, 1, 2);
    CHECK(!(vt_modes(v) & VT_MODE_ALTSCREEN), "back on the main screen");
    feed(v, "\033[?47hX\033[?47l");
    ROW(v, 0, "mainy");
    vt_free(v);
}

static void test_charsets(void)
{
    vt *v = vt_new(20, 3, 0);
    feed(v, "\033(0lqqk\033(B x \033)0\016tqu\017y");
    ROW(v, 0, "┌──┐ x ├─┤y");
    feed(v, "\r\n\033(0`afgjmnxyz{|}~\033(B");
    ROW(v, 1, "◆▒°±┘└┼│≤≥π≠£·");
    vt_free(v);
}

static void test_utf8(void)
{
    vt *v = vt_new(20, 4, 0);
    feed(v, "h\xc3\xa9llo \xe2\x9c\x93");
    ROW(v, 0, "héllo ✓");
    /* a character split between two writes */
    vt_write(v, "\r\n\xe6\x97", 4);
    vt_write(v, "\xa5\xe6\x9c\xac!", 5);
    ROW(v, 1, "日本!");
    CHECK(attr_at(v, 1, 0) & VT_ATTR_WIDE, "wide");
    CHECK(attr_at(v, 1, 1) & VT_ATTR_WIDE_CONT, "its second cell");
    CHECK(ch_at(v, 1, 4) == '!', "after two wide characters, column 4");
    /* invalid bytes are U+FFFD; combining marks take no cell */
    feed(v, "\r\n\xff" "a\xcc\x81" "b");
    ROW(v, 2, "�ab");
    /* writing over half of a wide character blanks the other half */
    feed(v, "\033[2;2Hx");
    ROW(v, 1, " x本!");
    /* a wide character at the last column goes to the next line */
    feed(v, "\033[4;20H\xe6\x97\xa5");
    CHECK(ch_at(v, 3, 0) == 0x65e5 || ch_at(v, 3, 19) == ' ', "wrapped");
    vt_free(v);
}

static void test_replies_osc(void)
{
    vt *v = vt_new(80, 24, 0);
    feed(v, "\033[5;7H\033[6n");
    CHECK(reply(v, "\033[5;7R"), "CPR");
    feed(v, "\033[c");
    CHECK(reply(v, "\033[?62;22c"), "DA1");
    feed(v, "\033[>c");
    CHECK(reply(v, "\033[>1;10;0c"), "DA2");
    feed(v, "\033[5n");
    CHECK(reply(v, "\033[0n"), "DSR");
    feed(v, "\033[?2004h\033[?2004$p\033[?1$p\033[?9999$p");
    CHECK(reply(v, "\033[?2004;1$y\033[?1;2$y\033[?9999;0$y"), "DECRQM");
    feed(v, "\033[18t\033[14t");
    CHECK(reply(v, "\033[8;24;80t\033[4;648;1280t"), "XTWINOPS sizes");
    feed(v, "\033]11;?\a\033]10;?\033\\");
    CHECK(reply(v, "\033]11;rgb:0000/0000/0000\a\033]10;rgb:d0d0/d0d0/d0d0\033\\"), "OSC 10/11 queries");
    feed(v, "\033]4;1;?\a");
    CHECK(reply(v, "\033]4;1;rgb:cdcd/3131/3131\a"), "OSC 4 query");
    feed(v, "\033[H\033[2J\033]0;a title\a\033]2;another\033\\\033]8;;http://x\033\\link\033]8;;\033\\ok");
    ROW(v, 0, "linkok");
    feed(v, "\r\n\033P1$qm\033\\\033_apc\033\\\033^pm\033\\\033X sos\033\\done");
    ROW(v, 1, "done");
    feed(v, "\r\n\033[?2004h\033[?1004h\033[?2026h\033[?2026l\033[22;0;0t\033[23;0;0t\033[>4;1m\033[?u\033[=c\033[ 5qfine");
    ROW(v, 2, "fine");
    CHECK(vt_modes(v) & VT_MODE_PASTE, "bracketed paste accepted");
    /* CAN ends a sequence; C0 controls work inside one */
    feed(v, "\r\n\033[3\030X\033[1\r2C");
    ROW(v, 3, "X");
    vt_free(v);
}

static void test_rep_tabs(void)
{
    vt *v = vt_new(40, 4, 0);
    feed(v, "a\033[3b");
    ROW(v, 0, "aaaa");
    feed(v, "\r\n\033[3g\033[1;5H\033H\033[1;12H\033H\033[2;1H\tx\ty");
    CHECK(ch_at(v, 1, 4) == 'x' && ch_at(v, 1, 11) == 'y', "custom tab stops");
    feed(v, "\033[Z\033[Zz");
    CHECK(ch_at(v, 1, 4) == 'z', "back tab");
    feed(v, "\033[3;1H\033[2Iq");
    CHECK(ch_at(v, 2, 11) == 'q', "CHT");
    vt_free(v);
}

static void test_keys(void)
{
    vt *v = vt_new(80, 24, 0);
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_UP, 1, "\033[A"), "up");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_UP, 0, ""), "release");
    feed(v, "\033[?1h");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_LEFT, 1, "\033OD"), "application cursor keys");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_HOME, 2, "\033OH"), "repeat");
    feed(v, "\033[?1l");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_ENTER, 1, "\r"), "enter");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BACKSPACE, 1, "\177"), "backspace");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_TAB, 1, "\t"), "tab");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_ESC, 1, "\033"), "escape");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_F5, 1, "\033[15~"), "F5");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_F1, 1, "\033OP"), "F1");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_PAGEDOWN, 1, "\033[6~"), "page down");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_A, 1, "a"), "a");
    keys(v, DISPLAY_EV_KEY, LXK_LEFTSHIFT, 1, "");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_A, 1, "A"), "shift a");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_1, 1, "!"), "shift 1");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_TAB, 1, "\033[Z"), "shift tab");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_UP, 1, "\033[1;2A"), "shift up");
    keys(v, DISPLAY_EV_KEY, LXK_LEFTSHIFT, 0, "");
    keys(v, DISPLAY_EV_KEY, LXK_LEFTCTRL, 1, "");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_C, 1, "\003"), "ctrl c");
    CHECK(keys(v, DISPLAY_EV_TEXT, 0, 'd', "\004"), "ctrl d typed as text");
    CHECK(keys_n(v, DISPLAY_EV_KEY, LXK_SPACE, 1, "", 1), "ctrl space: NUL");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_RIGHT, 1, "\033[1;5C"), "ctrl right");
    keys(v, DISPLAY_EV_KEY, LXK_LEFTCTRL, 0, "");
    keys(v, DISPLAY_EV_KEY, LXK_LEFTALT, 1, "");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_X, 1, "\033x"), "alt x");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_DELETE, 1, "\033[3;3~"), "alt delete");
    keys(v, DISPLAY_EV_KEY, LXK_LEFTALT, 0, "");
    keys(v, DISPLAY_EV_KEY, LXK_CAPSLOCK, 1, "");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_Q, 1, "Q"), "caps lock");
    keys(v, DISPLAY_EV_KEY, LXK_CAPSLOCK, 1, "");
    CHECK(keys(v, DISPLAY_EV_TEXT, 0, 0xe9, "\xc3\xa9"), "text: UTF-8");
    CHECK(keys(v, DISPLAY_EV_TEXT, 0, '\n', "\r"), "text: a newline is Return");
    /* the wheel: the scrollback, or cursor keys on the alternate screen */
    feed(v, "\033[?1049h");
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_WHEEL, 2, "\033[A\033[A"), "wheel on the alternate screen");
    feed(v, "\033[?1000h\033[?1006h");
    CHECK(keys(v, DISPLAY_EV_ABS, LXK_ABS_X, 40, ""), "touch x");
    CHECK(keys(v, DISPLAY_EV_ABS, LXK_ABS_Y, 60, ""), "touch y");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BTN_TOUCH, 1, "\033[<0;3;3M"), "a tap clicks when the program wants the mouse");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BTN_TOUCH, 0, "\033[<0;3;3m"), "and releases");
    feed(v, "\033[?1000l\033[?1049l");
    keys(v, DISPLAY_EV_KEY, LXK_BTN_TOUCH, 1, "");
    keys(v, DISPLAY_EV_KEY, LXK_BTN_TOUCH, 0, "");
    CHECK(vt_take_request(v) == VT_REQUEST_KEYBOARD, "a tap asks for the keyboard");
    vt_free(v);
}

static void test_log(void)
{
    vt *v = vt_new(30, 5, 10);
    /* in the middle of a sequence: the log line leaves it alone */
    feed(v, "$ ab\033[3");
    vt_log(v, "loader: hello", 0xffff00);
    feed(v, "1mX");
    ROW(v, 0, "loader: hello");
    CHECK(fg_at(v, 0, 0) == (VT_COLOR_RGB | 0xffff00), "the log's color");
    ROW(v, 1, "$ abX");
    CHECK(fg_at(v, 1, 4) == (VT_COLOR_INDEX | 1), "the program's sequence went on");
    CUR(v, 1, 5);
    /* on an empty line, the line itself */
    feed(v, "\r\n");
    vt_log(v, "second", 0xffff00);
    ROW(v, 2, "second");
    CUR(v, 3, 0);
    /* a long line wraps; at the bottom the screen scrolls, the cursor
     * getting a fresh line as after any output */
    vt_log(v, "0123456789012345678901234567890123", 0xffff00);
    ROW(v, 2, "012345678901234567890123456789");
    ROW(v, 3, "0123");
    ROW(v, 4, "");
    CUR(v, 4, 0);
    /* on the alternate screen, the main screen gets it */
    feed(v, "\033[?1049h\033[HFULL");
    vt_log(v, "hidden", 0xffff00);
    ROW(v, 0, "FULL");
    feed(v, "\033[?1049l");
    int found = 0;
    for (int r = 0; r < 5; r++)
        found |= !strcmp(row(v, r), "hidden");
    CHECK(found, "the log line shows after the program");
    vt_free(v);
}

/* ---- rendering --------------------------------------------------------------------- */

static uint32_t g_rng = 12345;
static uint32_t rnd(void)
{
    g_rng = g_rng * 1103515245 + 12345;
    return g_rng >> 8;
}

static void test_render(void)
{
    const int cols = 40, rows = 12, w = cols * VT_CELL_W, h = rows * VT_CELL_H;
    vt *v = vt_new(cols, rows, 50);
    uint32_t *a = calloc((size_t)w * h, 4), *b = calloc((size_t)w * h, 4);
    vt_render(v, a, w, w, h, 1);
    CHECK(!vt_render(v, a, w, w, h, 0), "nothing changed, nothing drawn");
    feed(v, "\033[41m \033[m");
    CHECK(vt_render(v, a, w, w, h, 0), "a change is drawn");
    CHECK(a[(VT_CELL_H / 2) * w + VT_CELL_W / 2] == 0xcd3131, "the red background");
    feed(v, "\033[H\033[2JA");
    vt_render(v, a, w, w, h, 0);
    int ink = 0;
    for (int y = 0; y < VT_CELL_H; y++)
        for (int x = 0; x < VT_CELL_W; x++)
            ink += a[y * w + x] != 0;
    CHECK(ink > 20 && ink < VT_CELL_W * VT_CELL_H, "the glyph A has ink (%d pixels)", ink);

    /* Drawing only what changed (with the scroll shortcut) must give what
     * drawing everything gives. */
    static const char *ops[] = {
        "hello world ", "\r\n", "\033[31mred\033[m", "\033[1;44mbold on blue\033[m", "\033[5;5H", "\033[2K",
        "\033[3L", "\033[2M", "\033[4;9r", "\033[r", "\033M", "\033[2S", "\033[T", "\xe6\x97\xa5\xe6\x9c\xac",
        "\033[?25l", "\033[?25h", "\033(0lqqk\033(B", "\xe2\x96\x88\xe2\x96\x80\xe2\xa3\xbf", "\033[7mrev\033[m",
        "\033[2J", "\033[H", "\033[10;30H", "\t", "\b", "\033[?1049h", "\033[?1049l", "\033[4h ins \033[4l",
        "\033[3@", "\033[2P", "\033[5X", "\033[38;2;1;2;3mtc\033[m", "\033[ 5q", "\033[ 2q", "\033[4mul\033[m",
    };
    int mismatches = 0;
    for (int i = 0; i < 3000; i++) {
        int n = (int)(rnd() % 4);
        for (int k = 0; k <= n; k++) {
            uint32_t r = rnd() % 100;
            if (r < 30)
                feed(v, "\r\nline of text that is long enough to wrap around the forty columns ");
            else if (r < 35)
                vt_scroll_view(v, (int)(rnd() % 7) - 3);
            else
                feed(v, ops[rnd() % (sizeof(ops) / sizeof(ops[0]))]);
        }
        vt_render(v, a, w, w, h, 0);
        if (i % 50 == 49) {
            vt_render(v, b, w, w, h, 1);
            if (memcmp(a, b, (size_t)w * h * 4))
                mismatches++;
        }
    }
    CHECK(!mismatches, "%d of 60 checks: the drawn surface differs from a full redraw", mismatches);
    free(a);
    free(b);
    vt_free(v);
}

static void test_font(void)
{
    const vt_font *f[2] = {&vt_font_regular, &vt_font_bold};
    for (int k = 0; k < 2; k++) {
        CHECK(f[k]->w == VT_CELL_W && f[k]->h == VT_CELL_H, "the font's cell is the terminal's");
        int sorted = 1;
        for (int i = 1; i < f[k]->count; i++)
            sorted &= f[k]->cp[i - 1] < f[k]->cp[i];
        CHECK(sorted, "code points sorted");
        CHECK(f[k]->count >= 95 && f[k]->cp[0] == 0x20 && f[k]->cp[94] == 0x7e, "ASCII first");
    }
}

/* ---- real programs' output ----------------------------------------------------------- */

static char *load(const char *name, size_t *len)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", g_data, name);
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("FAIL cannot read %s\n", path);
        g_fail++;
        return NULL;
    }
    char *buf = malloc(1 << 20);
    *len = fread(buf, 1, (1 << 20) - 1, f);
    buf[*len] = 0;
    fclose(f);
    return buf;
}

/* No sequence may have leaked onto the screen as text. */
static int no_residue(vt *v, const char *what)
{
    static const char *bad[] = {"\033", "[?2004", "]0;", "[0m", "[01;", "[m", "[39;49", "(B", "[K", "[?25"};
    for (int r = 0; r < vt_rows(v); r++) {
        const char *t = row(v, r);
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
            if (strstr(t, bad[i])) {
                printf("     %s: row %d has \"%s\": %s\n", what, r, bad[i], t);
                return 0;
            }
    }
    return 1;
}

static int find_row(vt *v, const char *text)
{
    for (int r = 0; r < vt_rows(v); r++)
        if (!strcmp(row(v, r), text))
            return r;
    return -1;
}

/* Where tests/vt-capture.py typed the first key: the screen there is the
 * program's, before the key ended it. */
static size_t until_key(const char *buf, size_t len)
{
    const char *p = memmem(buf, len, "\0\1\2\1\0", 5);
    return p ? (size_t)(p - buf) : len;
}

static void test_bash_ls(void)
{
    size_t len;
    char *buf = load("bash-prompt.out", &len);
    if (!buf)
        return;
    vt *v = vt_new(120, 40, 100);
    vt_write(v, buf, len);
    CHECK(no_residue(v, "bash"), "bash's prompt and ls: nothing leaks");
    int r = find_row(v, "[root@alarm /]# ls --color=auto /usr /etc/ld.so.conf /usr/bin/bash");
    CHECK(r >= 0, "the prompt and the command");
    int l = find_row(v, "bin  include  lib  local  sbin  share  src");
    CHECK(l >= 0, "ls's line");
    if (l >= 0) {
        CHECK(fg_at(v, l, 0) == (VT_COLOR_INDEX | 4) && (attr_at(v, l, 0) & VT_ATTR_BOLD), "a directory: bold blue");
        CHECK(fg_at(v, l, 26) == (VT_COLOR_INDEX | 6), "a symlink (sbin): cyan");
        CHECK(fg_at(v, l, 3) == VT_COLOR_DEFAULT, "the spaces between: default");
    }
    int e = find_row(v, "/etc/ld.so.conf  /usr/bin/bash");
    CHECK(e >= 0 && fg_at(v, e, 17) == (VT_COLOR_INDEX | 2), "an executable: green");
    CHECK(find_row(v, "logout") >= 0, "logout");
    vt_free(v);
    free(buf);
}

static void test_nano(void)
{
    size_t len;
    char *buf = load("nano.out", &len);
    if (!buf)
        return;
    vt *v = vt_new(120, 40, 100);
    size_t cut = until_key(buf, len);
    vt_write(v, buf, cut);
    CHECK(vt_modes(v) & VT_MODE_ALTSCREEN, "nano: the alternate screen");
    CHECK(no_residue(v, "nano"), "nano: nothing leaks");
    CHECK(!strncmp(row(v, 0), "  GNU nano 9.3", 14) && strstr(row(v, 0), "/etc/os-release"), "nano's title: %s",
          row(v, 0));
    CHECK(attr_at(v, 0, 2) & VT_ATTR_REVERSE, "the title bar in reverse");
    CHECK(!strcmp(row(v, 1), "NAME=\"Arch Linux ARM\""), "the file");
    CHECK(!strncmp(row(v, 38), "^G Help", 7) && (attr_at(v, 38, 0) & VT_ATTR_REVERSE), "the shortcuts: %s",
          row(v, 38));
    CHECK(strstr(row(v, 39), "^X Exit") != NULL, "^X Exit");
    vt_write(v, buf + cut, len - cut);
    CHECK(!(vt_modes(v) & VT_MODE_ALTSCREEN), "nano left the alternate screen");
    CHECK(!(vt_modes(v) & VT_MODE_PASTE), "and bracketed paste");
    vt_free(v);
    free(buf);
}

static void test_less(void)
{
    size_t len;
    char *buf = load("less.out", &len);
    if (!buf)
        return;
    vt *v = vt_new(120, 40, 100);
    size_t cut = until_key(buf, len);
    vt_write(v, buf, cut);
    CHECK(no_residue(v, "less"), "less: nothing leaks");
    CHECK(!strcmp(row(v, 39), "/etc/os-release (END)") && (attr_at(v, 39, 0) & VT_ATTR_REVERSE),
          "less's prompt: %s", row(v, 39));
    CHECK(!strcmp(row(v, 28), "NAME=\"Arch Linux ARM\""), "the file above it: %s", row(v, 28));
    CHECK(vt_modes(v) & VT_MODE_APPCURSOR, "less asked for application cursor keys");
    vt_write(v, buf + cut, len - cut);
    CHECK(!(vt_modes(v) & (VT_MODE_ALTSCREEN | VT_MODE_APPCURSOR)), "and gave them back");
    vt_free(v);
    free(buf);
}

static void test_top(void)
{
    size_t len;
    char *buf = load("top.out", &len);
    if (!buf)
        return;
    vt *v = vt_new(120, 40, 100);
    vt_write(v, buf, until_key(buf, len));
    CHECK(no_residue(v, "top"), "top: nothing leaks");
    int t = -1, hdr = -1;
    for (int r = 0; r < 40; r++) {
        if (t < 0 && !strncmp(row(v, r), "top - ", 6))
            t = r;
        if (hdr < 0 && strstr(row(v, r), "PID USER"))
            hdr = r;
    }
    CHECK(t >= 0, "top's first line");
    CHECK(hdr >= 0 && (attr_at(v, hdr, 4) & VT_ATTR_REVERSE), "the column header in reverse");
    vt_write(v, buf + until_key(buf, len), len - until_key(buf, len));
    CHECK(no_residue(v, "top after q"), "top after q: nothing leaks");
    vt_free(v);
    free(buf);
}

static void test_fastfetch(void)
{
    size_t len;
    char *buf = load("fastfetch.out", &len);
    if (!buf)
        return;
    vt *v = vt_new(120, 40, 100);
    vt_write(v, buf, len);
    CHECK(no_residue(v, "fastfetch"), "fastfetch: nothing leaks");
    CHECK(ch_at(v, 0, 18) == '-' && ch_at(v, 0, 19) == '`', "the logo's top");
    CHECK(fg_at(v, 0, 18) == (VT_COLOR_INDEX | 6) && (attr_at(v, 0, 18) & VT_ATTR_BOLD), "bold cyan");
    int blocks = 1;
    for (int i = 0; i < 8; i++) {
        blocks &= bg_at(v, 0, 41 + 3 * i) == (VT_COLOR_INDEX | (uint32_t)i);
        blocks &= bg_at(v, 1, 41 + 3 * i) == (VT_COLOR_INDEX | (uint32_t)(i + 8));
    }
    CHECK(blocks, "the 16 color blocks beside the logo");
    CHECK(!strcmp(row(v, 18), ".`                                 `/"), "the logo's last line: %s", row(v, 18));
    vt_free(v);
    free(buf);
}

static void test_htop_like(void)
{
    size_t len;
    char *buf = load("htop-like.out", &len);
    if (!buf)
        return;
    vt *v = vt_new(120, 40, 100);
    size_t cut = until_key(buf, len);
    vt_write(v, buf, cut);
    CHECK(no_residue(v, "htop-like"), "an ncurses screen: nothing leaks");
    CHECK(!strncmp(row(v, 0), " 0 [||||||||||| ", 15), "a meter: %s", row(v, 0));
    CHECK(fg_at(v, 0, 4) == (VT_COLOR_INDEX | 2) && fg_at(v, 0, 13) == (VT_COLOR_INDEX | 1), "green, then red");
    CHECK(strstr(row(v, 0), "10.5%]") != NULL, "the meter's value");
    CHECK(bg_at(v, 6, 0) == (VT_COLOR_INDEX | 2) && fg_at(v, 6, 2) == (VT_COLOR_INDEX | 0), "the header bar");
    CHECK(attr_at(v, 8, 3) & VT_ATTR_REVERSE, "the selected line");
    CHECK(ch_at(v, 20, 40) == 0x250c && ch_at(v, 20, 79) == 0x2510 && ch_at(v, 27, 40) == 0x2514 &&
              ch_at(v, 27, 79) == 0x2518 && ch_at(v, 22, 40) == 0x2502,
          "the box, from DEC's line drawing");
    CHECK(strstr(row(v, 20), " Setup ") && (attr_at(v, 20, 43) & VT_ATTR_BOLD), "the box's title");
    CHECK(strstr(row(v, 23), "← → ↑ ↓  █▓▒░  éèü") != NULL,
          "UTF-8 in it: %s", row(v, 23));
    CHECK(fg_at(v, 22, 42) == (VT_COLOR_INDEX | 208), "a 256-color");
    CHECK(!strncmp(row(v, 39), "F1Help  F10Quit", 15), "the function keys: %s", row(v, 39));
    vt_write(v, buf + cut, len - cut);
    CHECK(!(vt_modes(v) & VT_MODE_ALTSCREEN), "back to the main screen");
    vt_free(v);
    free(buf);
}

/* ---- speed ------------------------------------------------------------------------ */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void bench(void)
{
    const int cols = 120, rows = 40, w = cols * VT_CELL_W, h = rows * VT_CELL_H;
    vt *v = vt_new(cols, rows, 2000);
    uint32_t *px = calloc((size_t)w * h, 4);
    char line[256];
    size_t total = 0;
    double t0 = now_s();
    int frames = 0;
    for (int i = 0; i < 100000; i++) {
        int n = snprintf(line, sizeof(line), "\033[32m%6d\033[m some output from a busy program, with \033[1mbold\033[m and "
                                             "a few more words to fill the line\r\n",
                         i);
        vt_write(v, line, (size_t)n);
        total += (size_t)n;
        if (i % 200 == 0) {   /* a frame every 200 lines */
            vt_render(v, px, w, w, h, 0);
            frames++;
        }
    }
    double t1 = now_s();
    for (int i = 0; i < 100; i++) {
        feed(v, "\033[H\033[2J");
        for (int r = 0; r < rows; r++)
            feed(v, "\033[44mxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\033[m\r\n");
        vt_render(v, px, w, w, h, 0);
    }
    double t2 = now_s();
    printf("speed: %.1f MB/s of output with a frame every 200 lines; a full-screen redraw %.2f ms (this PC)\n",
           total / (t1 - t0) / 1e6, (t2 - t1) / 100 * 1e3);
    (void)frames;
    free(px);
    vt_free(v);
}

/* build/vt-test --ppm card.ppm: a test card of what the renderer draws, to
 * look at. */
static int card(const char *path)
{
    const int cols = 120, rows = 40, w = cols * VT_CELL_W, h = rows * VT_CELL_H;
    vt *v = vt_new(cols, rows, 0);
    feed(v, "\033[1mvt.c test card\033[m  plain \033[1mbold\033[m \033[2mdim\033[m \033[3mitalic\033[m "
            "\033[4munderline\033[m \033[9mstrike\033[m \033[7mreverse\033[m \033[1;4;31mbold red underlined\033[m\r\n\r\n");
    for (int i = 0; i < 16; i++) {
        char b[64];
        snprintf(b, sizeof(b), "\033[48;5;%dm %2d \033[m", i, i);
        feed(v, b);
    }
    feed(v, "\r\n");
    for (int i = 0; i < 16; i++) {
        char b[64];
        snprintf(b, sizeof(b), "\033[38;5;%dm%s\033[1m%s\033[m", i, " fg ", "bold");
        feed(v, b);
    }
    feed(v, "\r\n");
    for (int i = 16; i < 256; i++) {
        char b[48];
        snprintf(b, sizeof(b), "\033[48;5;%dm ", i);
        feed(v, b);
        if ((i - 16) % 120 == 119)
            feed(v, "\033[m\r\n");
    }
    feed(v, "\033[m\r\n");
    for (int i = 0; i < 120; i++) {
        char b[64];
        snprintf(b, sizeof(b), "\033[48;2;%d;%d;%dm ", i * 2, 255 - i * 2, 128);
        feed(v, b);
    }
    feed(v, "\033[m\r\n\r\n");
    feed(v, "DEC line drawing: \033(0lqqqqwqqqqk  x    x    x  tqqqqnqqqqu  mqqqqvqqqqj  `afgy|z{}~\033(B\r\n");
    feed(v, "Unicode boxes:    \xe2\x94\x8c\xe2\x94\x80\xe2\x94\xac\xe2\x94\x90 \xe2\x95\x94\xe2\x95\x90\xe2\x95\xa6\xe2\x95\x97 "
            "\xe2\x94\x8f\xe2\x94\x81\xe2\x94\xb3\xe2\x94\x93 \xe2\x95\xad\xe2\x94\x80\xe2\x95\xae \xe2\x95\xb1\xe2\x95\xb2\xe2\x95\xb3\r\n");
    feed(v, "                  \xe2\x94\x94\xe2\x94\x80\xe2\x94\xb4\xe2\x94\x98 \xe2\x95\x9a\xe2\x95\x90\xe2\x95\xa9\xe2\x95\x9d "
            "\xe2\x94\x97\xe2\x94\x81\xe2\x94\xbb\xe2\x94\x9b \xe2\x95\xb0\xe2\x94\x80\xe2\x95\xaf\r\n");
    feed(v, "Blocks: ");
    for (uint32_t cp = 0x2580; cp <= 0x259f; cp++) {
        char b[8];
        b[0] = (char)(0xe0 | cp >> 12);
        b[1] = (char)(0x80 | (cp >> 6 & 0x3f));
        b[2] = (char)(0x80 | (cp & 0x3f));
        b[3] = ' ';
        b[4] = 0;
        feed(v, b);
    }
    feed(v, "\r\nBraille: ");
    for (uint32_t cp = 0x2800; cp < 0x2800 + 64; cp += 1) {
        char b[4];
        b[0] = (char)(0xe0 | cp >> 12);
        b[1] = (char)(0x80 | (cp >> 6 & 0x3f));
        b[2] = (char)(0x80 | (cp & 0x3f));
        b[3] = 0;
        feed(v, b);
    }
    feed(v, " \xe2\xa3\xbf\xe2\xa3\xbf\xe2\xa1\x87\xe2\xa2\xb8 (a graph: \xe2\xa3\x80\xe2\xa3\xa0\xe2\xa3\xb4\xe2\xa3\xbe\xe2\xa3\xbf\xe2\xa3\xb7\xe2\xa3\xa6\xe2\xa3\x84)\r\n");
    feed(v, "Powerline: \033[30;44m root \033[34;42m\xee\x82\xb0\033[30m ~/src \033[32;49m\xee\x82\xb0\033[m  \xee\x82\xb1 \xee\x82\xb3 "
            "\033[34m\xee\x82\xb2\033[44;37m left \033[m\r\n");
    feed(v, "Text: \xc3\xa9\xc3\xa8\xc3\xbc\xc3\xb1 \xce\xbb\xce\xa9\xcf\x80 \xd0\x96\xd0\xb8\xd0\xb7\xd0\xbd\xd1\x8c \xe2\x86\x90\xe2\x86\x91\xe2\x86\x92\xe2\x86\x93 "
            "\xe2\x9c\x93 \xe2\x9c\x97 \xe2\x9d\xaf \xe2\x9e\x9c \xe2\x98\x85 \xe2\x80\xa6 \xe2\x80\x94 \xe2\x82\xac \xe2\x89\xa4\xe2\x89\xa5\xe2\x89\xa0 \xe2\x88\x9e "
            "wide: \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e \xf0\x9f\x98\x80 | after\r\n");
    feed(v, "\033[1mBold text: \xc3\xa9\xc3\xa8 \xe2\x86\x92 \xce\xbb\xce\xa9 \xd0\x96\xd0\xb8\033[m  "
            "0O 1lI| {}[]() <>=! ~`^ @#$%&* -_+ ;:,. \"' \\/ ?\r\n");
    feed(v, "\033[38;5;214mLog-colored line, as klog's on the console\033[m\r\n");
    feed(v, "cursor styles: block\033[?25h");
    uint32_t *px = calloc((size_t)w * h, 4);
    vt_render(v, px, w, w, h, 1);
    FILE *f = fopen(path, "wb");
    if (!f)
        return 1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        uint8_t rgb[3] = {(uint8_t)(px[i] >> 16), (uint8_t)(px[i] >> 8), (uint8_t)px[i]};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    free(px);
    vt_free(v);
    return 0;
}

/* ---- a USB keyboard and mouse, the resume ------------------------------------------ */

typedef struct {
    char *buf;
    size_t len, cap;
} sink;

static void sink_put(void *arg, const char *p, size_t n)
{
    sink *s = arg;
    if (s->len + n + 1 > s->cap) {
        s->cap = (s->len + n + 1) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    memcpy(s->buf + s->len, p, n);
    s->len += n;
}

/* The lock keys and the keypad, a mouse's pointer and buttons, and the
 * resume's save (vt_save) drawn again by vt_write. */
static void test_keyboard_mouse_resume(void)
{
    vt *v = vt_new(80, 24, 100);
    CHECK(vt_leds(v) == 1, "Num Lock is on at first (LEDs %u)", vt_leds(v));
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_KP7, 1, "7"), "keypad 7 with Num Lock");
    keys(v, DISPLAY_EV_KEY, LXK_NUMLOCK, 1, "");
    keys(v, DISPLAY_EV_KEY, LXK_NUMLOCK, 0, "");
    CHECK(vt_leds(v) == 0, "Num Lock off (LEDs %u)", vt_leds(v));
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_KP7, 1, "\033[H"), "keypad 7 without Num Lock: Home");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_KPDOT, 1, "\033[3~"), "keypad . without Num Lock: Delete");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_KP5, 1, "\033[E"), "keypad 5 without Num Lock");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_KPPLUS, 1, "+"), "keypad + either way");
    keys(v, DISPLAY_EV_KEY, LXK_NUMLOCK, 1, "");
    keys(v, DISPLAY_EV_KEY, LXK_CAPSLOCK, 1, "");
    keys(v, DISPLAY_EV_KEY, LXK_SCROLLLOCK, 1, "");
    CHECK(vt_leds(v) == 7, "Num, Caps and Scroll Lock (LEDs %u)", vt_leds(v));
    keys(v, DISPLAY_EV_KEY, LXK_CAPSLOCK, 1, "");
    keys(v, DISPLAY_EV_KEY, LXK_SCROLLLOCK, 1, "");
    feed(v, "\033=");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_KPENTER, 1, "\033OM"), "keypad Enter in application keypad mode");
    feed(v, "\033>");
    /* The mouse: nothing until a program asks for it. */
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_X, 50, ""), "motion without mouse reporting");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BTN_LEFT, 1, ""), "a click without mouse reporting");
    keys(v, DISPLAY_EV_KEY, LXK_BTN_LEFT, 0, "");
    feed(v, "\033[?1002h\033[?1006h");
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_Y, 30, ""), "motion with no button held (1002)");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BTN_LEFT, 1, "\033[<0;4;2M"), "a click at the pointer's cell");
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_X, 16, "\033[<32;5;2M"), "a drag (1002)");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BTN_LEFT, 0, "\033[<0;5;2m"), "the release");
    CHECK(keys(v, DISPLAY_EV_KEY, LXK_BTN_RIGHT, 1, "\033[<2;5;2M"), "the right button");
    keys(v, DISPLAY_EV_KEY, LXK_BTN_RIGHT, 0, "\033[<2;5;2m");
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_WHEEL, 1, "\033[<64;5;2M"), "the wheel at the pointer");
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_HWHEEL, -1, "\033[<66;5;2M"), "the sideways wheel");
    feed(v, "\033[?1003h");
    CHECK(keys(v, DISPLAY_EV_REL, LXK_REL_X, 16, "\033[<35;6;2M"), "any motion (1003)");
    feed(v, "\033[?1003l\033[?1002l\033[?1006l");
    /* The resume: what vt_save writes, vt_write draws again. */
    feed(v, "\033[2J\033[Hplain line\r\n\033[1;31mred\033[0m and \033[38;5;27mblue\033[0m\r\nwide \xe4\xb8\xad end");
    sink s = {NULL, 0, 0};
    vt_save(v, sink_put, &s);
    vt *w = vt_new(80, 24, 100);
    vt_write(w, s.buf, s.len);
    int r = find_row(w, "plain line");
    CHECK(r >= 0, "the saved text is back");
    if (r >= 0) {
        ROW(w, r + 1, "red and blue");
        CHECK((attr_at(w, r + 1, 0) & VT_ATTR_BOLD) && fg_at(w, r + 1, 0) == (VT_COLOR_INDEX | 1), "red is bold red");
        CHECK(fg_at(w, r + 1, 8) == (VT_COLOR_INDEX | 27), "blue keeps its 256-color index");
        ROW(w, r + 2, "wide \xe4\xb8\xad end");
        CHECK(attr_at(w, r + 2, 5) & VT_ATTR_WIDE, "the wide character stays wide");
    }
    free(s.buf);
    vt_free(w);
    vt_free(v);
}

int main(int argc, char **argv)
{
    if (argc > 2 && !strcmp(argv[1], "--ppm"))
        return card(argv[2]);
    if (argc > 1)
        g_data = argv[1];
    test_text();
    test_cursor();
    test_erase();
    test_insert_delete();
    test_scroll_region();
    test_sgr();
    test_save_restore_alt();
    test_charsets();
    test_utf8();
    test_replies_osc();
    test_rep_tabs();
    test_keys();
    test_keyboard_mouse_resume();
    test_log();
    test_render();
    test_font();
    test_bash_ls();
    test_nano();
    test_less();
    test_top();
    test_fastfetch();
    test_htop_like();
    bench();
    printf("== %d passed, %d failed\n", g_pass, g_fail);
    return g_fail != 0;
}
