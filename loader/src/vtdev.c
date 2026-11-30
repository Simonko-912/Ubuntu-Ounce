/* SPDX-License-Identifier: MIT
 *
 * /dev/tty0 and /dev/tty1-7: Linux's virtual terminals, as far as X (and
 * chvt, fgconsole, openvt's checks) need them. The display shows one VT at
 * a time (display.h): VT 1 is the text terminal, VT 7 the framebuffer.
 *
 *   - tty1 is the terminal itself: reads, writes, termios and the rest go
 *     to the console's file (tty_open_console), the VT and KD ioctls are
 *     answered here. tty0 is "the active VT" for the ioctls.
 *   - tty2-7 have no text: writes are dropped, reads wait (or EAGAIN), and
 *     termios settings are kept and given back.
 *   - VT_ACTIVATE switches the display (VTs 1 and 7; others: ENXIO);
 *     VT_WAITACTIVE waits for it; VT_OPENQRY answers 7, the framebuffer's.
 *   - KDSETMODE, KDSKBMODE, VT_SETMODE are recorded per VT and given back.
 *     VT_PROCESS's signals are never sent: the display switches by itself
 *     (ZL + ZR + Minus), and a program on VT 7 keeps drawing unseen.
 *   - When the file that put VT 7 in graphics mode goes (X ended or was
 *     killed) VT 7 is text again and, if it was shown, VT 1 comes back.
 *
 * Every wait follows the kill rule (gfx_must_stop), and a signal for the
 * waiter ends it as on Linux: a read is restarted after an SA_RESTART
 * handler, VT_WAITACTIVE fails with EINTR (X tries again).
 */
#include "gfx.h"
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VT_N 8   /* tty0 (the active one) and tty1-7 */

typedef struct {
    int kd_mode;            /* LX_KD_TEXT, LX_KD_GRAPHICS */
    int kb_mode;            /* LX_K_* */
    int leds, kbleds, meta;
    lx_vt_mode mode;
    lx_termios2 tio;
    lx_winsize ws;
    int opens;
    void *graphics_owner;   /* the vtfile that set KD_GRAPHICS */
} vtstate;

typedef struct {
    int vt;                 /* 0: the active VT, for each ioctl */
    kfile *con;             /* tty1: the terminal's file */
} vtfile;

static vtstate g_vt[VT_N];

static void default_termios(lx_termios2 *t)
{
    memset(t, 0, sizeof(*t));
    t->t.c_iflag = 0400 | 02000 | 040000;                    /* ICRNL IXON IUTF8 */
    t->t.c_oflag = 01 | 04;                                  /* OPOST ONLCR */
    t->t.c_cflag = 017 | 060 | 0200 | 02000;                 /* B38400 CS8 CREAD HUPCL */
    t->t.c_lflag = 01 | 02 | 010 | 020 | 040 | 01000 | 04000 | 0100000; /* ISIG ICANON ECHO ECHOE ECHOK ECHOCTL ECHOKE IEXTEN */
    static const uint8_t cc[17] = {3, 0x1c, 0x7f, 0x15, 4, 0, 1, 0, 0x11, 0x13, 0x1a, 0, 0x12, 0x0f, 0x17, 0x16, 0};
    memcpy(t->t.c_cc, cc, sizeof(cc));
    t->c_ispeed = t->c_ospeed = 38400;
}

static int vt_of(const vtfile *v)
{
    int n = v->vt ? v->vt : gfx_vt_active();
    return n > 0 && n < VT_N ? n : 1;
}

/* ---- text ------------------------------------------------------------------- */

static long vt_read(kfile *f, void *buf, size_t len)
{
    vtfile *v = f->priv;
    if (v->con)
        return v->con->ops->read ? v->con->ops->read(v->con, buf, len) : -LX_EIO;
    if (f->flags & LX_O_NONBLOCK)
        return -LX_EAGAIN;
    /* Nothing is ever typed on a VT without text: wait for the end. */
    for (;;) {
        if (gfx_must_stop())
            return -LX_EINTR;
        if (k_signal_interrupts(k_current()))
            return -LX_ERESTARTSYS;
        k_poll_sleep(200000000);
    }
}

static long vt_write(kfile *f, const void *buf, size_t len)
{
    vtfile *v = f->priv;
    if (v->con)
        return v->con->ops->write ? v->con->ops->write(v->con, buf, len) : (long)len;
    return (long)len;
}

static int vt_poll(kfile *f)
{
    vtfile *v = f->priv;
    if (v->con && v->con->ops->poll)
        return v->con->ops->poll(v->con);
    return LX_POLLOUT | LX_POLLWRNORM;
}

