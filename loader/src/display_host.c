/* SPDX-License-Identifier: MIT
 *
 * The display on the PC (display.h). There is no screen, but tests can
 * look at the active VT and type into it, through the display as the
 * console's controller and screen would (input goes to the active VT's
 * subscriber):
 *
 *   AO_SCREENSHOT=path        the active VT is written to path as a PPM
 *                              (P6) at exit, and on the "shot" command
 *   AO_SCREENSHOT_EVERY=N     ... and every N seconds too
 *   AO_DISPLAY_INPUT=path     input commands from a FIFO (made if missing)
 *   AO_DISPLAY_INPUT=tcp:PORT or from a TCP client on 127.0.0.1:PORT
 *
 * (Not AO_INPUT: gfx_host.c reads that one straight into evdev, and two
 * readers of one FIFO would take each other's lines.)
 *
 * With either of the first and the TCP terminal (-p PORT), the shell's
 * terminal is VT 1 (localterm.c), as on the console.
 *
 * Input commands, one per line ('#' starts a comment):
 *   key CODE [VALUE]   EV_KEY; CODE a number or a name (KEY_ENTER, KEY_A,
 *                      KEY_LEFTCTRL, BTN_LEFT, BTN_TOUCH...); VALUE 1 down,
 *                      0 up, 2 repeat; without VALUE: down, then up
 *   text STRING        EV_TEXT for each character of the rest of the line;
 *                      escapes \n \r \t \e \\ \xHH \u{HHHH}
 *   rel CODE VALUE     EV_REL (REL_X, REL_Y, REL_WHEEL or a number)
 *   abs CODE VALUE     EV_ABS (ABS_X, ABS_Y, ABS_MT_* or a number)
 *   ev TYPE CODE VALUE any event
 *   tap X Y            a touch at screen pixel (X, Y): ABS_X, ABS_Y,
 *                      BTN_TOUCH 1, BTN_TOUCH 0
 *   move DX DY         REL_X DX, REL_Y DY
 *   click [CODE]       a button pressed and released (BTN_LEFT)
 *   switch VT, vt VT   display_switch(VT)
 *   shot [PATH]        the active VT as a PPM now (default $AO_SCREENSHOT)
 *   dump PATH          the same, to PATH
 *   dumptext PATH      VT 1's text, one line per row
 *   menudump PATH      the + menu's lines ("" while it is closed; menu.c)
 *   log TEXT           a log line on VT 1 (as klog's are on the console)
 *   sleep MS           waits
 * and input_host.c's: the USB keyboard and mouse, the controllers and +
 * (usbkey, usbmouse, pad, padbtn, padstick, plus, rumbledump...).
 * gfx_host.c's commands are a subset. Each command is done before the next
 * is read; files are written whole (to PATH.tmp, then renamed). The +
 * menu, while open, takes every event (as on the console) and is drawn
 * into the screenshots; AO_MENU_SCREEN=0 stands for the console without a
 * screen for it (display_can_show_menu: + is a hold to quit then).
 */
#define _GNU_SOURCE
#include "kernel.h"
#include "hooks.h"
#include "display.h"
#include "input.h"
#include "localterm.h"
#include "vt.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_VT 63
#define SCREEN_W 1920
#define SCREEN_H 1080

typedef struct {
    display_surface *surf;
    void (*render)(void *);
    void *render_arg;
    void (*sub)(const display_event *, void *);
    void *sub_arg;
} vtslot;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static vtslot g_vt[MAX_VT + 1];
static int g_active = 1;
static int g_switched;      /* display_switch chose the active VT */
static int g_started;

static void start(void);

static int valid(int vt) { return vt >= 1 && vt <= MAX_VT; }

void display_size(int *width, int *height)
{
    *width = SCREEN_W;
    *height = SCREEN_H;
}

void display_register(int vt, display_surface *s)
{
    if (!valid(vt))
        return;
    pthread_mutex_lock(&g_lock);
    g_vt[vt].surf = s;
    /* Until something switches, the lowest VT shows (the terminal). */
    if (!g_switched || !g_vt[g_active].surf)
        for (int i = 1; i <= MAX_VT; i++)
            if (g_vt[i].surf) {
                g_active = i;
                break;
            }
    pthread_mutex_unlock(&g_lock);
    start();
}

