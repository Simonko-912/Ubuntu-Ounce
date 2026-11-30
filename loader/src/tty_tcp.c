/* SPDX-License-Identifier: MIT
 *
 * The console's /dev/tty: one terminal with two ends. The screen and the
 * controller (VT 1, localterm.c) are one; a TCP client is the other:
 * connect with telnet (or nc in raw mode) to the port the loader shows,
 * one client at a time. Output goes to both, input comes from both.
 *
 * It is a small line discipline: canonical mode with echo, erase, kill and
 * end-of-file; raw mode for readline; ICRNL on input, ONLCR on output;
 * Ctrl-C, Ctrl-\ and Ctrl-Z send SIGINT, SIGQUIT and SIGTSTP to the
 * foreground process group (and, as on Linux without NOFLSH, drop the
 * output not sent yet). Job control (ksignal.c): the terminal is the
 * controlling terminal of pid 1's session; a background process of that
 * session that reads it, or writes it with TOSTOP, or changes it, is
 * stopped (SIGTTIN, SIGTTOU), and a new size sends SIGWINCH.
 * Telnet clients are put into character mode with the server
 * echoing (WILL ECHO, WILL SUPPRESS-GO-AHEAD) and their commands skipped.
 *
 * The TCP client never holds the kernel up. Its output goes into a queue
 * (oq) with k_lock held, and the service thread sends it from there
 * without k_lock. A program that writes more than the queue holds waits for
 * the client with k_lock let go, so a client that keeps reading misses
 * nothing. Once a client has taken nothing for OQ_PATIENCE_NS, programs
 * stop waiting and it loses its oldest output instead; after
 * CLIENT_STALL_NS it is disconnected (the screen is the terminal that
 * matters). Echo never waits. With the screen there, a client leaving is
 * no hangup either.
 */
#include "kernel.h"
#include "syscalls.h"
#include "hooks.h"
#include "localterm.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define IFLAG_ICRNL 0400
#define IFLAG_INLCR 0100
#define IFLAG_IGNCR 0200
#define OFLAG_OPOST 1
#define OFLAG_ONLCR 4
#define LFLAG_ISIG 1
#define LFLAG_ICANON 2
#define LFLAG_ECHO 010
#define LFLAG_ECHOE 020
#define LFLAG_ECHOK 040
#define LFLAG_NOFLSH 0200
#define LFLAG_TOSTOP 0400
#define LFLAG_ECHOCTL 01000
enum { VINTR = 0, VQUIT = 1, VERASE = 2, VKILL = 3, VEOF = 4, VTIME = 5, VMIN = 6, VSUSP = 10, VWERASE = 14 };

#define QMAX 65536
#define CLIENT_STALL_NS 5000000000ULL   /* a client that takes no output this long is dropped */
/* The client's output queue, a ring (OQ_SIZE is a power of two). Its last
 * OQ_ECHO_ROOM bytes are for echo, which never waits: a program's output
 * waits for room before that. */
#define OQ_SIZE (128u << 10)
#define OQ_ECHO_ROOM 4096u
/* A write of at most this much output goes into the queue whole, so that
 * others' output does not split it; a bigger one in pieces of at least it. */
#define OQ_PIECE (16u << 10)
#define OQ_PATIENCE_NS 2000000000ULL    /* writers wait this long for a client that takes nothing */
#define OQ_PROBE_MS 100                 /* while output waits, sends are tried this often */

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

typedef struct {
    int listen_fd, conn_fd;
    int stop_fd;            /* the client's socket after tty_stop: the service thread closes it */
    int wake_rx, wake_tx;   /* the service thread's wake-up (wake_init), or -1 */
    int awake;              /* the service thread is not asleep in poll, or a wake-up is on its way */
    int svc_done;           /* the service thread has ended */
    lx_termios tio;
    lx_winsize ws;
    uint8_t line[4096];     /* canonical mode: the line being edited */
    size_t line_len;
    uint8_t q[QMAX];        /* bytes ready for read() */
    size_t q_len;
    int eof;                /* an end-of-file (Ctrl-D on an empty line) waits */
    int hangup;
    int pgrp;
    int telnet_state;       /* 0 data, 1 after IAC, 2 option byte, 3 in SB, 4 IAC in SB */
    /* Output for the client (ONLCR applied): bytes oq_tail..oq_head of all
     * that was queued for it are in oq, at their offsets modulo OQ_SIZE. */
    uint8_t oq[OQ_SIZE];
    uint64_t oq_head, oq_tail;
    /* Since when the oldest byte queued has waited: it was queued, or the
     * client last took some. Writers and the stall timer go by it alone, so
     * neither depends on the service thread being able to run. */
    uint64_t oq_since;
    int oq_told;            /* the log says this client lost output */
    int ready;
    kcond_t cv;             /* input came, or the client came or went */
    kcond_t ocv;            /* the client took output, or went */
    void (*screen)(const char *buf, size_t len);
} tcptty;

