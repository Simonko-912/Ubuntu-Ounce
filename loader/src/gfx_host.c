/* SPDX-License-Identifier: MIT
 *
 * The graphics devices' test hooks on the PC (not in the console build):
 *
 *   AO_FB_DUMP=file.ppm   the framebuffer's visible part, written as a
 *                          PPM every AO_FB_DUMP_MS milliseconds (2000)
 *                          while it exists (through file.ppm.tmp, renamed)
 *   AO_INPUT=path         input commands, one per line, read from path as
 *                          it grows (a file appended to, or a FIFO). They
 *                          reach /dev/input/event* the way the display's
 *                          input does (evdev_display_event):
 *       key CODE VALUE     a key or button (linux/input-event-codes.h)
 *       rel CODE VALUE     relative motion (0 = X, 1 = Y, 8 = wheel)
 *       abs CODE VALUE     touch position in screen pixels (0 = X, 1 = Y)
 *       text STRING        typed (\n is Return)
 *       tap X Y            touch down at X,Y and up again
 *       move DX DY         mouse motion
 *       click [CODE]       a mouse button pressed and released (272)
 *       sleep MS
 *       vt N               shows virtual terminal N
 *       dump FILE          the framebuffer, now
 *   and input_host.c's (usbkey, usbmouse, pad, padbtn, padstick, plus,
 *   rumbledump...): those go through input.c and the display, as the
 *   console's hid devices do.
 */
#define _GNU_SOURCE
#include "gfx.h"
#include "hooks.h"
#include "input.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int dump_ppm(const char *path)
{
    display_surface *s = fbdev_surface();
    if (!s)
        return -1;
    int w = s->width, h = s->height, stride = s->stride;
    const uint32_t *px = s->pixels;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return -1;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t *row = malloc((size_t)w * 3);
    for (int y = 0; y < h && row; y++) {
        const uint32_t *p = px + (size_t)y * stride;
        for (int x = 0; x < w; x++) {
            row[x * 3] = (uint8_t)(p[x] >> 16);
            row[x * 3 + 1] = (uint8_t)(p[x] >> 8);
            row[x * 3 + 2] = (uint8_t)p[x];
        }
        fwrite(row, 1, (size_t)w * 3, f);
    }
    free(row);
    fclose(f);
    return rename(tmp, path);
}

static void dumper(void *arg)
{
    const char *path = arg;
    const char *ms = getenv("AO_FB_DUMP_MS");
    int64_t every = (ms ? atoll(ms) : 2000) * 1000000LL;
    if (every < 50000000)
        every = 50000000;
    while (!k_stopping) {
        for (int64_t slept = 0; slept < every && !k_stopping; slept += 50000000)
            gfx_sleep_ns(50000000);
        if (!k_stopping)
            dump_ppm(path);
    }
}

static void inject(int type, int code, int value)
{
    display_event e = {type, code, value};
    evdev_display_event(&e, NULL);
}

static void command(char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;
    if (!*line || *line == '#')
        return;
    char *rest = line + strcspn(line, " \t");
    if (*rest)
        *rest++ = 0;
    while (*rest == ' ' || *rest == '\t')
        rest++;
    if (input_host_command(line, rest))
        return;
    int a = 0, b = 0;
    int n = sscanf(rest, "%d %d", &a, &b);
    if (!strcmp(line, "key") && n == 2)
        inject(DISPLAY_EV_KEY, a, b);
    else if (!strcmp(line, "rel") && n == 2)
        inject(DISPLAY_EV_REL, a, b);
    else if (!strcmp(line, "abs") && n == 2)
        inject(DISPLAY_EV_ABS, a, b);
    else if (!strcmp(line, "move") && n == 2) {
        inject(DISPLAY_EV_REL, LX_REL_X, a);
        inject(DISPLAY_EV_REL, LX_REL_Y, b);
    } else if (!strcmp(line, "click")) {
        int btn = n >= 1 ? a : LX_BTN_LEFT;
        inject(DISPLAY_EV_KEY, btn, 1);
        gfx_sleep_ns(30000000);
        inject(DISPLAY_EV_KEY, btn, 0);
    } else if (!strcmp(line, "tap") && n == 2) {
        inject(DISPLAY_EV_ABS, LX_ABS_X, a);
        inject(DISPLAY_EV_ABS, LX_ABS_Y, b);
        inject(DISPLAY_EV_KEY, LX_BTN_TOUCH, 1);
        gfx_sleep_ns(50000000);
        inject(DISPLAY_EV_KEY, LX_BTN_TOUCH, 0);
    } else if (!strcmp(line, "text")) {
        for (const char *p = rest; *p; p++) {
            int c = (unsigned char)*p;
            if (c == '\\' && p[1] == 'n') {
                c = '\n';
                p++;
            }
            inject(DISPLAY_EV_TEXT, 0, c);
            gfx_sleep_ns(5000000);
        }
    } else if (!strcmp(line, "sleep") && n == 1) {
        gfx_sleep_ns((int64_t)a * 1000000LL);
    } else if (!strcmp(line, "vt") && n == 1) {
        ao_lock(&k_lock);
        gfx_vt_switch(a);
        ao_unlock(&k_lock);
    } else if (!strcmp(line, "dump") && *rest) {
        dump_ppm(rest);
    } else {
        klog("gfx input: ? %s %s", line, rest);
    }
}

static void reader(void *arg)
{
    const char *path = arg;
    int fd = -1;
    char buf[4096];
    size_t have = 0;
    while (!k_stopping) {
        if (fd < 0) {
            fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                gfx_sleep_ns(100000000);
                continue;
            }
        }
        ssize_t r = read(fd, buf + have, sizeof(buf) - 1 - have);
        if (r <= 0) {
            if (r < 0 && errno != EAGAIN && errno != EINTR) {
                close(fd);
                fd = -1;
            }
            gfx_sleep_ns(20000000);   /* the end for now: wait for more */
            continue;
        }
        have += (size_t)r;
        buf[have] = 0;
        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', have - (size_t)(start - buf)))) {
            *nl = 0;
            command(start);
            start = nl + 1;
        }
        have -= (size_t)(start - buf);
        memmove(buf, start, have);
        if (have == sizeof(buf) - 1)
            have = 0;   /* a line too long: dropped */
    }
    if (fd >= 0)
        close(fd);
}

void gfx_host_boot(void)
{
    const char *dump = getenv("AO_FB_DUMP");
    if (dump && *dump)
        kplat_service_thread(dumper, (void *)dump);
    const char *in = getenv("AO_INPUT");
    if (in && *in)
        kplat_service_thread(reader, (void *)in);
}