void display_unregister(int vt)
{
    if (!valid(vt))
        return;
    pthread_mutex_lock(&g_lock);
    g_vt[vt].surf = NULL;
    g_vt[vt].render = NULL;
    if (g_active == vt)
        for (int i = 1; i <= MAX_VT; i++)
            if (g_vt[i].surf) {
                g_active = i;
                break;
            }
    pthread_mutex_unlock(&g_lock);
}

int display_active(void)
{
    pthread_mutex_lock(&g_lock);
    int a = g_active;
    pthread_mutex_unlock(&g_lock);
    return a;
}

void display_switch(int vt)
{
    if (!valid(vt))
        return;
    pthread_mutex_lock(&g_lock);
    if (g_vt[vt].surf) {
        g_active = vt;
        g_switched = 1;
        g_vt[vt].surf->dirty = 1;
    }
    pthread_mutex_unlock(&g_lock);
}

void display_subscribe(int vt, void (*fn)(const display_event *e, void *arg), void *arg)
{
    if (!valid(vt))
        return;
    pthread_mutex_lock(&g_lock);
    g_vt[vt].sub = fn;
    g_vt[vt].sub_arg = arg;
    pthread_mutex_unlock(&g_lock);
    start();
}

void display_set_render(int vt, void (*fn)(void *arg), void *arg)
{
    if (!valid(vt))
        return;
    pthread_mutex_lock(&g_lock);
    g_vt[vt].render = fn;
    g_vt[vt].render_arg = arg;
    pthread_mutex_unlock(&g_lock);
}

void display_request_keyboard(void)
{
    klog("display: the software keyboard was asked for (the console opens it; the PC has none)");
}

/* ---- events and captures -------------------------------------------------------- */

/* input.h: to VT vt's subscriber; input.c's display_input picks the VT
 * (the + menu first, while it is open, as on the console). */
void display_deliver(int vt, int type, int code, int value)
{
    if (!valid(vt))
        return;
    pthread_mutex_lock(&g_lock);
    vtslot s = g_vt[vt];
    pthread_mutex_unlock(&g_lock);
    if (s.sub) {
        display_event e = {type, code, value};
        s.sub(&e, s.sub_arg);
    }
}

/* A screen for the menu, unless AO_MENU_SCREEN=0: the tests of the
 * console's case without one (gpu_fb=0, the GPU's own presenter). */
int display_can_show_menu(void)
{
    static int shown = -1;
    if (shown < 0) {
        const char *e = getenv("AO_MENU_SCREEN");
        shown = !(e && !strcmp(e, "0"));
    }
    return shown;
}

static void dispatch(int type, int code, int value) { display_input(type, code, value); }

/* The menu's box over a captured row: the surface is the screen scaled
 * (16:9 surfaces exactly), so row y of a surface of size w x h shows
 * screen row y * SCREEN_H / h. */
static void menu_over(uint8_t *row, int y, int w, int h, const menu_overlay *m)
{
    int sy = (int)((int64_t)y * SCREEN_H / h);
    if (!m || sy < m->y || sy >= m->y + m->h)
        return;
    for (int x = 0; x < w; x++) {
        int sx = (int)((int64_t)x * SCREEN_W / w);
        if (sx < m->x || sx >= m->x + m->w)
            continue;
        uint32_t p = m->px[(size_t)(sy - m->y) * (size_t)m->stride + (size_t)(sx - m->x)];
        row[3 * x] = (uint8_t)(p >> 16);
        row[3 * x + 1] = (uint8_t)(p >> 8);
        row[3 * x + 2] = (uint8_t)p;
    }
}