static tcptty g_tty;
static int g_tty_on;

long k_signal_pgrp(int pgrp, int sig);

/* The session whose controlling terminal this is: pid 1's, the shell the
 * loader started (a new one after it exits has its own): k_console_sid. */
static int console_session(void) { return k_console_sid(); }

static void tty_defaults(tcptty *t)
{
    memset(&t->tio, 0, sizeof(t->tio));
    t->tio.c_iflag = 02000 | IFLAG_ICRNL;          /* IXON | ICRNL */
    t->tio.c_oflag = OFLAG_OPOST | OFLAG_ONLCR;
    t->tio.c_cflag = 0277;                         /* B38400 | CS8 | CREAD | HUPCL */
    t->tio.c_lflag = 0105073;                      /* ISIG ICANON ECHO ECHOE ECHOK ECHOCTL ECHOKE IEXTEN */
    static const uint8_t cc[] = {3, 28, 127, 21, 4, 0, 1, 0, 17, 19, 26, 0, 18, 15, 23, 22, 0};
    memcpy(t->tio.c_cc, cc, sizeof(cc));
    t->ws.ws_row = 36;
    t->ws.ws_col = 120;
}

static void tty_init(tcptty *t)
{
    if (t->ready)
        return;
    tty_defaults(t);
    t->listen_fd = -1;
    t->conn_fd = -1;
    t->stop_fd = -1;
    t->wake_rx = t->wake_tx = -1;
    kcond_init(&t->cv);
    kcond_init(&t->ocv);
    t->ready = 1;
}

/* ---- the client's output queue (k_lock held) -------------------------------- */

static size_t oq_used(const tcptty *t) { return (size_t)(t->oq_head - t->oq_tail); }

/* The room a program's output may use: the last OQ_ECHO_ROOM bytes are
 * echo's. */
static size_t oq_room(const tcptty *t)
{
    size_t used = oq_used(t);
    return used + OQ_ECHO_ROOM >= OQ_SIZE ? 0 : OQ_SIZE - OQ_ECHO_ROOM - used;
}

/* Output was queued: the service thread, if asleep in poll, is woken by a
 * datagram, one per sleep. Without the wake-up socket it looks every 20 ms
 * anyway. */
