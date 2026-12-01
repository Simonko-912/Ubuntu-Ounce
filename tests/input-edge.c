/* SPDX-License-Identifier: MIT
 *
 * The input devices' kernel interface (evdev, joydev, force feedback,
 * /sys/class/input, /proc/bus/input, hot-plug), checked against Linux's own
 * headers (tests/input-test.sh). No libc: raw system calls, so that the
 * answers are the loader's, not a libc's.
 *
 *   input-edge abi     the numbers the loader uses (its evdev.c, written
 *                      out here) against the kernel headers this is built
 *                      with: struct sizes and offsets, ioctl numbers, codes.
 *                      Runs under plain qemu-aarch64 (Linux) and the loader.
 *   input-edge check   the devices' answers, under the loader only (the
 *                      PC's own /dev/input is its user's keyboard and mouse:
 *                      never touched). The controller comes and goes with
 *                      the test's AO_INPUT commands: at each "WAIT <step>"
 *                      line the test sends the step's commands, and this
 *                      waits (10 s at most) for what they do.
 *   input-edge rumble /dev/input/eventN
 *   input-edge js /dev/input/jsN SECONDS
 *                      by hand, on the console (tests/console-input.md):
 *                      a game's rumble, joydev's events.
 *
 * Prints "input-edge: all ok" (or "input-edge abi: ok") and exits 0, or a
 * line per difference and exits 1.
 */
#include <linux/input.h>
#include <linux/joystick.h>
#include <stddef.h>

typedef unsigned long u64;
typedef long i64;

#define NR_ioctl 29
#define NR_openat 56
#define NR_close 57
#define NR_read 63
#define NR_write 64
#define NR_ppoll 73
#define NR_readlinkat 78
#define NR_exit_group 94
#define NR_nanosleep 101

#define AT_FDCWD (-100)
#define O_RDONLY 0
#define O_RDWR 2
#define O_NONBLOCK 04000
#define O_CLOEXEC 02000000
#define ENOENT 2
#define EAGAIN 11
#define EACCES 13
#define ENODEV 19
#define EINVAL 22

static i64 sc(i64 n, i64 a, i64 b, i64 c, i64 d)
{
    register i64 x8 __asm__("x8") = n;
    register i64 x0 __asm__("x0") = a;
    register i64 x1 __asm__("x1") = b;
    register i64 x2 __asm__("x2") = c;
    register i64 x3 __asm__("x3") = d;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory", "cc");
    return x0;
}

static u64 len(const char *s)
{
    u64 n = 0;
    while (s[n])
        n++;
    return n;
}

static void put(const char *s) { sc(NR_write, 1, (i64)s, (i64)len(s), 0); }

static void put_num(i64 v)
{
    char b[24];
    int i = 23;
    int neg = v < 0;
    u64 u = neg ? (u64)-v : (u64)v;
    b[i] = 0;
    do {
        b[--i] = (char)('0' + u % 10);
        u /= 10;
    } while (u);
    if (neg)
        b[--i] = '-';
    put(b + i);
}

static int failures;

static void expect(const char *what, i64 got, i64 want)
{
    if (got == want)
        return;
    failures++;
    put("FAIL ");
    put(what);
    put(": got ");
    put_num(got);
    put(", wanted ");
    put_num(want);
    put("\n");
}

static int has(const char *hay, i64 n, const char *needle)
{
    u64 l = len(needle);
    for (i64 i = 0; i + (i64)l <= n; i++) {
        u64 k = 0;
        while (k < l && hay[i + k] == needle[k])
            k++;
        if (k == l)
            return 1;
    }
    return 0;
}

static void expect_text(const char *what, const char *buf, i64 n, const char *needle, int want)
{
    if (has(buf, n, needle) == want)
        return;
    failures++;
    put("FAIL ");
    put(what);
    put(want ? ": no \"" : ": has \"");
    put(needle);
    put("\"\n");
}

static void sleep_ms(long ms)
{
    struct {
        long s, ns;
    } ts = {ms / 1000, (ms % 1000) * 1000000L};
    sc(NR_nanosleep, (i64)&ts, 0, 0, 0);
}