/* Lets the active VT draw, then writes it as a PPM. */
static int capture(const char *path)
{
    pthread_mutex_lock(&g_lock);
    vtslot s = g_vt[g_active];
    pthread_mutex_unlock(&g_lock);
    if (s.render)
        s.render(s.render_arg);
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)gettid());   /* the exit's and a "shot" may meet */
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return -1;
    const menu_overlay *menu = menu_overlay_get();   /* (before the display's lock) */
    pthread_mutex_lock(&g_lock);
    display_surface *d = g_vt[g_active].surf;
    int ok = d != NULL;
    if (d) {
        fprintf(f, "P6\n%d %d\n255\n", d->width, d->height);
        uint8_t *row = malloc((size_t)d->width * 3);
        for (int y = 0; y < d->height && row; y++) {
            const uint32_t *p = d->pixels + (size_t)y * (size_t)d->stride;
            for (int x = 0; x < d->width; x++) {
                row[3 * x] = (uint8_t)(p[x] >> 16);
                row[3 * x + 1] = (uint8_t)(p[x] >> 8);
                row[3 * x + 2] = (uint8_t)p[x];
            }
            menu_over(row, y, d->width, d->height, menu);
            fwrite(row, 3, (size_t)d->width, f);
        }
        free(row);
        d->dirty = 0;
    }
    pthread_mutex_unlock(&g_lock);
    if (fclose(f) || !ok) {
        unlink(tmp);
        return -1;
    }
    return rename(tmp, path);
}

static void final_shot(void *arg)
{
    (void)arg;
    const char *path = getenv("AO_SCREENSHOT");
    if (path && capture(path))
        klog("display: could not write %s", path);
}

/* ---- the input protocol ------------------------------------------------------------- */

static const struct {
    const char *name;
    int code;
} g_names[] = {
    {"KEY_ESC", LXK_ESC}, {"KEY_1", LXK_1}, {"KEY_2", LXK_2}, {"KEY_3", LXK_3}, {"KEY_4", LXK_4},
    {"KEY_5", LXK_5}, {"KEY_6", LXK_6}, {"KEY_7", LXK_7}, {"KEY_8", LXK_8}, {"KEY_9", LXK_9},
    {"KEY_0", LXK_0}, {"KEY_MINUS", LXK_MINUS}, {"KEY_EQUAL", LXK_EQUAL}, {"KEY_BACKSPACE", LXK_BACKSPACE},
    {"KEY_TAB", LXK_TAB}, {"KEY_Q", LXK_Q}, {"KEY_W", LXK_W}, {"KEY_E", LXK_E}, {"KEY_R", LXK_R},
    {"KEY_T", LXK_T}, {"KEY_Y", LXK_Y}, {"KEY_U", LXK_U}, {"KEY_I", LXK_I}, {"KEY_O", LXK_O},
    {"KEY_P", LXK_P}, {"KEY_LEFTBRACE", LXK_LEFTBRACE}, {"KEY_RIGHTBRACE", LXK_RIGHTBRACE},
    {"KEY_ENTER", LXK_ENTER}, {"KEY_LEFTCTRL", LXK_LEFTCTRL}, {"KEY_A", LXK_A}, {"KEY_S", LXK_S},
    {"KEY_D", LXK_D}, {"KEY_F", LXK_F}, {"KEY_G", LXK_G}, {"KEY_H", LXK_H}, {"KEY_J", LXK_J},
    {"KEY_K", LXK_K}, {"KEY_L", LXK_L}, {"KEY_SEMICOLON", LXK_SEMICOLON}, {"KEY_APOSTROPHE", LXK_APOSTROPHE},
    {"KEY_GRAVE", LXK_GRAVE}, {"KEY_LEFTSHIFT", LXK_LEFTSHIFT}, {"KEY_BACKSLASH", LXK_BACKSLASH},
    {"KEY_Z", LXK_Z}, {"KEY_X", LXK_X}, {"KEY_C", LXK_C}, {"KEY_V", LXK_V}, {"KEY_B", LXK_B},
    {"KEY_N", LXK_N}, {"KEY_M", LXK_M}, {"KEY_COMMA", LXK_COMMA}, {"KEY_DOT", LXK_DOT},
    {"KEY_SLASH", LXK_SLASH}, {"KEY_RIGHTSHIFT", LXK_RIGHTSHIFT}, {"KEY_LEFTALT", LXK_LEFTALT},
    {"KEY_SPACE", LXK_SPACE}, {"KEY_CAPSLOCK", LXK_CAPSLOCK}, {"KEY_F1", LXK_F1}, {"KEY_F2", LXK_F2},
    {"KEY_F3", LXK_F3}, {"KEY_F4", LXK_F4}, {"KEY_F5", LXK_F5}, {"KEY_F6", LXK_F6}, {"KEY_F7", LXK_F7},
    {"KEY_F8", LXK_F8}, {"KEY_F9", LXK_F9}, {"KEY_F10", LXK_F10}, {"KEY_F11", LXK_F11}, {"KEY_F12", LXK_F12},
    {"KEY_RIGHTCTRL", LXK_RIGHTCTRL}, {"KEY_RIGHTALT", LXK_RIGHTALT}, {"KEY_HOME", LXK_HOME},
    {"KEY_UP", LXK_UP}, {"KEY_PAGEUP", LXK_PAGEUP}, {"KEY_LEFT", LXK_LEFT}, {"KEY_RIGHT", LXK_RIGHT},
    {"KEY_END", LXK_END}, {"KEY_DOWN", LXK_DOWN}, {"KEY_PAGEDOWN", LXK_PAGEDOWN}, {"KEY_INSERT", LXK_INSERT},
    {"KEY_DELETE", LXK_DELETE}, {"KEY_LEFTMETA", LXK_LEFTMETA}, {"KEY_KPENTER", LXK_KPENTER},
    {"BTN_LEFT", LXK_BTN_LEFT}, {"BTN_RIGHT", LXK_BTN_RIGHT}, {"BTN_MIDDLE", LXK_BTN_MIDDLE},
    {"BTN_TOUCH", LXK_BTN_TOUCH}, {"REL_X", LXK_REL_X}, {"REL_Y", LXK_REL_Y}, {"REL_WHEEL", LXK_REL_WHEEL},
    {"REL_HWHEEL", LXK_REL_HWHEEL}, {"ABS_X", LXK_ABS_X}, {"ABS_Y", LXK_ABS_Y}, {"ABS_MT_SLOT", LXK_ABS_MT_SLOT},
    {"ABS_MT_POSITION_X", LXK_ABS_MT_POSITION_X}, {"ABS_MT_POSITION_Y", LXK_ABS_MT_POSITION_Y},
    {"ABS_MT_TRACKING_ID", LXK_ABS_MT_TRACKING_ID},
};

