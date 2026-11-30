/* SPDX-License-Identifier: MIT
 *
 * VT 1, the shell's terminal on the screen (localterm.c, both platforms):
 * a vt.c terminal that shows what the tty (tty_tcp.c) prints, and turns
 * the display's input events into bytes typed into the tty.
 *
 * On the console, localterm_nx.c's hooks drive it; on the PC it starts with
 * the TCP terminal when display_host.c is asked for (AO_SCREENSHOT or
 * AO_DISPLAY_INPUT), so that tests can type into it and look at it.
 *
 * Locking: lterm_output runs with k_lock held (the tty's output path) and
 * takes the terminal's own lock after it; nothing that holds the terminal's
 * lock takes k_lock or the display's lock.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "display.h"

#define LTERM_VT 1

/* Creates VT 1 if it does not exist yet (the first log line may do it). */
void lterm_init(void);
/* The tty is there: VT 1's input goes to it, and its size is VT 1's. */
void lterm_attach(void);
/* What the tty prints (ONLCR applied). With k_lock held. */
void lterm_output(const char *buf, size_t len);
/* A log line, in yellow, outside the shell's escape state. Any thread. */
void lterm_log(const char *line);
/* Writes VT 1's visible text, one line per row, to path (tests). 0 or -1. */
int  lterm_dump_text(const char *path);
/* Typed input not handed over yet: now if k_lock is free, else through
 * the k_lock agent (kagent.c). The display's thread, once a frame. */
void lterm_input_retry(void);
/* VT 1's scrollback and main screen as text with its colors (vt_save), to
 * write back with lterm_restore after a restart (quit.c): malloc'd, NULL
 * when there is no VT 1. Takes only the terminal's lock. */
char *lterm_snapshot(size_t *len);
void lterm_restore(const char *buf, size_t len);
/* VT 1's lock keys as LEDs (vt_leds); 0 without a VT 1. */
unsigned lterm_leds(void);
#ifdef AO_HOST
/* The PC: whether the local terminal is wanted (AO_SCREENSHOT,
 * AO_DISPLAY_INPUT or AO_LOCALTERM set). */
int  lterm_host_wanted(void);
#endif

/* ---- the display's extensions (display_nx.c, display_host.c) -------------- */
/* fn(arg) runs on the display's thread before vt's surface is presented
 * (or captured), without the display's lock: a producer that draws lazily
 * (VT 1) draws then and sets the surface's dirty flag. */
void display_set_render(int vt, void (*fn)(void *arg), void *arg);
/* The software keyboard, opened on the display's thread at the next frame
 * (VT 1 asks for it when the screen is tapped). */
void display_request_keyboard(void);

/* ---- the tty (tty_tcp.c) ------------------------------------------------------- */
/* Bytes typed on the console itself, through the line discipline. Takes
 * k_lock. */
void tty_input_local(const uint8_t *buf, size_t len);
/* The same with k_lock held by the caller (localterm.c's queue). */
void tty_input_locked(const uint8_t *buf, size_t len);
/* The terminal's answers to a program's queries (cursor position, device
 * attributes), with k_lock held: input, unless a TCP client is connected
 * (its own terminal answers). */
void tty_reply_locked(const uint8_t *buf, size_t len);
/* The size programs get from TIOCGWINSZ. Takes k_lock. */
void tty_set_winsize(int rows, int cols, int xpixel, int ypixel);