static i64 open_path(const char *p, int flags) { return sc(NR_openat, AT_FDCWD, (i64)p, flags | O_CLOEXEC, 0); }

/* A whole small file (/proc, /sys): its length, or -errno. */
static i64 slurp(const char *p, char *buf, i64 cap)
{
    i64 fd = open_path(p, O_RDONLY);
    if (fd < 0)
        return fd;
    i64 n = 0;
    for (;;) {
        i64 r = sc(NR_read, fd, (i64)(buf + n), cap - 1 - n, 0);
        if (r <= 0)
            break;
        n += r;
    }
    buf[n] = 0;
    sc(NR_close, fd, 0, 0, 0);
    return n;
}

static int bit(const unsigned long *b, int i) { return (int)((b[i / 64] >> (i % 64)) & 1); }

/* ---- abi ---------------------------------------------------------------------------- */

static void abi(void)
{
    /* evdev.c's numbers, as the loader has them. */
    expect("sizeof(struct input_event)", sizeof(struct input_event), 24);
    expect("sizeof(struct ff_effect)", sizeof(struct ff_effect), 48);
    expect("offsetof(struct ff_effect, u)", offsetof(struct ff_effect, u), 16);
    expect("offsetof(struct ff_effect, replay.length)", offsetof(struct ff_effect, replay.length), 10);
    expect("offsetof(struct ff_effect, replay.delay)", offsetof(struct ff_effect, replay.delay), 12);
    expect("offsetof(ff_effect, u.rumble.weak_magnitude)", offsetof(struct ff_effect, u.rumble.weak_magnitude), 18);
    expect("EVIOCSFF", (i64)EVIOCSFF, 0x40304580);
    expect("EVIOCRMFF", (i64)EVIOCRMFF, 0x40044581);
    expect("EVIOCGEFFECTS", (i64)EVIOCGEFFECTS, 0x80044584);
    expect("sizeof(struct js_event)", sizeof(struct js_event), 8);
    expect("sizeof(struct js_corr)", sizeof(struct js_corr), 36);
    expect("JSIOCGVERSION", (i64)JSIOCGVERSION, 0x80046a01);
    expect("JSIOCGAXES", (i64)JSIOCGAXES, 0x80016a11);
    expect("JSIOCGBUTTONS", (i64)JSIOCGBUTTONS, 0x80016a12);
    expect("JSIOCSCORR", (i64)JSIOCSCORR, 0x40246a21);
    expect("JSIOCGCORR", (i64)JSIOCGCORR, 0x80246a22);
    expect("JSIOCGAXMAP", (i64)JSIOCGAXMAP, 0x80406a32);
    expect("JSIOCGBTNMAP", (i64)JSIOCGBTNMAP, 0x84006a34);
    expect("JS_VERSION", JS_VERSION, 0x020100);
    expect("BTN_SOUTH", BTN_SOUTH, 0x130);
    expect("BTN_EAST", BTN_EAST, 0x131);
    expect("BTN_NORTH", BTN_NORTH, 0x133);
    expect("BTN_WEST", BTN_WEST, 0x134);
    expect("BTN_START", BTN_START, 0x13b);
    expect("BTN_THUMBR", BTN_THUMBR, 0x13e);
    expect("ABS_HAT0Y", ABS_HAT0Y, 0x11);
    expect("FF_RUMBLE", FF_RUMBLE, 0x50);
    expect("FF_GAIN", FF_GAIN, 0x60);
    expect("BTN_SIDE", BTN_SIDE, 0x113);
    expect("BTN_EXTRA", BTN_EXTRA, 0x114);
    expect("KEY_KPENTER", KEY_KPENTER, 96);
    expect("KEY_F12", KEY_F12, 88);
    expect("KEY_SYSRQ", KEY_SYSRQ, 99);
    put(failures ? "input-edge abi: failed\n" : "input-edge abi: ok\n");
}

/* ---- check (under the loader) ----------------------------------------------------- */

