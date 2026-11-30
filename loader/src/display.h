/* SPDX-License-Identifier: MIT
 *
 * The console's display and input, shared by the on-screen terminal
 * (localterm: owns the implementation, display_nx.c) and the graphics
 * devices (/dev/fb0 and /dev/input/event*: register a surface and read
 * input events through this).
 *
 * The display shows one "virtual terminal" at a time, like Linux's VTs:
 * VT 1 is the text terminal, VT 7 the framebuffer device (X). Each
 * producer draws into its own surface; the display presents the active
 * one every frame (only when it is dirty) and scales it to the screen.
 * Input goes to the active VT's subscriber. A button combination
 * (ZL + ZR + Minus) switches between the registered VTs.
 *
 * All functions may be called from any thread; they take their own lock
 * (not k_lock).
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct display_surface {
    uint32_t *pixels;   /* XRGB8888, the producer's memory */
    int width, height;  /* in pixels */
    int stride;         /* in pixels */
    volatile int dirty; /* the producer sets it; the display clears it */
} display_surface;

void display_register(int vt, display_surface *s);
void display_unregister(int vt);
int  display_active(void);
void display_switch(int vt);
/* The screen's size in pixels (1920x1080 docked, 1920x1080 handheld). */
void display_size(int *width, int *height);
/* The console's GPU (gpu_nx.c) is about to open OunceVK: from here on the
 * display never presents through libounce's framebufferBegin/End, and
 * none of those is under way when this returns (it waits for one). */
void display_gpu_opening(void);

/* Input, in Linux input-event terms (linux/input-event-codes.h): */
enum {
    DISPLAY_EV_KEY = 1,     /* code: KEY_* / BTN_*, value: 1 down, 0 up, 2 repeat */
    DISPLAY_EV_REL = 2,     /* code: REL_X/REL_Y/REL_WHEEL, value: delta */
    DISPLAY_EV_ABS = 3,     /* code: ABS_X/ABS_Y (touch, in screen pixels), ABS_MT_* */
    DISPLAY_EV_TEXT = 100,  /* value: a Unicode code point typed (software keyboard) */
};

typedef struct display_event {
    int type;
    int code;
    int value;
} display_event;

/* fn runs on the display's thread for each event while vt is active. */
void display_subscribe(int vt, void (*fn)(const display_event *e, void *arg), void *arg);