static void kick(tcptty *t)
{
    if (t->awake)
        return;
    t->awake = 1;
    if (t->wake_tx >= 0) {
        static const uint8_t b = 1;
        send(t->wake_tx, &b, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
}

/* Queues output for the client and never waits: what does not fit pushes
 * out the oldest the client has not had (it is not keeping up). */
static void oq_put(tcptty *t, const uint8_t *p, size_t len)
{
    if (t->oq_head == t->oq_tail)
        t->oq_since = k_now_ns();
    if (len > OQ_SIZE) {     /* only its end fits */
        t->oq_head += len - OQ_SIZE;
        p += len - OQ_SIZE;
        len = OQ_SIZE;
    }
    if (oq_used(t) > OQ_SIZE - len) {
        t->oq_tail = t->oq_head - (OQ_SIZE - len);
        if (!t->oq_told) {
            t->oq_told = 1;
            klog("terminal: the client is not keeping up: output it has not taken is dropped for it");
        }
    }
    size_t at = (size_t)(t->oq_head & (OQ_SIZE - 1));
    size_t first = len < OQ_SIZE - at ? len : OQ_SIZE - at;
    memcpy(t->oq + at, p, first);
    memcpy(t->oq, p + first, len - first);
    t->oq_head += len;
    kick(t);
}

/* Up to cap bytes from the front of the queue, copied: the service thread
 * sends them without k_lock, while others may queue more. */
static size_t oq_peek(const tcptty *t, uint8_t *dst, size_t cap)
{
    size_t n = oq_used(t) < cap ? oq_used(t) : cap;
    size_t at = (size_t)(t->oq_tail & (OQ_SIZE - 1));
    size_t first = n < OQ_SIZE - at ? n : OQ_SIZE - at;
    memcpy(dst, t->oq + at, first);
    memcpy(dst + first, t->oq, n - first);
    return n;
}

/* Called by the service thread only: it alone uses the client's socket
 * without k_lock, so the socket is closed while nothing is in a call on it
 * (its number could be another file's by then). */
static void drop_client(tcptty *t, const char *why)
{
    int c = t->conn_fd;
    if (c < 0)
        return;
    shutdown(c, SHUT_RDWR);
    close(c);
    t->conn_fd = -1;
    t->oq_tail = t->oq_head;
    if (!t->screen) {
        /* The client was the terminal: its leaving is a hangup. */
        t->hangup = 1;
        if (t->pgrp)
            k_tty_hangup(t->pgrp);
    }
    klog("terminal: client %s", why);
    kcond_broadcast(&t->cv);
    kcond_broadcast(&t->ocv);
    k_poll_wake();
}

/* Sends output to the screen and queues it for the client (ONLCR already
 * applied). */
static void out_raw(tcptty *t, const void *buf, size_t len)
{
    if (t->screen)
        t->screen(buf, len);
    if (t->conn_fd >= 0)
        oq_put(t, buf, len);
}

static void out(tcptty *t, const void *buf, size_t len)
{
    if (!((t->tio.c_oflag & OFLAG_OPOST) && (t->tio.c_oflag & OFLAG_ONLCR))) {
        out_raw(t, buf, len);
        return;
    }
    const uint8_t *p = buf;
    size_t start = 0;
    for (size_t i = 0; i < len; i++)
        if (p[i] == '\n') {
            if (i > start)
                out_raw(t, p + start, i - start);
            out_raw(t, "\r\n", 2);
            start = i + 1;
        }
    if (start < len)
        out_raw(t, p + start, len - start);
}

static void echo_char(tcptty *t, uint8_t c)
{
    if (!(t->tio.c_lflag & LFLAG_ECHO))
        return;
    if (c == '\n') {
        out(t, "\n", 1);
    } else if (c < 32 && c != '\t' && (t->tio.c_lflag & LFLAG_ECHOCTL)) {
        char s[2] = {'^', (char)(c + '@')};
        out_raw(t, s, 2);
    } else {
        out_raw(t, &c, 1);
    }
}

static void enqueue(tcptty *t, const uint8_t *b, size_t n)
{
    if (t->q_len + n > QMAX)
        n = QMAX - t->q_len;
    memcpy(t->q + t->q_len, b, n);
    t->q_len += n;
}

/* One input byte, through the line discipline. Called with k_lock held. */
static void input_byte(tcptty *t, uint8_t c)
{
    lx_termios *o = &t->tio;
    if (c == '\r' && (o->c_iflag & IFLAG_IGNCR))
        return;
    if (c == '\r' && (o->c_iflag & IFLAG_ICRNL))
        c = '\n';
    else if (c == '\n' && (o->c_iflag & IFLAG_INLCR))
        c = '\r';
    if (o->c_lflag & LFLAG_ISIG) {
        int sig = c == o->c_cc[VINTR]   ? LX_SIGINT
                : c == o->c_cc[VQUIT] ? LX_SIGQUIT
                : c == o->c_cc[VSUSP] ? LX_SIGTSTP
                                      : 0;
        if (sig) {
            if (!(o->c_lflag & LFLAG_NOFLSH)) {
                /* As Linux does: the output not sent yet goes, so that a
                 * slow client sees the interrupt now, not after the flood
                 * it interrupted; a writer waiting for room goes on. */
                t->oq_tail = t->oq_head;
                kcond_broadcast(&t->ocv);
            }
            echo_char(t, c);
            if (o->c_lflag & LFLAG_ECHO)
                out(t, "\n", 1);
            t->line_len = 0;
            if (t->pgrp)
                k_signal_pgrp(t->pgrp, sig);
            return;
        }
    }
    if (!(o->c_lflag & LFLAG_ICANON)) {
        enqueue(t, &c, 1);
        echo_char(t, c);
        return;
    }
    if (c == o->c_cc[VERASE] || c == 8) {
        if (t->line_len) {
            t->line_len--;
            if ((o->c_lflag & LFLAG_ECHO) && (o->c_lflag & LFLAG_ECHOE))
                out_raw(t, "\b \b", 3);
        }
        return;
    }
    if (c == o->c_cc[VKILL]) {
        while (t->line_len) {
            t->line_len--;
            if (o->c_lflag & LFLAG_ECHO)
                out_raw(t, "\b \b", 3);
        }
        return;
    }
    if (c == o->c_cc[VWERASE]) {
        while (t->line_len && t->line[t->line_len - 1] == ' ')
            t->line_len--, out_raw(t, "\b \b", 3);
        while (t->line_len && t->line[t->line_len - 1] != ' ')
            t->line_len--, out_raw(t, "\b \b", 3);
        return;
    }
    if (c == o->c_cc[VEOF]) {
        if (!t->line_len)
            t->eof = 1;
        enqueue(t, t->line, t->line_len);
        t->line_len = 0;
        return;
    }
    if (t->line_len < sizeof(t->line))
        t->line[t->line_len++] = c;
    echo_char(t, c);
    if (c == '\n') {
        enqueue(t, t->line, t->line_len);
        t->line_len = 0;
    }
}

static void input_done(tcptty *t)
{
    kcond_broadcast(&t->cv);
    k_poll_wake();
}

/* From the TCP client: telnet's commands are skipped; everything else goes
 * to the discipline. */
static void input_telnet(tcptty *t, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = b[i];
        switch (t->telnet_state) {
        case 0:
            if (c == 255) {
                t->telnet_state = 1;
                continue;
            }
            if (c == 0)
                continue;   /* telnet sends CR NUL */
            input_byte(t, c);
            break;
        case 1:
            if (c >= 251 && c <= 254)
                t->telnet_state = 2;          /* WILL WONT DO DONT + option */
            else if (c == 250)
                t->telnet_state = 3;          /* SB ... IAC SE */
            else {
                if (c == 255)
                    input_byte(t, 255);
                t->telnet_state = 0;
            }
            break;
        case 2:
            t->telnet_state = 0;
            break;
        case 3:
            if (c == 255)
                t->telnet_state = 4;
            break;
        case 4:
            t->telnet_state = c == 240 ? 0 : 3;
            break;
        }
    }
    input_done(t);
}

/* ---- the service thread ------------------------------------------------------ */

/* A pause without k_lock: the service loop's guard against spinning on
 * what poll reports when nothing can be done with it. */
static void nap_ms(int ms)
{
#ifdef AO_HOST
    struct timespec ts = {0, (long)ms * 1000000L};
    nanosleep(&ts, NULL);
#else
    svcSleepThread((int64_t)ms * 1000000);
#endif
}

/* The wake-up datagrams, read: 1 if there were any. A wake-up socket that
 * fails is given up (output is then looked for every 20 ms). */
static int take_wakeups(tcptty *t, int w, int revents)
{
    uint8_t b[64];
    int got = 0;
    while (recv(w, b, sizeof(b), MSG_DONTWAIT) > 0)
        got = 1;
    if (got || !(revents & (POLLERR | POLLHUP | POLLNVAL)))
        return got;
    ao_lock(&k_lock);
    close(t->wake_tx);
    t->wake_tx = t->wake_rx = -1;
    klog("terminal: the wake-up socket failed; output is looked for every 20 ms");
    ao_unlock(&k_lock);
    close(w);
    return 1;
}

/* A new client, which replaces the one before: 1 if one came. */
static int take_client(tcptty *t)
{
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    int nc = accept(t->listen_fd, (struct sockaddr *)&a, &al);
    if (nc < 0)
        return 0;
    /* Non-blocking, so that no call on it can hold the service thread
     * (libounce's fcntl passes O_NONBLOCK as bsd's 0x800, the value
     * kplat_nx.c measured; MSG_DONTWAIT is not measured there). */
    fcntl(nc, F_SETFL, O_NONBLOCK);
    ao_lock(&k_lock);
    if (t->conn_fd >= 0)
        close(t->conn_fd);
    t->conn_fd = nc;
    t->hangup = 0;
    t->telnet_state = 0;
    t->oq_tail = t->oq_head;   /* what the one before did not take is not this one's */
    t->oq_told = 0;
    /* WILL ECHO, WILL SUPPRESS-GO-AHEAD: telnet goes to character mode. */
    static const uint8_t neg[] = {255, 251, 1, 255, 251, 3};
    oq_put(t, neg, sizeof(neg));
    klog("terminal: client %s connected", inet_ntoa(a.sin_addr));
    kcond_broadcast(&t->cv);
    kcond_broadcast(&t->ocv);
    k_poll_wake();
    ao_unlock(&k_lock);
    return 1;
}

/* What poll reported for client c: its input for the discipline, or its
 * leaving. full: its input waits, so nothing is read. 1 if anything was
 * done. */
static int client_input(tcptty *t, int c, int full, int revents)
{
    if (full) {
        /* POLLIN was not asked for: only a hangup or an error is there,
         * the client left while its input waited. It is dropped, or poll
         * would report it again at once, and again. */
        if (!(revents & (POLLHUP | POLLERR | POLLNVAL)))
            return 0;
        ao_lock(&k_lock);
        if (t->conn_fd == c)
            drop_client(t, "gone");
        ao_unlock(&k_lock);
        return 1;
    }
    uint8_t buf[1024];
    ssize_t got = recv(c, buf, sizeof(buf), MSG_DONTWAIT);
    if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return 0;
    ao_lock(&k_lock);
    if (t->conn_fd == c) {
        if (got > 0)
            input_telnet(t, buf, (size_t)got);
        else
            drop_client(t, "gone");
    }
    ao_unlock(&k_lock);
    return 1;
}

/* Sends the client what is queued for it, without k_lock (send does not
 * wait), at most 8 chunks before input gets its turn; and drops a client
 * that has taken nothing for CLIENT_STALL_NS. 1 if anything happened. */
static int flush_client(tcptty *t)
{
    static uint8_t chunk[16 << 10];   /* the service thread's alone */
    int did = 0;
    ao_lock(&k_lock);
    int c = t->conn_fd;
    for (int i = 0; i < 8 && c >= 0 && t->conn_fd == c; i++) {
        uint64_t at = t->oq_tail;
        size_t k = oq_peek(t, chunk, sizeof(chunk));
        if (!k)
            break;
        ao_unlock(&k_lock);
        ssize_t n = send(c, chunk, k, MSG_DONTWAIT | MSG_NOSIGNAL);
        int e = n < 0 ? errno : 0;
        ao_lock(&k_lock);
        if (t->conn_fd != c)
            break;
        if (n > 0) {
            /* The queue goes on after what was sent, unless more of it
             * was dropped meanwhile (Ctrl-C, a writer that stopped
             * waiting). */
            if (t->oq_tail < at + (uint64_t)n)
                t->oq_tail = at + (uint64_t)n;
            t->oq_since = k_now_ns();
            kcond_broadcast(&t->ocv);
            did = 1;
            if ((size_t)n < k)
                break;
        } else if (n == 0 || e == EAGAIN || e == EWOULDBLOCK || e == EINTR) {
            break;   /* it takes nothing now: tried again on POLLOUT, or in OQ_PROBE_MS */
        } else {
            drop_client(t, "gone");
            did = 1;
        }
    }
    if (t->conn_fd >= 0 && t->oq_head != t->oq_tail && k_now_ns() - t->oq_since > CLIENT_STALL_NS) {
        drop_client(t, "stopped reading; disconnected");
        did = 1;
    }
    ao_unlock(&k_lock);
    return did;
}

/* The thread that accepts clients, reads from them and sends them their
 * output. It polls with a timeout, so that it sees k_stopping and ends at
 * shutdown. */
static void tty_service(void *arg)
{
    tcptty *t = arg;
    while (!k_stopping) {
        struct pollfd pf[3];
        int n = 0, iw = -1, ic = -1;
        ao_lock(&k_lock);
        int c = t->conn_fd, w = t->wake_rx;
        /* Flow control: while the programs have not read what came (a big
         * paste), nothing more is read from the client, and TCP holds the
         * sender back. One recv() and a whole edited line must still fit. */
        int full = t->q_len + 1024 + sizeof(t->line) > QMAX;
        int pending = t->oq_head != t->oq_tail;
        t->awake = 0;   /* output queued from now on wakes the poll */
        ao_unlock(&k_lock);
        pf[n++] = (struct pollfd){t->listen_fd, POLLIN, 0};
        if (w >= 0) {
            iw = n;
            pf[n++] = (struct pollfd){w, POLLIN, 0};
        }
        if (c >= 0) {
            ic = n;
            pf[n++] = (struct pollfd){c, (short)((full ? 0 : POLLIN) | (pending ? POLLOUT : 0)), 0};
        }
        /* While output waits, sends are tried every OQ_PROBE_MS: a client
         * that reads slowly frees less than POLLOUT waits for, and its
         * progress is what writers and the stall timer go by. */
        int timeout = full || (c >= 0 && w < 0) ? 20 : pending ? OQ_PROBE_MS : 250;
        int r = poll(pf, (nfds_t)n, timeout);
        if (k_stopping)
            break;
        ao_lock(&k_lock);
        t->awake = 1;
        ao_unlock(&k_lock);
        int did = 0;
        if (r > 0 && iw >= 0 && pf[iw].revents)
            did |= take_wakeups(t, w, pf[iw].revents);
        if (r > 0 && (pf[0].revents & POLLIN) && take_client(t)) {
            did = 1;
            ic = -1;   /* what poll said there was about the client before */
        }
        if (r > 0 && ic >= 0 && (pf[ic].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
            did |= client_input(t, c, full, pf[ic].revents);
        did |= flush_client(t);
        /* Something poll reported that nothing could be done with (a
         * listening socket in error, a client socket that is writable but
         * takes nothing): a pause, so that the loop cannot spin on it. */
        if (r < 0 || (r > 0 && !did))
            nap_ms(20);
    }
    ao_lock(&k_lock);
    t->svc_done = 1;
    if (t->stop_fd >= 0)
        close(t->stop_fd);
    t->stop_fd = -1;
    ao_unlock(&k_lock);
}

/* At shutdown: no more clients. The service thread ends on its next poll
 * (the shutdown wakes it) and closes the socket then, since it may be in a
 * call on it now; if it has ended already, the socket is closed here. */
static void tty_stop(void *arg)
{
    tcptty *t = arg;
    ao_lock(&k_lock);
    if (t->conn_fd >= 0) {
        shutdown(t->conn_fd, SHUT_RDWR);
        if (t->svc_done)
            close(t->conn_fd);
        else
            t->stop_fd = t->conn_fd;
        t->conn_fd = -1;
        t->oq_tail = t->oq_head;
    }
    t->hangup = 1;
    kcond_broadcast(&t->cv);
    kcond_broadcast(&t->ocv);
    ao_unlock(&k_lock);
}

/* ---- the screen's end (localterm.h) ---------------------------------------- */

void tty_input_local(const uint8_t *buf, size_t len)
{
    tcptty *t = &g_tty;
    ao_lock(&k_lock);
    if (t->ready) {
        for (size_t i = 0; i < len; i++)
            input_byte(t, buf[i]);
        input_done(t);
    }
    ao_unlock(&k_lock);
}

/* The same with k_lock held: the display's thread never waits for it
 * (localterm.c hands its bytes over with k_lock tried, or through the
 * k_lock agent). */
void tty_input_locked(const uint8_t *buf, size_t len)
{
    tcptty *t = &g_tty;
    if (t->ready) {
        for (size_t i = 0; i < len; i++)
            input_byte(t, buf[i]);
        input_done(t);
    }
}

void tty_reply_locked(const uint8_t *buf, size_t len)
{
    tcptty *t = &g_tty;
    if (!t->ready || t->conn_fd >= 0)
        return;
    for (size_t i = 0; i < len; i++)
        input_byte(t, buf[i]);
    input_done(t);
}

void tty_set_winsize(int rows, int cols, int xpixel, int ypixel)
{
    tcptty *t = &g_tty;
    ao_lock(&k_lock);
    tty_init(t);
    int changed = t->ws.ws_row != rows || t->ws.ws_col != cols;
    t->ws.ws_row = (uint16_t)rows;
    t->ws.ws_col = (uint16_t)cols;
    t->ws.ws_xpixel = (uint16_t)xpixel;
    t->ws.ws_ypixel = (uint16_t)ypixel;
    if (changed && t->pgrp)
        k_signal_pgrp(t->pgrp, LX_SIGWINCH);
    ao_unlock(&k_lock);
}

/* ---- the file ------------------------------------------------------------- */

static long tt_read(kfile *f, void *buf, size_t len)
{
    tcptty *t = f->priv;
    for (;;) {
        long bg = k_tty_job_check(console_session(), t->pgrp, LX_SIGTTIN);   /* a background reader stops */
        if (bg)
            return bg;
        if (t->q_len) {
            size_t n = len;
            if (t->tio.c_lflag & LFLAG_ICANON) {
                /* One line at most. */
                size_t i = 0;
                while (i < t->q_len && t->q[i] != '\n')
                    i++;
                if (i < t->q_len)
                    i++;
                if (n > i)
                    n = i;
            }
            if (n > t->q_len)
                n = t->q_len;
            memcpy(buf, t->q, n);
            memmove(t->q, t->q + n, t->q_len - n);
            t->q_len -= n;
            return (long)n;
        }
        if (t->eof) {
            t->eof = 0;
            return 0;
        }
        if (f->flags & LX_O_NONBLOCK)
            return -LX_EAGAIN;
        task *self = k_task();
        ao_thread *th = k_current();
        if (self && (self->state != TASK_RUNNING || (self->sigpending & (1ULL << (LX_SIGKILL - 1)))))
            return -LX_EINTR;
        if (th && k_signal_interrupts(th))
            return -LX_ERESTARTSYS;
        kcond_wait(&t->cv, 200000000);
    }
}

/* How many of the len bytes at p make at most room bytes of output (ONLCR
 * makes a newline two). */
static size_t out_fit(const tcptty *t, const uint8_t *p, size_t len, size_t room)
{
    if (!((t->tio.c_oflag & OFLAG_OPOST) && (t->tio.c_oflag & OFLAG_ONLCR)))
        return len < room ? len : room;
    size_t i = 0;
    for (; i < len; i++) {
        size_t w = p[i] == '\n' ? 2 : 1;
        if (w > room)
            break;
        room -= w;
    }
    return i;
}

/* A process that ends when this call returns has no use for waiting:
 * SIGKILL, or a pending signal with the default action (the dispatcher's
 * k_check_fatal ends the process then, whatever the mask). */
static int ending(const task *self)
{
    /* k_check_fatal's own rule: a signal it leaves pending (SIGWINCH, say)
     * must not stop writes, or they would fail again and again. */
    return k_should_die(self) || k_fatal_pending(self);
}

/* Output goes to the screen and into the client's queue in the same
 * pieces. When the queue has no room, a blocking writer waits for the
 * client with k_lock let go, so that the rest of the kernel, the quit and
 * Ctrl-C go on meanwhile. It stops when its process is ending, and stops
 * waiting when the client has taken nothing for OQ_PATIENCE_NS (the client
 * then loses its oldest output). A non-blocking writer never waits. */
static long tt_write(kfile *f, const void *buf, size_t len)
{
    tcptty *t = f->priv;
    const uint8_t *p = buf;
    task *self = k_task();
    ao_thread *th = k_current();
    int wait = self && th && !(f->flags & LX_O_NONBLOCK);
    if (t->tio.c_lflag & LFLAG_TOSTOP) {
        long bg = k_tty_job_check(console_session(), t->pgrp, LX_SIGTTOU);   /* a background writer stops */
        if (bg)
            return bg;
    }
    int whole = out_fit(t, p, len, OQ_PIECE) == len;
    size_t done = 0;
    while (done < len) {
        size_t n = len - done;
        if (t->conn_fd >= 0 && wait) {
            /* Checked before every piece, as Linux checks for signals: the
             * rest of a write that Ctrl-C interrupted (which emptied the
             * queue) would otherwise come after the ^C. */
            if (ending(self))
                return done ? (long)done : -LX_EINTR;
            size_t room = oq_room(t);
            size_t fit = out_fit(t, p + done, n, room);
            if (fit < n && (whole || room < OQ_PIECE)) {
                if (k_signal_interrupts(th))
                    return done ? (long)done : -LX_ERESTARTSYS;
                if (k_now_ns() - t->oq_since >= OQ_PATIENCE_NS) {
                    wait = 0;
                    continue;
                }
                kcond_wait(&t->ocv, OQ_PROBE_MS * 1000000LL);
                /* k_lock was let go. The process may have ended or called
                 * execve meanwhile (this thread then ends in the
                 * dispatcher), or another of its threads may have unmapped
                 * the rest of buf: touching that would be a data abort,
                 * which ends the whole process on the console. */
                if (ending(self) || th->old_mm)
                    return done ? (long)done : -LX_EINTR;
                if (!self->mm || mm_check(self->mm, (uintptr_t)(p + done), len - done, 0))
                    return done ? (long)done : -LX_EFAULT;
                continue;
            }
            n = fit;
        }
        out(t, p + done, n);
        done += n;
    }
    return (long)len;
}

static int tt_poll(kfile *f)
{
    tcptty *t = f->priv;
    return LX_POLLOUT | (t->q_len || t->eof ? LX_POLLIN : 0) | (t->hangup ? LX_POLLHUP : 0);
}

static long tt_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    tcptty *t = f->priv;
    switch (req) {
    case LX_TCGETS:
        return copy_to_user(arg, &t->tio, sizeof(t->tio)) ? -LX_EFAULT : 0;
    case LX_TCGETS2: {
        lx_termios2 t2 = {t->tio, 38400, 38400};
        return copy_to_user(arg, &t2, sizeof(t2)) ? -LX_EFAULT : 0;
    }
    case LX_TCSETS:
    case LX_TCSETSW:
    case LX_TCSETSF:
    case LX_TCSETS2:
    case LX_TCSETSW2:
    case LX_TCSETSF2: {
        long bg = k_tty_job_check(console_session(), t->pgrp, LX_SIGTTOU);   /* (a background caller stops) */
        if (bg)
            return bg;
        lx_termios n;
        if (copy_from_user(&n, arg, sizeof(n)))   /* termios2 begins with a termios */
            return -LX_EFAULT;
        if (req == LX_TCSETSF || req == LX_TCSETSF2)
            t->q_len = 0;
        /* Leaving canonical mode: what was typed is input now. */
        if ((t->tio.c_lflag & LFLAG_ICANON) && !(n.c_lflag & LFLAG_ICANON) && t->line_len) {
            enqueue(t, t->line, t->line_len);
            t->line_len = 0;
        }
        t->tio = n;
        return 0;
    }
    case LX_TIOCGWINSZ:
        return copy_to_user(arg, &t->ws, sizeof(t->ws)) ? -LX_EFAULT : 0;
    case LX_TIOCSWINSZ: {
        lx_winsize ws;
        if (copy_from_user(&ws, arg, sizeof(ws)))
            return -LX_EFAULT;
        int changed = memcmp(&ws, &t->ws, sizeof(ws)) != 0;
        t->ws = ws;
        if (changed && t->pgrp)
            k_signal_pgrp(t->pgrp, LX_SIGWINCH);   /* a new size: its foreground group redraws */
        return 0;
    }
    case LX_TIOCGPGRP: {
        int pg = t->pgrp ? t->pgrp : k_task()->pgid;
        return copy_to_user(arg, &pg, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCSPGRP: {
        /* Linux's rules: the caller's controlling terminal (a background
         * caller stops first), and a group of its session. */
        long bg = k_tty_job_check(console_session(), t->pgrp, LX_SIGTTOU);
        if (bg)
            return bg == -LX_EIO ? -LX_ENOTTY : bg;
        int pg;
        if (copy_from_user(&pg, arg, 4))
            return -LX_EFAULT;
        long ok = k_tty_check_pgrp(console_session(), pg);
        if (ok)
            return ok;
        t->pgrp = pg;
        return 0;
    }
    case LX_TIOCGSID: {
        int sid = k_console_sid();
        return copy_to_user(arg, &sid, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCSCTTY:
        return k_console_sctty();
    case LX_TIOCNOTTY:
        return k_console_notty(t->pgrp);
    case LX_FIONREAD: {
        int n = (int)t->q_len;
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    }
    return -LX_ENOTTY;
}

static const fops tt_fops = {
    .read = tt_read,
    .write = tt_write,
    .ioctl = tt_ioctl,
    .poll = tt_poll,
};

/* The service thread's wake-up: a datagram over 127.0.0.1 to a socket it
 * polls (the console has no pipes; cordial-switch2 measured UDP over
 * 127.0.0.1 working there). Without one, the thread looks every 20 ms. */
static void wake_init(tcptty *t)
{
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    if (rx >= 0)
        fcntl(rx, F_SETFL, O_NONBLOCK);   /* take_wakeups reads until it is empty */
    if (tx >= 0)
        fcntl(tx, F_SETFL, O_NONBLOCK);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (rx >= 0 && tx >= 0 && !bind(rx, (struct sockaddr *)&a, sizeof(a)) &&
        !getsockname(rx, (struct sockaddr *)&a, &al) && !connect(tx, (struct sockaddr *)&a, sizeof(a))) {
        ao_lock(&k_lock);
        t->wake_rx = rx;
        t->wake_tx = tx;
        ao_unlock(&k_lock);
        return;
    }
    klog("terminal: no wake-up socket (errno %d); output is looked for every 20 ms", errno);
    if (rx >= 0)
        close(rx);
    if (tx >= 0)
        close(tx);
}

/* Sets up the terminal: screen (may be NULL) gets a copy of all output.
 * With port > 0 it also listens there, spawn running the service function
 * on a host thread. -1 if it cannot listen; the terminal still works when
 * it has a screen. On the PC, the screen is VT 1 when display_host.c is
 * asked for (AO_SCREENSHOT, AO_DISPLAY_INPUT). */
int tty_tcp_start(int port, void (*spawn)(void (*fn)(void *), void *arg), void (*screen)(const char *, size_t))
{
    tcptty *t = &g_tty;
    int local = 0;
#ifdef AO_HOST
    if (!screen && lterm_host_wanted()) {
        screen = lterm_output;
        local = 1;
    }
#endif
    ao_lock(&k_lock);
    tty_init(t);
    t->screen = screen;
    if (screen)
        g_tty_on = 1;
    ao_unlock(&k_lock);
    if (local)
        lterm_attach();
    if (port <= 0)
        return 0;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    fcntl(fd, F_SETFL, O_NONBLOCK);   /* accept after poll must not wait for a client that left */
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) < 0 || listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    ao_lock(&k_lock);
    t->listen_fd = fd;
    g_tty_on = 1;
    ao_unlock(&k_lock);
    wake_init(t);
    spawn(tty_service, t);
    k_on_shutdown(tty_stop, t);
    return 0;
}

kfile *tty_tcp_file(int flags)
{
    kfile *f = kfile_new(&tt_fops, flags);
    f->priv = &g_tty;
    /* Its device's name (ttyname): login reopens its terminal by name after
     * setsid, when /dev/tty is no longer the console for it (synth.c). */
    snprintf(f->path, sizeof(f->path), "/dev/console");
    return f;
}

int tty_tcp_active(void) { return g_tty_on; }
