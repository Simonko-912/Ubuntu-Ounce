/* SPDX-License-Identifier: MIT
 *
 * Pseudo-terminals (Unix 98): /dev/ptmx and /dev/pts/N, for terminal
 * emulators (xterm) and whatever else wants a terminal of its own (script,
 * screen, tmux, expect).
 *
 * Opening /dev/ptmx makes a pair: the file opened is the master, the slave
 * is /dev/pts/N (devpts: a small file system mounted on synth.c's /dev/pts)
 * once unlocked (TIOCSPTLCK; glibc's unlockpt), or comes straight from the
 * master (TIOCGPTPEER; glibc's openpty).
 *
 * The line discipline, between the master (the terminal's keyboard and
 * screen) and the slave (the programs):
 *   - input: ICRNL, INLCR, IGNCR, ISTRIP; ISIG (VINTR, VQUIT to the
 *     foreground process group); canonical mode with erase, kill, word
 *     erase and end-of-file, a line at a time; raw mode with VMIN/VTIME;
 *     ECHO, ECHOE, ECHOK, ECHONL, ECHOCTL;
 *   - output: OPOST with ONLCR and OCRNL.
 * A master that goes hangs the slave up (reads EIO, SIGHUP to its
 * session's foreground group); once every slave closed, the master reads
 * EIO, which is how xterm learns that its shell ended.
 *
 * Job control (ksignal.c): Ctrl-C, Ctrl-\ and Ctrl-Z signal the foreground
 * group; a background process of the pty's session that reads it (or
 * writes it with TOSTOP, or changes it) is stopped with SIGTTIN (SIGTTOU);
 * a new size (TIOCSWINSZ) sends SIGWINCH; the master's end, SIGHUP and
 * SIGCONT.
 *
 * Each direction queues up to PQ_MAX bytes; a writer that fills one waits
 * for the reader (the kill rule applies).
 */
#include "kernel.h"
#include "hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PTY_MAX 128
#define PQ_MAX (1u << 20)
#define PTY_LINE 4096

/* termios bits (Linux's) */
#define I_ISTRIP 0040
#define I_INLCR 0100
#define I_IGNCR 0200
#define I_ICRNL 0400
#define O_OPOST 01
#define O_ONLCR 04
#define O_OCRNL 010
#define L_ISIG 01
#define L_ICANON 02
#define L_ECHO 010
#define L_ECHOE 020
#define L_ECHOK 040
#define L_ECHONL 0100
#define L_TOSTOP 0400
#define L_ECHOCTL 01000
#define L_IEXTEN 0100000
enum { C_VINTR = 0, C_VQUIT = 1, C_VERASE = 2, C_VKILL = 3, C_VEOF = 4, C_VTIME = 5, C_VMIN = 6,
       C_VSUSP = 10, C_VEOL = 11, C_VWERASE = 14, C_VLNEXT = 15, C_VEOL2 = 16 };

#define LX_TIOCGPTN 0x80045430
#define LX_TIOCSPTLCK 0x40045431
#define LX_TIOCGPTLCK 0x80045439
#define LX_TIOCGPTPEER 0x5441
#define LX_TIOCPKT 0x5420
#define LX_TIOCNOTTY_ 0x5422
#define LX_TIOCSTI 0x5412
#define LX_TCSBRK 0x5409
#define LX_TCXONC 0x540a
#define LX_TCFLSH 0x540b
#define LX_TIOCSBRK 0x5427
#define LX_TIOCCBRK 0x5428
#define LX_TCSBRKP 0x5425
#define LX_TIOCVHANGUP_ 0x5437

typedef struct {
    uint8_t *buf;
    size_t head, len, cap;
} pq;

typedef struct pty {
    vnode node;             /* /dev/pts/N; its last reference frees the pair */
    int index;
    int masters, slaves;    /* open files */
    int slave_opened;       /* a slave was opened: the master reads EIO once all closed */
    int locked;
    int gone;               /* out of the table: both ends closed */
    lx_termios2 tio;
    lx_winsize ws;
    int pgrp, sid;
    pq in;                  /* to the slave */
    pq out;                 /* to the master */
    uint8_t line[PTY_LINE]; /* canonical mode: the line being edited */
    size_t line_len;
    int eof;                /* VEOF on an empty line: one read returns 0 */
    int lnext;              /* the next byte is literal (VLNEXT) */
} pty;