/* The terminal ioctls of a VT without text. */
static long text_ioctl(vtstate *s, unsigned long req, uint64_t arg)
{
    task *t = k_task();
    switch (req) {
    case LX_TCGETS:
        return copy_to_user(arg, &s->tio.t, sizeof(s->tio.t)) ? -LX_EFAULT : 0;
    case LX_TCGETS2:
        return copy_to_user(arg, &s->tio, sizeof(s->tio)) ? -LX_EFAULT : 0;
    case LX_TCSETS:
    case LX_TCSETSW:
    case LX_TCSETSF:
        return copy_from_user(&s->tio.t, arg, sizeof(s->tio.t)) ? -LX_EFAULT : 0;
    case LX_TCSETS2:
    case LX_TCSETSW2:
    case LX_TCSETSF2:
        return copy_from_user(&s->tio, arg, sizeof(s->tio)) ? -LX_EFAULT : 0;
    case LX_TIOCGWINSZ:
        return copy_to_user(arg, &s->ws, sizeof(s->ws)) ? -LX_EFAULT : 0;
    case LX_TIOCSWINSZ:
        return copy_from_user(&s->ws, arg, sizeof(s->ws)) ? -LX_EFAULT : 0;
    case LX_TIOCGPGRP: {
        int pg = t ? t->pgid : 1;
        return copy_to_user(arg, &pg, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCGSID: {
        int sid = t ? t->sid : 1;
        return copy_to_user(arg, &sid, 4) ? -LX_EFAULT : 0;
    }
    case LX_FIONREAD: {
        int n = 0;
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCSPGRP:
    case LX_TIOCSCTTY:
    case LX_TIOCNOTTY:
    case LX_TIOCVHANGUP:
    case 0x5409: /* TCSBRK */
    case 0x540a: /* TCXONC */
    case 0x540b: /* TCFLSH */
        return 0;
    }
    return -LX_ENOTTY;
}

/* ---- the VT and KD ioctls ------------------------------------------------------ */

static long wait_active(int n)
{
    while (gfx_vt_active() != n) {
        if (gfx_must_stop() || k_signal_interrupts(k_current()))
            return -LX_EINTR;
        k_poll_sleep(50000000);   /* the display may switch by itself */
    }
    return 0;
}

static long put_int(uint64_t arg, int v) { return copy_to_user(arg, &v, 4) ? -LX_EFAULT : 0; }
static long put_char(uint64_t arg, int v)
{
    char c = (char)v;
    return copy_to_user(arg, &c, 1) ? -LX_EFAULT : 0;
}

static long vt_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    vtfile *v = f->priv;
    int n = vt_of(v);
    vtstate *s = &g_vt[n];
    switch (req) {
    case LX_VT_OPENQRY:
        return put_int(arg, GFX_VT);
    case LX_VT_GETMODE:
        return copy_to_user(arg, &s->mode, sizeof(s->mode)) ? -LX_EFAULT : 0;
    case LX_VT_SETMODE: {
        lx_vt_mode m;
        if (copy_from_user(&m, arg, sizeof(m)))
            return -LX_EFAULT;
        if (m.mode != LX_VT_AUTO && m.mode != LX_VT_PROCESS)
            return -LX_EINVAL;
        s->mode = m;
        return 0;
    }
    case LX_VT_GETSTATE: {
        lx_vt_stat st = {(uint16_t)gfx_vt_active(), 0, 1u << 1};
        for (int i = 2; i < VT_N; i++)
            if (g_vt[i].opens || g_vt[i].kd_mode == LX_KD_GRAPHICS)
                st.v_state |= (uint16_t)(1u << i);
        return copy_to_user(arg, &st, sizeof(st)) ? -LX_EFAULT : 0;
    }
    case LX_VT_ACTIVATE:
        if (!arg || arg > 63)
            return -LX_ENXIO;
        return gfx_vt_switch((int)arg);
    case LX_VT_WAITACTIVE:
        if (!arg || arg > 63)
            return -LX_ENXIO;
        return wait_active((int)arg);
    case LX_VT_SETACTIVATE: {
        struct {
            uint32_t console;
            lx_vt_mode mode;
        } sa;
        if (copy_from_user(&sa, arg, sizeof(sa)))
            return -LX_EFAULT;
        if (!sa.console || sa.console >= VT_N)
            return -LX_ENXIO;
        g_vt[sa.console].mode = sa.mode;
        return gfx_vt_switch((int)sa.console);
    }
    case LX_VT_GETHIFONTMASK: {
        uint16_t z = 0;
        return copy_to_user(arg, &z, 2) ? -LX_EFAULT : 0;
    }
    case LX_VT_SENDSIG:
    case LX_VT_RELDISP:
    case LX_VT_DISALLOCATE:
    case LX_VT_RESIZE:
    case LX_VT_RESIZEX:
    case LX_VT_LOCKSWITCH:
    case LX_VT_UNLOCKSWITCH:
        return 0;
    case LX_VT_WAITEVENT:
        return -LX_EINVAL;
    case LX_KDGETMODE:
        return put_int(arg, s->kd_mode);
    case LX_KDSETMODE:
        if (arg > 3)
            return -LX_EINVAL;
        s->kd_mode = arg == LX_KD_GRAPHICS ? LX_KD_GRAPHICS : LX_KD_TEXT;
        s->graphics_owner = s->kd_mode == LX_KD_GRAPHICS ? v : NULL;
        return 0;
    case LX_KDGKBMODE:
        return put_int(arg, s->kb_mode);
    case LX_KDSKBMODE:
        if (arg > LX_K_OFF)
            return -LX_EINVAL;
        s->kb_mode = (int)arg;
        return 0;
    case LX_KDGKBTYPE:
        return put_char(arg, LX_KB_101);
    case LX_KDGETLED:
        return put_char(arg, s->leds);
    case LX_KDSETLED:
        s->leds = (int)(arg & 0xff);
        return 0;
    case LX_KDGKBLED:
        return put_char(arg, s->kbleds);
    case LX_KDSKBLED:
        s->kbleds = (int)(arg & 0xff);
        return 0;
    case LX_KDGKBMETA:
        return put_int(arg, s->meta);
    case LX_KDSKBMETA:
        if (arg != 3 && arg != 4)   /* K_METABIT, K_ESCPREFIX */
            return -LX_EINVAL;
        s->meta = (int)arg;
        return 0;
    case LX_KDMKTONE:
    case LX_KIOCSOUND:
    case LX_KDSIGACCEPT:
    case LX_KDADDIO:
    case LX_KDDELIO:
    case LX_KDENABIO:
    case LX_KDDISABIO:
        return 0;
    case LX_KDGKBENT:
    case LX_KDSKBENT:
    case LX_KDGKBSENT:
    case LX_KDSKBSENT:
    case LX_KDGKBDIACR:
    case LX_KDGETKEYCODE:
    case LX_KDSETKEYCODE:
    case LX_KDFONTOP:
    case LX_TIOCLINUX:
        return -LX_EINVAL;
    }
    if (v->con)
        return v->con->ops->ioctl ? v->con->ops->ioctl(v->con, req, arg) : -LX_ENOTTY;
    return text_ioctl(s, req, arg);
}

static void vt_close(kfile *f)
{
    vtfile *v = f->priv;
    for (int i = 1; i < VT_N; i++) {
        vtstate *s = &g_vt[i];
        if (s->graphics_owner != v)
            continue;
        /* The graphics program is gone (X ended, or was killed). */
        s->graphics_owner = NULL;
        s->kd_mode = LX_KD_TEXT;
        s->kb_mode = LX_K_UNICODE;
        s->mode = (lx_vt_mode){LX_VT_AUTO, 0, 0, 0, 0};
        if (i == GFX_VT && gfx_vt_active() == GFX_VT)
            gfx_vt_switch(1);
    }
    if (v->vt)
        g_vt[v->vt].opens--;
    if (v->con)
        kfile_put(v->con);
    free(v);
}

static const fops vt_fops = {
    .read = vt_read,
    .write = vt_write,
    .ioctl = vt_ioctl,
    .poll = vt_poll,
    .close = vt_close,
};

static int vt_open(kfile *f, int n)
{
    vtfile *v = calloc(1, sizeof(*v));
    if (!v)
        return -LX_ENOMEM;
    v->vt = n;
    if (n == 1) {
        v->con = tty_open_console();
        if (!v->con) {
            free(v);
            return -LX_ENXIO;
        }
    }
    if (n == GFX_VT)
        gfx_vt7_attach();
    if (n)
        g_vt[n].opens++;
    f->ops = &vt_fops;
    f->priv = v;
    return 0;
}

#define VT_OPEN(n) static int vt_open##n(kfile *f) { return vt_open(f, n); }
VT_OPEN(0)
VT_OPEN(1)
VT_OPEN(2)
VT_OPEN(3)
VT_OPEN(4)
VT_OPEN(5)
VT_OPEN(6)
VT_OPEN(7)

void vtdev_boot(void)
{
    static int (*const opens[VT_N])(kfile *) = {vt_open0, vt_open1, vt_open2, vt_open3,
                                               vt_open4, vt_open5, vt_open6, vt_open7};
    for (int i = 0; i < VT_N; i++) {
        vtstate *s = &g_vt[i];
        s->kd_mode = LX_KD_TEXT;
        s->kb_mode = LX_K_UNICODE;
        s->mode.mode = LX_VT_AUTO;
        default_termios(&s->tio);
        s->ws = (lx_winsize){25, 80, 0, 0};
        char name[16];
        snprintf(name, sizeof(name), "tty%d", i);
        if (synth_register_dev(name, 0620, opens[i], 4, (unsigned)i))
            klog("gfx: /dev/%s exists already", name);
    }
}