/* Waits (10 s at most) for path to open (0: it did) or to fail (-errno). */
static i64 wait_open(const char *p, int want_ok, int flags)
{
    for (int i = 0; i < 200; i++) {
        i64 fd = open_path(p, flags);
        if ((fd >= 0) == want_ok)
            return fd;
        if (fd >= 0)
            sc(NR_close, fd, 0, 0, 0);
        sleep_ms(50);
    }
    return want_ok ? -1 : 0;
}

/* The next input_event within ms (0: none came). */
static int next_event(i64 fd, struct input_event *e, int ms)
{
    struct {
        int fd;
        short events, revents;
    } pf = {(int)fd, 1, 0};
    struct {
        long s, ns;
    } ts = {ms / 1000, (ms % 1000) * 1000000L};
    if (sc(NR_ppoll, (i64)&pf, 1, (i64)&ts, 0) <= 0)
        return 0;
    return sc(NR_read, fd, (i64)e, sizeof(*e), 0) == (i64)sizeof(*e);
}

/* Reads events until one of type/code with value, within ms: 1 if seen. */
static int seen(i64 fd, int type, int code, int value, int ms)
{
    struct input_event e;
    for (int t = 0; t < ms; t += 50)
        while (next_event(fd, &e, 50))
            if (e.type == type && e.code == code && e.value == value)
                return 1;
    return 0;
}

static void wait_step(const char *step)
{
    put("WAIT ");
    put(step);
    put("\n");
}