static pty *g_pty[PTY_MAX];
static vnode g_root;        /* devpts' root */
static const vops pts_vops;
static const fops master_fops, slave_fops;

long k_signal_pgrp(int pgrp, int sig);

/* ---- queues -------------------------------------------------------------------- */

static size_t pq_room(const pq *q) { return q->len >= PQ_MAX ? 0 : PQ_MAX - q->len; }

static void pq_put(pq *q, const uint8_t *b, size_t n)
{
    if (n > pq_room(q))
        n = pq_room(q);
    if (!n)
        return;
    if (q->head + q->len + n > q->cap) {
        if (q->head) {
            memmove(q->buf, q->buf + q->head, q->len);
            q->head = 0;
        }
        if (q->len + n > q->cap) {
            size_t cap = q->cap ? q->cap : 4096;
            while (cap < q->len + n)
                cap *= 2;
            uint8_t *nb = realloc(q->buf, cap);
            if (!nb)
                return;
            q->buf = nb;
            q->cap = cap;
        }
    }
    memcpy(q->buf + q->head + q->len, b, n);
    q->len += n;
}

static size_t pq_get(pq *q, uint8_t *b, size_t n)
{
    if (n > q->len)
        n = q->len;
    memcpy(b, q->buf + q->head, n);
    q->head += n;
    q->len -= n;
    if (!q->len)
        q->head = 0;
    return n;
}

static void pq_free(pq *q)
{
    free(q->buf);
    memset(q, 0, sizeof(*q));
}

/* ---- the line discipline ----------------------------------------------------------- */

/* Output toward the master, through OPOST. */
static void out_put(pty *p, const uint8_t *b, size_t n)
{
    lx_termios *t = &p->tio.t;
    if (!(t->c_oflag & O_OPOST) || !(t->c_oflag & (O_ONLCR | O_OCRNL))) {
        pq_put(&p->out, b, n);
        return;
    }
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        if (b[i] == '\n' && (t->c_oflag & O_ONLCR)) {
            pq_put(&p->out, b + start, i - start);
            pq_put(&p->out, (const uint8_t *)"\r\n", 2);
            start = i + 1;
        } else if (b[i] == '\r' && (t->c_oflag & O_OCRNL)) {
            pq_put(&p->out, b + start, i - start);
            pq_put(&p->out, (const uint8_t *)"\n", 1);
            start = i + 1;
        }
    }
    pq_put(&p->out, b + start, n - start);
}

static void echo(pty *p, uint8_t c)
{
    lx_termios *t = &p->tio.t;
    if (!(t->c_lflag & L_ECHO)) {
        if (c == '\n' && (t->c_lflag & L_ECHONL) && (t->c_lflag & L_ICANON))
            out_put(p, &c, 1);
        return;
    }
    if (c < 32 && c != '\n' && c != '\t' && (t->c_lflag & L_ECHOCTL)) {
        uint8_t s[2] = {'^', (uint8_t)(c + '@')};
        out_put(p, s, 2);
    } else if (c == 0x7f && (t->c_lflag & L_ECHOCTL)) {
        out_put(p, (const uint8_t *)"^?", 2);
    } else {
        out_put(p, &c, 1);
    }
}

static void erase_one(pty *p)
{
    if (!p->line_len)
        return;
    /* A whole UTF-8 character. */
    do
        p->line_len--;
    while (p->line_len && (p->line[p->line_len] & 0xc0) == 0x80);
    if ((p->tio.t.c_lflag & (L_ECHO | L_ECHOE)) == (L_ECHO | L_ECHOE))
        out_put(p, (const uint8_t *)"\b \b", 3);
}

/* One byte from the master. 0 when it could not be taken (raw mode, the
 * queue is full). */