static int code_of(const char *s)
{
    if (!s)
        return -1;
    char *end;
    long n = strtol(s, &end, 0);
    if (end != s && !*end)
        return (int)n;
    for (size_t i = 0; i < sizeof(g_names) / sizeof(g_names[0]); i++)
        if (!strcmp(g_names[i].name, s))
            return g_names[i].code;
    return -1;
}

/* The rest of a "text" line, with its escapes, as code points. */
static void type_text(const char *s)
{
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t cp = *p++;
        if (cp == '\\' && *p) {
            char e = (char)*p++;
            switch (e) {
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            case 'e': cp = 0x1b; break;
            case 'x': {
                char hex[3] = {0, 0, 0};
                for (int i = 0; i < 2 && isxdigit(*p); i++)
                    hex[i] = (char)*p++;
                cp = (uint32_t)strtoul(hex, NULL, 16);
                break;
            }
            case 'u':
                if (*p == '{') {
                    char *end;
                    cp = (uint32_t)strtoul((const char *)p + 1, &end, 16);
                    p = (const uint8_t *)(*end == '}' ? end + 1 : end);
                }
                break;
            default: cp = (uint8_t)e; break;
            }
        } else if (cp >= 0x80) {
            int more = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : 1;
            cp &= more == 3 ? 0x07 : more == 2 ? 0x0f : 0x1f;
            for (; more && (*p & 0xc0) == 0x80; more--)
                cp = cp << 6 | (*p++ & 0x3f);
        }
        dispatch(DISPLAY_EV_TEXT, 0, (int)cp);
    }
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
    if (input_host_command(line, rest))
        return;   /* the USB keyboard and mouse, the controllers, + (input_host.c) */
    if (!strcmp(line, "text")) {
        type_text(rest);
        return;
    }
    if (!strcmp(line, "log")) {
        lterm_log(rest);
        return;
    }
    char *a[3] = {NULL, NULL, NULL};
    for (int i = 0; i < 3; i++) {
        while (*rest == ' ' || *rest == '\t')
            rest++;
        if (!*rest)
            break;
        a[i] = rest;
        rest += strcspn(rest, " \t");
        if (*rest)
            *rest++ = 0;
    }
    if (!strcmp(line, "key")) {
        int code = code_of(a[0]);
        if (code < 0)
            goto bad;
        if (a[1]) {
            dispatch(DISPLAY_EV_KEY, code, atoi(a[1]));
        } else {
            dispatch(DISPLAY_EV_KEY, code, 1);
            dispatch(DISPLAY_EV_KEY, code, 0);
        }
    } else if (!strcmp(line, "rel") || !strcmp(line, "abs")) {
        int code = code_of(a[0]);
        if (code < 0 || !a[1])
            goto bad;
        dispatch(line[0] == 'r' ? DISPLAY_EV_REL : DISPLAY_EV_ABS, code, atoi(a[1]));
    } else if (!strcmp(line, "ev")) {
        if (!a[2])
            goto bad;
        dispatch(atoi(a[0]), code_of(a[1]), atoi(a[2]));
    } else if (!strcmp(line, "tap")) {
        if (!a[1])
            goto bad;
        dispatch(DISPLAY_EV_ABS, LXK_ABS_X, atoi(a[0]));
        dispatch(DISPLAY_EV_ABS, LXK_ABS_Y, atoi(a[1]));
        dispatch(DISPLAY_EV_KEY, LXK_BTN_TOUCH, 1);
        dispatch(DISPLAY_EV_KEY, LXK_BTN_TOUCH, 0);
    } else if (!strcmp(line, "move")) {
        if (!a[1])
            goto bad;
        dispatch(DISPLAY_EV_REL, LXK_REL_X, atoi(a[0]));
        dispatch(DISPLAY_EV_REL, LXK_REL_Y, atoi(a[1]));
    } else if (!strcmp(line, "click")) {
        int code = a[0] ? code_of(a[0]) : LXK_BTN_LEFT;
        if (code < 0)
            goto bad;
        dispatch(DISPLAY_EV_KEY, code, 1);
        dispatch(DISPLAY_EV_KEY, code, 0);
    } else if (!strcmp(line, "switch") || !strcmp(line, "vt")) {
        display_switch(a[0] ? atoi(a[0]) : 1);
    } else if (!strcmp(line, "shot") || !strcmp(line, "dump")) {
        const char *path = a[0] ? a[0] : getenv("AO_SCREENSHOT");
        if (!path || capture(path))
            klog("display: %s: cannot write %s", line, path ? path : "(no path: set AO_SCREENSHOT)");
    } else if (!strcmp(line, "dumptext")) {
        if (!a[0])
            goto bad;
        char tmp[1024];
        snprintf(tmp, sizeof(tmp), "%s.tmp", a[0]);
        if (lterm_dump_text(tmp) || rename(tmp, a[0]))
            klog("display: dumptext: cannot write %s", a[0]);
    } else if (!strcmp(line, "menudump")) {
        if (!a[0])
            goto bad;
        char tmp[1024], text[2048];
        snprintf(tmp, sizeof(tmp), "%s.tmp", a[0]);
        size_t n = menu_text(text, sizeof(text));
        FILE *f = fopen(tmp, "w");
        if (!f || fwrite(text, 1, n, f) != n || fclose(f) || rename(tmp, a[0]))
            klog("display: menudump: cannot write %s", a[0]);
    } else if (!strcmp(line, "sleep")) {
        int ms = a[0] ? atoi(a[0]) : 0;
        struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    } else {
        goto bad;
    }
    return;