static void check(void)
{
    /* (EVIOCGNAME asks for 256 bytes of it: an ioctl number's size field
     * has 14 bits, and 16384 would spill into its direction.) */
    static char buf[16384];
    i64 n;

    /* The keyboard: its version, name and autorepeat. */
    i64 kbd = open_path("/dev/input/event0", O_RDWR);
    expect("open event0", kbd >= 0 ? 0 : kbd, 0);
    if (kbd >= 0) {
        int v = 0;
        expect("EVIOCGVERSION", sc(NR_ioctl, kbd, EVIOCGVERSION, (i64)&v, 0), 0);
        expect("evdev version", v, 0x010001);
        n = sc(NR_ioctl, kbd, EVIOCGNAME(256), (i64)buf, 0);
        expect("EVIOCGNAME(event0) length", n, (i64)len("ubuntu-ounce keyboard") + 1);
        unsigned int rep[2] = {0, 0}, set[2] = {500, 50};
        expect("EVIOCGREP", sc(NR_ioctl, kbd, EVIOCGREP, (i64)rep, 0), 0);
        expect("REP_DELAY", rep[0], 250);
        expect("REP_PERIOD", rep[1], 33);
        sc(NR_ioctl, kbd, EVIOCSREP, (i64)set, 0);
        sc(NR_ioctl, kbd, EVIOCGREP, (i64)rep, 0);
        expect("REP_DELAY after EVIOCSREP", rep[0], 500);
        set[0] = 250, set[1] = 33;
        sc(NR_ioctl, kbd, EVIOCSREP, (i64)set, 0);
        /* A reader revoked (EVIOCREVOKE) can no longer write either: its
         * LEDs are not set (evdev_write: ENODEV). */
        struct input_event led = {.type = EV_LED, .code = LED_CAPSL, .value = 1};
        expect("write of an LED", sc(NR_write, kbd, (i64)&led, sizeof(led), 0), (i64)sizeof(led));
        led.value = 0;
        sc(NR_write, kbd, (i64)&led, sizeof(led), 0);
        expect("EVIOCREVOKE", sc(NR_ioctl, kbd, EVIOCREVOKE, 0, 0), 0);
        expect("write after EVIOCREVOKE", sc(NR_write, kbd, (i64)&led, sizeof(led), 0), -ENODEV);
        sc(NR_close, kbd, 0, 0, 0);
    }

    /* No controller yet: its nodes say ENODEV, /sys and /proc know nothing. */
    expect("event3 without a controller", open_path("/dev/input/event3", O_RDONLY), -ENODEV);
    expect("js0 without a controller", open_path("/dev/input/js0", O_RDONLY), -ENODEV);
    n = slurp("/proc/bus/input/devices", buf, sizeof(buf));
    expect_text("/proc/bus/input/devices", buf, n, "N: Name=\"ubuntu-ounce keyboard\"", 1);
    expect_text("/proc/bus/input/devices", buf, n, "H: Handlers=sysrq kbd leds event0", 1);
    expect_text("/proc/bus/input/devices before a controller", buf, n, "Nintendo", 0);
    n = sc(NR_readlinkat, AT_FDCWD, (i64)"/sys/class/input/event0", (i64)buf, sizeof(buf));
    buf[n > 0 ? n : 0] = 0;
    expect_text("/sys/class/input/event0", buf, n, "../../devices/virtual/input/input0/event0", 1);
    expect("/sys/class/input/event3 without a controller",
           sc(NR_readlinkat, AT_FDCWD, (i64)"/sys/class/input/event3", (i64)buf, sizeof(buf)), -ENOENT);
    n = slurp("/sys/dev/char/13:64/device/name", buf, sizeof(buf));
    expect_text("/sys/dev/char/13:64/device/name", buf, n, "ubuntu-ounce keyboard\n", 1);

    /* A Pro Controller connects (pad 1 pro). */
    wait_step("connect");
    i64 pad = wait_open("/dev/input/event3", 1, O_RDWR);
    expect("event3 opens once a controller is there", pad >= 0 ? 0 : pad, 0);
    if (pad < 0) {
        put("input-edge: no controller came\n");
        sc(NR_exit_group, 1, 0, 0, 0);
    }
    n = sc(NR_ioctl, pad, EVIOCGNAME(256), (i64)buf, 0);
    expect_text("EVIOCGNAME(event3)", buf, n, "Nintendo Switch Pro Controller", 1);
    struct input_id id;
    sc(NR_ioctl, pad, EVIOCGID, (i64)&id, 0);
    expect("bustype", id.bustype, BUS_HOST);
    expect("vendor", id.vendor, 0x057e);
    expect("product", id.product, 0x2009);
    unsigned long evbits[1] = {0}, keybits[KEY_MAX / 64 + 1] = {0}, absbits[1] = {0};
    sc(NR_ioctl, pad, EVIOCGBIT(0, sizeof(evbits)), (i64)evbits, 0);
    sc(NR_ioctl, pad, EVIOCGBIT(EV_KEY, sizeof(keybits)), (i64)keybits, 0);
    sc(NR_ioctl, pad, EVIOCGBIT(EV_ABS, sizeof(absbits)), (i64)absbits, 0);
    expect("EV_FF", bit(evbits, EV_FF), 1);
    expect("EV_ABS", bit(evbits, EV_ABS), 1);
    expect("EV_REL (a gamepad has none)", bit(evbits, EV_REL), 0);
    static const int keys[] = {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_TL2, BTN_TR2,
                               BTN_SELECT, BTN_START, BTN_THUMBL, BTN_THUMBR};
    int nkeys = 0;
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
        nkeys += bit(keybits, keys[i]);
    expect("the gamepad spec's buttons", nkeys, 12);
    expect("BTN_GAMEPAD (BTN_SOUTH)", bit(keybits, BTN_GAMEPAD), 1);
    expect("KEY_A (a gamepad is no keyboard)", bit(keybits, KEY_A), 0);
    expect("ABS_X, Y, RX, RY, HAT0X, HAT0Y", (i64)absbits[0], (1L << ABS_X | 1L << ABS_Y | 1L << ABS_RX | 1L << ABS_RY |
                                                           1L << ABS_HAT0X | 1L << ABS_HAT0Y));
    struct input_absinfo ai;
    sc(NR_ioctl, pad, EVIOCGABS(ABS_X), (i64)&ai, 0);
    expect("ABS_X minimum", ai.minimum, -32767);
    expect("ABS_X maximum", ai.maximum, 32767);
    expect("ABS_X fuzz", ai.fuzz, 250);
    expect("ABS_X flat", ai.flat, 500);
    sc(NR_ioctl, pad, EVIOCGABS(ABS_HAT0Y), (i64)&ai, 0);
    expect("ABS_HAT0Y range", ai.maximum - ai.minimum, 2);
    int neff = 0;
    sc(NR_ioctl, pad, EVIOCGEFFECTS, (i64)&neff, 0);
    expect("EVIOCGEFFECTS", neff, 16);
    n = slurp("/sys/class/input/event3/device/name", buf, sizeof(buf));
    expect_text("/sys/class/input/event3/device/name", buf, n, "Nintendo Switch Pro Controller\n", 1);
    n = slurp("/sys/devices/virtual/input/input3/capabilities/ev", buf, sizeof(buf));
    expect_text("capabilities/ev", buf, n, "20000b\n", 1);
    n = slurp("/sys/devices/virtual/input/input3/event3/uevent", buf, sizeof(buf));
    expect_text("event3/uevent", buf, n, "DEVNAME=input/event3", 1);
    n = slurp("/sys/devices/virtual/input/input3/modalias", buf, sizeof(buf));
    expect_text("modalias", buf, n, "input:b0019v057Ep2009e0001-e0,1,3,15,k130,131,133,134,136,137,138,139,13A,13B,13D,13E,ra0,1,3,4,10,11,", 1);
    n = slurp("/proc/bus/input/devices", buf, sizeof(buf));
    expect_text("/proc/bus/input/devices with a controller", buf, n, "H: Handlers=event3 js0", 1);
    /* FF_RUMBLE (80) and FF_GAIN (96): both in the second long. */
    expect_text("/proc/bus/input/devices with a controller", buf, n, "B: FF=100010000 0\n", 1);

    /* Force feedback: an upload takes an id, others are refused. */
    struct ff_effect e;
    for (unsigned i = 0; i < sizeof(e); i++)
        ((char *)&e)[i] = 0;
    e.type = FF_RUMBLE;
    e.id = -1;
    e.u.rumble.strong_magnitude = 0x8000;
    e.u.rumble.weak_magnitude = 0x4000;
    e.replay.length = 0;
    expect("EVIOCSFF", sc(NR_ioctl, pad, EVIOCSFF, (i64)&e, 0), 0);
    expect("EVIOCSFF's id", e.id, 0);
    struct ff_effect bad = e;
    bad.type = FF_PERIODIC;
    bad.id = -1;
    expect("EVIOCSFF of FF_PERIODIC", sc(NR_ioctl, pad, EVIOCSFF, (i64)&bad, 0), -EINVAL);
    expect("EVIOCRMFF of an id not in use", sc(NR_ioctl, pad, EVIOCRMFF, 5, 0), -EINVAL);
    expect("EVIOCSFF of the same id (an update)", sc(NR_ioctl, pad, EVIOCSFF, (i64)&e, 0), 0);
    struct input_event play = {.type = EV_FF, .code = (unsigned short)e.id, .value = 1};
    expect("write EV_FF (play)", sc(NR_write, pad, (i64)&play, sizeof(play), 0), (i64)sizeof(play));
    wait_step("rumble");
    sleep_ms(1500);
    play.value = 0;
    sc(NR_write, pad, (i64)&play, sizeof(play), 0);
    wait_step("rumble-off");
    sleep_ms(800);

    /* Its events: A is BTN_EAST, the stick ABS_X, each in a packet. */
    wait_step("buttons");
    expect("BTN_EAST 1", seen(pad, EV_KEY, BTN_EAST, 1, 10000), 1);
    expect("ABS_X 32767", seen(pad, EV_ABS, ABS_X, 32767, 10000), 1);
    expect("BTN_EAST 0", seen(pad, EV_KEY, BTN_EAST, 0, 10000), 1);

    /* joydev: its startup events, its numbering, its name. */
    i64 js = open_path("/dev/input/js0", O_RDONLY | O_NONBLOCK);
    expect("open js0", js >= 0 ? 0 : js, 0);
    if (js >= 0) {
        struct js_event je[64];
        n = sc(NR_read, js, (i64)je, sizeof(je), 0);
        int ib = 0, ia = 0, x = -99999;
        for (i64 i = 0; i < n / (i64)sizeof(je[0]); i++) {
            ib += je[i].type == (JS_EVENT_BUTTON | JS_EVENT_INIT);
            ia += je[i].type == (JS_EVENT_AXIS | JS_EVENT_INIT);
            if (je[i].type == (JS_EVENT_AXIS | JS_EVENT_INIT) && je[i].number == 0)
                x = je[i].value;
        }
        expect("js INIT buttons", ib, 12);
        expect("js INIT axes", ia, 6);
        expect("js axis 0 (ABS_X at 32767)", x, 32767);
        unsigned char na = 0, nb = 0;
        sc(NR_ioctl, js, JSIOCGAXES, (i64)&na, 0);
        sc(NR_ioctl, js, JSIOCGBUTTONS, (i64)&nb, 0);
        expect("JSIOCGAXES", na, 6);
        expect("JSIOCGBUTTONS", nb, 12);
        unsigned int v = 0;
        sc(NR_ioctl, js, JSIOCGVERSION, (i64)&v, 0);
        expect("JSIOCGVERSION", v, JS_VERSION);
        n = sc(NR_ioctl, js, JSIOCGNAME(64), (i64)buf, 0);
        expect("JSIOCGNAME's length", n, (i64)len("Nintendo Switch Pro Controller") + 1);
        unsigned char axmap[ABS_CNT];
        sc(NR_ioctl, js, JSIOCGAXMAP, (i64)axmap, 0);
        expect("JSIOCGAXMAP[2]", axmap[2], ABS_RX);
        expect("JSIOCGAXMAP[5]", axmap[5], ABS_HAT0Y);
        unsigned short btnmap[KEY_MAX - BTN_MISC + 1];
        sc(NR_ioctl, js, JSIOCGBTNMAP, (i64)btnmap, 0);
        expect("JSIOCGBTNMAP[0]", btnmap[0], BTN_SOUTH);
        expect("JSIOCGBTNMAP[1]", btnmap[1], BTN_EAST);
        expect("JSIOCGBTNMAP[9]", btnmap[9], BTN_START);
        expect("js read, nothing new", sc(NR_read, js, (i64)je, sizeof(je), 0), -EAGAIN);
        wait_step("js");
        int got = 0;
        for (int t = 0; t < 200 && !got; t++) {
            n = sc(NR_read, js, (i64)je, sizeof(je), 0);
            for (i64 i = 0; i < n / (i64)sizeof(je[0]); i++)
                got |= je[i].type == JS_EVENT_BUTTON && je[i].number == 0 && je[i].value == 1;
            sleep_ms(50);
        }
        expect("js button 0 (B: BTN_SOUTH) pressed", got, 1);
    }

    /* It goes (pad 1 none): ENODEV for the readers, the nodes, /sys. */
    wait_step("disconnect");
    struct input_event ev;
    i64 r = 0;
    for (int t = 0; t < 200; t++) {
        r = sc(NR_read, pad, (i64)&ev, sizeof(ev), 0);
        if (r == -ENODEV)
            break;
        sleep_ms(50);
    }
    expect("read of a gone controller", r, -ENODEV);
    /* Nor its effects: a file kept from before the unplug plays nothing
     * on the next controller in the slot (evdev_write: ENODEV). */
    struct input_event gone_play = {.type = EV_FF, .code = 0, .value = 1};
    expect("write to a gone controller", sc(NR_write, pad, (i64)&gone_play, sizeof(gone_play), 0), -ENODEV);
    if (js >= 0) {
        struct js_event je;
        expect("js read of a gone controller", sc(NR_read, js, (i64)&je, sizeof(je), 0), -ENODEV);
        sc(NR_close, js, 0, 0, 0);
    }
    sc(NR_close, pad, 0, 0, 0);
    expect("event3 after the controller went", open_path("/dev/input/event3", O_RDONLY), -ENODEV);
    expect("/sys/class/input/event3 after it went",
           sc(NR_readlinkat, AT_FDCWD, (i64)"/sys/class/input/event3", (i64)buf, sizeof(buf)), -ENOENT);

    /* Another (pad 2 joydual) takes the free slot: event3 again. */
    wait_step("reconnect");
    pad = wait_open("/dev/input/event3", 1, O_RDONLY);
    expect("event3 for the next controller", pad >= 0 ? 0 : pad, 0);
    if (pad >= 0) {
        n = sc(NR_ioctl, pad, EVIOCGNAME(256), (i64)buf, 0);
        expect_text("EVIOCGNAME of the pair", buf, n, "Nintendo Switch Combined Joy-Cons", 1);
        sc(NR_close, pad, 0, 0, 0);
    }
    put(failures ? "input-edge: failed\n" : "input-edge: all ok\n");
}