static int input_byte(pty *p, uint8_t c)
{
    lx_termios *t = &p->tio.t;
    if (t->c_iflag & I_ISTRIP)
        c &= 0x7f;
    if (p->lnext) {
        p->lnext = 0;
        goto literal;
    }
    if (c == '\r' && (t->c_iflag & I_IGNCR))
        return 1;
    if (c == '\r' && (t->c_iflag & I_ICRNL))
        c = '\n';
    else if (c == '\n' && (t->c_iflag & I_INLCR))
        c = '\r';
    if (t->c_lflag & L_ISIG) {
        int sig = c == t->c_cc[C_VINTR] ? LX_SIGINT : c == t->c_cc[C_VQUIT] ? LX_SIGQUIT
                : c == t->c_cc[C_VSUSP] ? LX_SIGTSTP : 0;
        if (sig && c) {
            echo(p, c);
            p->line_len = 0;
            p->in.len = p->in.head = 0;
            if (p->pgrp)
                k_signal_pgrp(p->pgrp, sig);
            return 1;
        }
    }
    if (t->c_lflag & L_ICANON) {
        if ((t->c_lflag & L_IEXTEN) && c == t->c_cc[C_VLNEXT] && c) {
            p->lnext = 1;
            return 1;
        }
        if (c == t->c_cc[C_VERASE] && c) {
            erase_one(p);
            return 1;
        }
        if (c == t->c_cc[C_VKILL] && c) {
            if ((t->c_lflag & L_ECHOK) && !(t->c_lflag & L_ECHOE))
                echo(p, c), out_put(p, (const uint8_t *)"\n", 1), p->line_len = 0;
            else
                while (p->line_len)
                    erase_one(p);
            return 1;
        }
        if ((t->c_lflag & L_IEXTEN) && c == t->c_cc[C_VWERASE] && c) {
            while (p->line_len && (p->line[p->line_len - 1] == ' ' || p->line[p->line_len - 1] == '\t'))
                erase_one(p);
            while (p->line_len && p->line[p->line_len - 1] != ' ' && p->line[p->line_len - 1] != '\t')
                erase_one(p);
            return 1;
        }
        if (c == t->c_cc[C_VEOF] && c) {
            if (!p->line_len)
                p->eof = 1;
            pq_put(&p->in, p->line, p->line_len);
            p->line_len = 0;
            return 1;
        }
    literal:
        if (!(t->c_lflag & L_ICANON)) {
            if (!pq_room(&p->in))
                return 0;
            pq_put(&p->in, &c, 1);
            echo(p, c);
            return 1;
        }
        if (p->line_len < PTY_LINE - 1 || c == '\n')
            p->line[p->line_len++] = c;
        echo(p, c);
        if (c == '\n' || (c == t->c_cc[C_VEOL] && c) || (c == t->c_cc[C_VEOL2] && c)) {
            pq_put(&p->in, p->line, p->line_len);
            p->line_len = 0;
        }
        return 1;
    }
    if (!pq_room(&p->in))
        return 0;
    pq_put(&p->in, &c, 1);
    echo(p, c);
    return 1;
}

/* ---- waiting --------------------------------------------------------------------- */

static int must_stop(void)
{
    task *t = k_task();
    return t && (t->state != TASK_RUNNING || (t->sigpending & (1ULL << (LX_SIGKILL - 1))));
}

/* As the console's terminal does: a signal for the reader ends the wait. */
static int interrupted(void)
{
    if (must_stop())
        return 1;
    return k_signal_interrupts(k_current());
}

/* ---- the master ---------------------------------------------------------------------- */

static long m_read(kfile *f, void *buf, size_t len)
{
    pty *p = f->priv;
    for (;;) {
        if (p->out.len) {
            long n = (long)pq_get(&p->out, buf, len);
            k_poll_wake();
            return n;
        }
        if (p->slave_opened && !p->slaves)
            return -LX_EIO;
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (interrupted())
            return -LX_ERESTARTSYS;
        k_poll_sleep(200000000);
    }
}

static long m_write(kfile *f, const void *buf, size_t len)
{
    pty *p = f->priv;
    const uint8_t *b = buf;
    size_t done = 0;
    while (done < len) {
        while (done < len && pq_room(&p->out) >= 8 && input_byte(p, b[done]))
            done++;
        k_poll_wake();
        if (done == len)
            break;
        if (done)
            return (long)done;
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (interrupted())
            return -LX_ERESTARTSYS;
        k_poll_sleep(200000000);
    }
    return (long)done;
}

static int m_poll(kfile *f)
{
    pty *p = f->priv;
    int r = 0;
    if (p->out.len)
        r |= LX_POLLIN | LX_POLLRDNORM;
    if (p->slave_opened && !p->slaves)
        r |= LX_POLLIN | LX_POLLHUP;
    if (pq_room(&p->in) && pq_room(&p->out) >= 8)
        r |= LX_POLLOUT | LX_POLLWRNORM;
    return r;
}

/* ---- the slave ------------------------------------------------------------------------- */