bad:
    klog("display: input: cannot do \"%s\"", line);
}

/* ---- the thread --------------------------------------------------------------------- */

typedef struct {
    int fd;          /* the FIFO, or the TCP client */
    int listen_fd;
    char buf[8192];
    size_t len;
} input_src;

static int open_input(input_src *in, const char *spec)
{
    in->fd = in->listen_fd = -1;
    in->len = 0;
    if (!spec)
        return 0;
    if (!strncmp(spec, "tcp:", 4)) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = AF_INET;
        a.sin_port = htons((uint16_t)atoi(spec + 4));
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 1)) {
            klog("display: cannot listen on %s", spec);
            if (fd >= 0)
                close(fd);
            return -1;
        }
        in->listen_fd = fd;
        return 0;
    }
    struct stat st;
    if (stat(spec, &st) && mkfifo(spec, 0600)) {
        klog("display: cannot make the FIFO %s", spec);
        return -1;
    }
    /* Read-write: the FIFO keeps a writer, so it never reads as ended
     * between the test's writes. */
    in->fd = open(spec, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (in->fd < 0) {
        klog("display: cannot open %s", spec);
        return -1;
    }
    return 0;
}

static void take_input(input_src *in)
{
    for (;;) {
        if (in->len == sizeof(in->buf))
            in->len = 0;   /* a line this long is nonsense */
        ssize_t n = read(in->fd, in->buf + in->len, sizeof(in->buf) - in->len);
        if (n <= 0) {
            if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                if (in->listen_fd >= 0) {
                    close(in->fd);   /* the TCP client left */
                    in->fd = -1;
                }
            }
            return;
        }
        in->len += (size_t)n;
        char *start = in->buf, *nl;
        while ((nl = memchr(start, '\n', in->len - (size_t)(start - in->buf)))) {
            *nl = 0;
            if (nl > start && nl[-1] == '\r')
                nl[-1] = 0;
            command(start);
            start = nl + 1;
        }
        in->len -= (size_t)(start - in->buf);
        memmove(in->buf, start, in->len);
    }
}

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void display_thread(void *arg)
{
    (void)arg;
    input_src in;
    open_input(&in, getenv("AO_DISPLAY_INPUT"));
    const char *shot = getenv("AO_SCREENSHOT");
    const char *every_s = getenv("AO_SCREENSHOT_EVERY");
    uint64_t every = every_s ? (uint64_t)(atof(every_s) * 1000) : 0;
    uint64_t next = now_ms() + every;
    while (!k_stopping) {
        struct pollfd pf[2];
        int n = 0;
        if (in.fd >= 0)
            pf[n++] = (struct pollfd){in.fd, POLLIN, 0};
        else if (in.listen_fd >= 0)
            pf[n++] = (struct pollfd){in.listen_fd, POLLIN, 0};
        int r = n ? poll(pf, (nfds_t)n, 100) : (usleep(100000), 0);
        if (k_stopping)
            break;
        if (r > 0 && in.fd >= 0 && (pf[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            take_input(&in);
        } else if (r > 0 && in.listen_fd >= 0 && in.fd < 0 && (pf[0].revents & POLLIN)) {
            in.fd = accept4(in.listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            in.len = 0;
        }
        lterm_input_retry();   /* typed bytes that found k_lock held (localterm.c) */
        if (every && shot && now_ms() >= next) {
            capture(shot);
            next += every;
        }
    }
    if (in.fd >= 0)
        close(in.fd);
    if (in.listen_fd >= 0)
        close(in.listen_fd);
}

/* On first use, when a test asked for the display. */
static void start(void)
{
    const char *shot = getenv("AO_SCREENSHOT"), *input = getenv("AO_DISPLAY_INPUT");
    if (!shot && !input)
        return;
    pthread_mutex_lock(&g_lock);
    int first = !g_started;
    g_started = 1;
    pthread_mutex_unlock(&g_lock);
    if (!first)
        return;
    if (shot)
        k_on_shutdown(final_shot, NULL);
    kplat_service_thread(display_thread, NULL);
    klog("display (PC): %s%s%s%s", shot ? "screenshots to " : "", shot ? shot : "", input ? ", input from " : "",
         input ? input : "");
}