/* ---- by hand, on the console (tests/console-input.md) ------------------------------ */

/* input-edge rumble DEV: a game's FF_RUMBLE, the strong motor for a second,
 * then the weak one. */
static void rumble(const char *dev)
{
    i64 fd = open_path(dev, O_RDWR);
    if (fd < 0) {
        put("input-edge rumble: cannot open the device: ");
        put_num(fd);
        put("\n");
        failures++;
        return;
    }
    struct ff_effect e;
    for (unsigned i = 0; i < sizeof(e); i++)
        ((char *)&e)[i] = 0;
    e.type = FF_RUMBLE;
    e.id = -1;
    e.replay.length = 1000;
    for (int k = 0; k < 2; k++) {
        e.u.rumble.strong_magnitude = k ? 0 : 0xffff;
        e.u.rumble.weak_magnitude = k ? 0xffff : 0;
        i64 r = sc(NR_ioctl, fd, EVIOCSFF, (i64)&e, 0);
        expect(k ? "EVIOCSFF (weak)" : "EVIOCSFF (strong)", r, 0);
        struct input_event play = {.type = EV_FF, .code = (unsigned short)e.id, .value = 1};
        sc(NR_write, fd, (i64)&play, sizeof(play), 0);
        put(k ? "the weak motor, a second\n" : "the strong motor, a second\n");
        sleep_ms(1200);
    }
    sc(NR_close, fd, 0, 0, 0);
    put(failures ? "input-edge rumble: failed\n" : "input-edge rumble: done\n");
}