static long s_read(kfile *f, void *buf, size_t len)
{
    pty *p = f->priv;
    lx_termios *t = &p->tio.t;
    uint64_t deadline = 0;
    for (;;) {
        long bg = k_tty_job_check(p->sid, p->pgrp, LX_SIGTTIN);   /* a background reader stops */
        if (bg)
            return bg;
        if (p->in.len) {
            size_t n = len;
            if (t->c_lflag & L_ICANON) {
                /* A line at most. */
                size_t i = 0;
                while (i < p->in.len && p->in.buf[p->in.head + i] != '\n')
                    i++;
                if (i < p->in.len)
                    i++;
                if (n > i)
                    n = i;
            }
            long r = (long)pq_get(&p->in, buf, n);
            k_poll_wake();
            return r;
        }
        if (p->eof && (t->c_lflag & L_ICANON)) {
            p->eof = 0;
            return 0;
        }
        if (!p->masters)
            return -LX_EIO;
        if (!(t->c_lflag & L_ICANON) && !t->c_cc[C_VMIN]) {
            /* VMIN 0: what is there, or nothing once VTIME (tenths) passed. */
            if (!t->c_cc[C_VTIME])
                return 0;
            if (!deadline)
                deadline = k_now_ns() + (uint64_t)t->c_cc[C_VTIME] * 100000000ULL;
            else if (k_now_ns() >= deadline)
                return 0;
        }
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (interrupted())
            return -LX_ERESTARTSYS;
        k_poll_sleep(deadline ? 50000000 : 200000000);
    }
}

static long s_write(kfile *f, const void *buf, size_t len)
{
    pty *p = f->priv;
    const uint8_t *b = buf;
    size_t done = 0;
    if (p->tio.t.c_lflag & L_TOSTOP) {
        long bg = k_tty_job_check(p->sid, p->pgrp, LX_SIGTTOU);   /* a background writer stops */
        if (bg)
            return bg;
    }
    while (done < len) {
        if (!p->masters)
            return done ? (long)done : -LX_EIO;
        /* ONLCR may double a chunk: leave room for that. */
        size_t room = pq_room(&p->out) / 2;
        if (room) {
            size_t n = len - done < room ? len - done : room;
            out_put(p, b + done, n);
            done += n;
            k_poll_wake();
            continue;
        }
        if (done)
            break;
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        if (interrupted())
            return -LX_ERESTARTSYS;
        k_poll_sleep(200000000);
    }
    return (long)done;
}

static int s_poll(kfile *f)
{
    pty *p = f->priv;
    int r = 0;
    int canon = p->tio.t.c_lflag & L_ICANON;
    if (p->in.len || (canon && p->eof))
        r |= LX_POLLIN | LX_POLLRDNORM;
    if (!p->masters)
        r |= LX_POLLIN | LX_POLLHUP;
    else if (pq_room(&p->out) >= 2)
        r |= LX_POLLOUT | LX_POLLWRNORM;
    return r;
}

/* ---- ioctls ---------------------------------------------------------------------------- */

static long open_peer(pty *p, int flags);

static long pty_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    pty *p = f->priv;
    int master = f->ops == &master_fops;
    task *t = k_task();
    switch (req) {
    case LX_TCGETS:
        return copy_to_user(arg, &p->tio.t, sizeof(p->tio.t)) ? -LX_EFAULT : 0;
    case LX_TCGETS2:
        return copy_to_user(arg, &p->tio, sizeof(p->tio)) ? -LX_EFAULT : 0;
    case LX_TCSETS:
    case LX_TCSETSW:
    case LX_TCSETSF:
    case LX_TCSETS2:
    case LX_TCSETSW2:
    case LX_TCSETSF2: {
        long bg = k_tty_job_check(p->sid, p->pgrp, LX_SIGTTOU);
        if (bg)
            return bg;
        lx_termios2 n = p->tio;
        int two = req == LX_TCSETS2 || req == LX_TCSETSW2 || req == LX_TCSETSF2;
        if (copy_from_user(two ? (void *)&n : (void *)&n.t, arg, two ? sizeof(n) : sizeof(n.t)))
            return -LX_EFAULT;
        if (req == LX_TCSETSF || req == LX_TCSETSF2) {
            p->in.len = p->in.head = 0;
            p->line_len = 0;
        }
        /* Leaving canonical mode: what was typed is input now. */
        if ((p->tio.t.c_lflag & L_ICANON) && !(n.t.c_lflag & L_ICANON) && p->line_len) {
            pq_put(&p->in, p->line, p->line_len);
            p->line_len = 0;
        }
        p->tio = n;
        k_poll_wake();
        return 0;
    }
    case LX_TIOCGWINSZ:
        return copy_to_user(arg, &p->ws, sizeof(p->ws)) ? -LX_EFAULT : 0;
    case LX_TIOCSWINSZ: {
        lx_winsize ws;
        if (copy_from_user(&ws, arg, sizeof(ws)))
            return -LX_EFAULT;
        int changed = memcmp(&ws, &p->ws, sizeof(ws)) != 0;
        p->ws = ws;
        if (changed && p->pgrp)
            k_signal_pgrp(p->pgrp, LX_SIGWINCH);   /* a new size: its foreground group redraws */
        return 0;
    }
    case LX_TIOCGPGRP: {
        int pg = p->pgrp ? p->pgrp : t ? t->pgid : 0;
        return copy_to_user(arg, &pg, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCSPGRP: {
        /* Linux's rules: the caller's controlling terminal (a background
         * caller stops first), and a group of its session. */
        long bg = k_tty_job_check(p->sid, p->pgrp, LX_SIGTTOU);
        if (bg)
            return bg == -LX_EIO ? -LX_ENOTTY : bg;
        int pg;
        if (copy_from_user(&pg, arg, 4))
            return -LX_EFAULT;
        long ok = k_tty_check_pgrp(p->sid, pg);
        if (ok)
            return ok;
        p->pgrp = pg;
        return 0;
    }
    case LX_TIOCGSID: {
        if (!p->sid)
            return -LX_ENOTTY;
        return copy_to_user(arg, &p->sid, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCSCTTY:
        if (t) {
            p->sid = t->sid;
            p->pgrp = t->pgid;
            t->no_ctty = 0;   /* (its session's /dev/tty is this from now on) */
        }
        return 0;
    case LX_TIOCNOTTY_:
        /* Only on the caller's controlling terminal. Its session leader
         * gives it up for the whole session (synth.c's k_tty_give_up). */
        if (!t || t->no_ctty || !p->sid || p->sid != t->sid)
            return -LX_ENOTTY;
        if (t->sid == t->pid) {
            int fg = p->pgrp;
            p->sid = 0;
            p->pgrp = 0;
            k_tty_give_up(t, fg);
        } else {
            k_tty_give_up(t, 0);
        }
        return 0;
    case LX_FIONREAD: {
        int n = (int)(master ? p->out.len : p->in.len);
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCOUTQ: {
        int n = (int)(master ? p->in.len : p->out.len);
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    case LX_TCFLSH: {
        long bg = k_tty_job_check(p->sid, p->pgrp, LX_SIGTTOU);
        if (bg)
            return bg;
        if (arg == 0 || arg == 2)
            p->in.len = p->in.head = 0, p->line_len = 0;
        if (arg == 1 || arg == 2)
            p->out.len = p->out.head = 0;
        k_poll_wake();
        return arg > 2 ? -LX_EINVAL : 0;
    }
    case LX_TCSBRK:
    case LX_TCSBRKP:
    case LX_TCXONC:
    case LX_TIOCSBRK:
    case LX_TIOCCBRK:
        return 0;
    case LX_TIOCPKT: {
        int on;
        if (copy_from_user(&on, arg, 4))
            return -LX_EFAULT;
        return on ? -LX_EINVAL : 0;   /* packet mode: not here */
    }
    }
    if (master) {
        switch (req) {
        case LX_TIOCGPTN:
            return copy_to_user(arg, &p->index, 4) ? -LX_EFAULT : 0;
        case LX_TIOCSPTLCK: {
            int lock;
            if (copy_from_user(&lock, arg, 4))
                return -LX_EFAULT;
            p->locked = lock != 0;
            return 0;
        }
        case LX_TIOCGPTLCK:
            return copy_to_user(arg, &p->locked, 4) ? -LX_EFAULT : 0;
        case LX_TIOCGPTPEER:
            return open_peer(p, (int)arg);
        }
    }
    return -LX_ENOTTY;
}

/* ---- opening and closing ------------------------------------------------------------------ */

static void pty_drop(pty *p)
{
    if (p->masters || p->slaves || p->gone)
        return;
    p->gone = 1;
    g_pty[p->index] = NULL;
    vn_put(&p->node);   /* the table's reference; the last one frees the pair */
}

static void m_close(kfile *f)
{
    pty *p = f->priv;
    if (--p->masters == 0) {
        /* The terminal is gone: the session hears of it. */
        if (p->slaves && p->pgrp)
            k_tty_hangup(p->pgrp);
        k_poll_wake();
    }
    pty_drop(p);
}

static void s_close(kfile *f)
{
    pty *p = f->priv;
    p->slaves--;
    k_poll_wake();
    pty_drop(p);
}

static const fops master_fops = {
    .read = m_read,
    .write = m_write,
    .ioctl = pty_ioctl,
    .poll = m_poll,
    .close = m_close,
};

static const fops slave_fops = {
    .read = s_read,
    .write = s_write,
    .ioctl = pty_ioctl,
    .poll = s_poll,
    .close = s_close,
};

int pty_of_session(int sid)
{
    for (int i = 0; i < PTY_MAX; i++)
        if (g_pty[i] && !g_pty[i]->gone && g_pty[i]->sid == sid)
            return 1;
    return 0;
}

/* A slave opened: the opener becomes its session's controlling process
 * when it leads a session that has no terminal yet (not the console's,
 * not another pty). */
static void slave_opened(pty *p, kfile *f)
{
    task *t = k_task();
    f->ops = &slave_fops;
    f->priv = p;
    p->slaves++;
    p->slave_opened = 1;
    if (t && !p->sid && t->sid == t->pid && t->sid != k_console_sid() && !pty_of_session(t->sid)) {
        p->sid = t->sid;
        p->pgrp = t->pgid;
        t->no_ctty = 0;
    }
}

/* /dev/tty for a process of session sid (synth.c): the session's pty, as a
 * new slave file. A pty whose master went is hung up: the session has no
 * terminal any more (Linux clears it at the hang-up). */
int pty_open_ctty(kfile *f, int sid)
{
    for (int i = 0; i < PTY_MAX && sid; i++) {
        pty *p = g_pty[i];
        if (!p || p->gone || p->sid != sid)
            continue;
        if (!p->masters)
            return -LX_ENXIO;
        slave_opened(p, f);
        return 1;
    }
    return 0;
}

static long open_peer(pty *p, int flags)
{
    task *t = k_task();
    if (!t)
        return -LX_EINVAL;
    kfile *f = kfile_new(&slave_fops, (flags & LX_O_ACCMODE) | (flags & LX_O_NONBLOCK));
    f->vn = vn_get(&p->node);
    snprintf(f->path, sizeof(f->path), "/dev/pts/%d", p->index);
    slave_opened(p, f);
    return fd_install(t, f, 0, flags & LX_O_CLOEXEC);
}

static void default_termios(lx_termios2 *t)
{
    memset(t, 0, sizeof(*t));
    t->t.c_iflag = I_ICRNL | 02000 /* IXON */ | 040000 /* IUTF8 */;
    t->t.c_oflag = O_OPOST | O_ONLCR;
    t->t.c_cflag = 017 | 060 | 0200;   /* B38400 CS8 CREAD */
    t->t.c_lflag = L_ISIG | L_ICANON | L_ECHO | L_ECHOE | L_ECHOK | L_ECHOCTL | 04000 /* ECHOKE */ | L_IEXTEN;
    static const uint8_t cc[17] = {3, 0x1c, 0x7f, 0x15, 4, 0, 1, 0, 0x11, 0x13, 0x1a, 0, 0x12, 0x0f, 0x17, 0x16, 0};
    memcpy(t->t.c_cc, cc, sizeof(cc));
    t->c_ispeed = t->c_ospeed = 38400;
}

static int ptmx_open(kfile *f)
{
    int i = 0;
    while (i < PTY_MAX && g_pty[i])
        i++;
    if (i == PTY_MAX)
        return -LX_ENOSPC;
    pty *p = calloc(1, sizeof(*p));
    if (!p)
        return -LX_ENOMEM;
    p->index = i;
    p->locked = 1;
    p->masters = 1;
    default_termios(&p->tio);
    p->ws = (lx_winsize){24, 80, 0, 0};
    p->node.refs = 1;
    p->node.mode = LX_S_IFCHR | 0620;
    p->node.ino = (1ULL << 40) + (2ULL << 32) + (uint64_t)i;
    p->node.dev = 0x16;
    p->node.ops = &pts_vops;
    p->node.priv = p;
    g_pty[i] = p;
    f->ops = &master_fops;
    f->priv = p;
    return 0;
}

/* ---- devpts ------------------------------------------------------------------------------- */

static int pts_index(const char *name)
{
    char *end;
    long n = strtol(name, &end, 10);
    return *name && !*end && n >= 0 && n < PTY_MAX ? (int)n : -1;
}

static int pts_lookup(vnode *dir, const char *name, vnode **out)
{
    (void)dir;
    int i = pts_index(name);
    if (i < 0 || !g_pty[i])
        return -LX_ENOENT;
    *out = vn_get(&g_pty[i]->node);
    return 0;
}

static int pts_readdir(vnode *dir, uint64_t *cookie, kdirent *out)
{
    (void)dir;
    for (uint64_t i = *cookie; i < PTY_MAX; i++) {
        if (!g_pty[i])
            continue;
        snprintf(out->name, sizeof(out->name), "%d", (int)i);
        out->ino = g_pty[i]->node.ino;
        out->type = LX_DT_CHR;
        *cookie = i + 1;
        return 0;
    }
    return 1;
}

static void pts_getattr(vnode *n, lx_stat *st)
{
    st->st_dev = n->dev;
    st->st_ino = n->ino;
    st->st_mode = n->mode;
    st->st_nlink = LX_S_ISDIR(n->mode) ? 2 : 1;
    st->st_gid = LX_S_ISDIR(n->mode) ? 0 : 5;   /* tty */
    st->st_blksize = 1024;
    st->st_atime_ = st->st_mtime_ = st->st_ctime_ = (int64_t)(k_realtime_ns() / 1000000000ULL);
    if (n != &g_root)
        st->st_rdev = (136u << 8) | (unsigned)((pty *)n->priv)->index;
}

static int pts_open(vnode *n, kfile *f)
{
    if (n == &g_root)
        return 0;
    pty *p = n->priv;
    if (p->gone || !p->masters || p->locked)
        return -LX_EIO;
    slave_opened(p, f);
    return 0;
}

static void pts_release(vnode *n)
{
    if (n == &g_root)
        return;
    pty *p = n->priv;
    pq_free(&p->in);
    pq_free(&p->out);
    free(p);
}

/* xterm and login programs chown and chmod their terminal: everything is
 * root's here, so ownership is accepted and dropped, the mode kept. */
static int pts_setattr(vnode *n, int what, uint32_t mode, uint32_t uid, uint32_t gid, const lx_timespec *times)
{
    (void)uid;
    (void)gid;
    (void)times;
    if ((what & SETATTR_MODE) && n != &g_root)
        n->mode = (n->mode & LX_S_IFMT) | (mode & 07777);
    return 0;
}

static vnode *pts_parent(vnode *n) { return n == &g_root ? n : &g_root; }

static const char *pts_name(vnode *n)
{
    static char buf[PTY_MAX][8];
    if (n == &g_root)
        return "pts";
    pty *p = n->priv;
    snprintf(buf[p->index], sizeof(buf[0]), "%d", p->index);
    return buf[p->index];
}

static const vops pts_vops = {
    .lookup = pts_lookup,
    .readdir = pts_readdir,
    .getattr = pts_getattr,
    .setattr = pts_setattr,
    .open = pts_open,
    .release = pts_release,
    .parent = pts_parent,
    .name = pts_name,
};

void pty_boot(void)
{
    if (synth_register_dev("ptmx", 0666, ptmx_open, 5, 2)) {
        klog("pty: /dev/ptmx exists already; pseudo-terminals left to it");
        return;
    }
    g_root.refs = 1;
    g_root.mode = LX_S_IFDIR | 0755;
    g_root.ino = (1ULL << 40) + (2ULL << 32) + 0xffff;
    g_root.dev = 0x16;
    g_root.ops = &pts_vops;
    vnode *mp = NULL;
    if (vfs_lookup(NULL, LX_AT_FDCWD, "/dev/pts", 1, &mp) || !LX_S_ISDIR(mp->mode) || mp->mounted) {
        klog("pty: cannot mount devpts on /dev/pts");
        if (mp)
            vn_put(mp);
        return;
    }
    vfs_mount(mp, &g_root);   /* keeps mp's reference */
}