/* input-edge js DEV SECONDS: joydev's events as they come, as jstest
 * --event prints them. */
static void js_watch(const char *dev, long seconds)
{
    i64 fd = open_path(dev, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        put("input-edge js: cannot open the device: ");
        put_num(fd);
        put("\n");
        failures++;
        return;
    }
    for (long t = 0; t < seconds * 20; t++) {
        struct js_event je[32];
        i64 n = sc(NR_read, fd, (i64)je, sizeof(je), 0);
        for (i64 i = 0; i < n / (i64)sizeof(je[0]); i++) {
            put("Event: type ");
            put_num(je[i].type);
            put(", time ");
            put_num(je[i].time);
            put(", number ");
            put_num(je[i].number);
            put(", value ");
            put_num(je[i].value);
            put("\n");
        }
        sleep_ms(50);
    }
    sc(NR_close, fd, 0, 0, 0);
}

static long to_num(const char *s)
{
    long v = 0;
    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return v;
}

__attribute__((used)) void cmain(u64 *sp)
{
    i64 argc = (i64)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc >= 2 && argv[1][0] == 'a') {
        abi();
    } else if (argc >= 2 && argv[1][0] == 'c') {
        check();
    } else if (argc >= 3 && argv[1][0] == 'r') {
        rumble(argv[2]);
    } else if (argc >= 4 && argv[1][0] == 'j') {
        js_watch(argv[2], to_num(argv[3]));
    } else {
        put("usage: input-edge abi | check | rumble /dev/input/eventN | js /dev/input/jsN SECONDS\n");
        sc(NR_exit_group, 2, 0, 0, 0);
    }
    sc(NR_exit_group, failures ? 1 : 0, 0, 0, 0);
}

__asm__(".text\n"
        ".global _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "    mov x0, sp\n"
        "    and sp, x0, #~15\n"
        "    bl cmain\n"
        "    mov x0, #3\n"
        "    mov x8, #94\n"
        "    svc #0\n"
        ".size _start, . - _start\n");
