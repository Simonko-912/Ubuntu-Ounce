/* SPDX-License-Identifier: MIT
 *
 * Sockets.
 *
 *   - AF_INET and AF_INET6, TCP and UDP: the platform's BSD sockets
 *     (hsock_*: the PC's own in kplat_host.c, bsd:u in kplat_nx.c). They
 *     are non-blocking underneath; a call that must wait asks the network
 *     watcher to watch the socket and sleeps on the poll condition
 *     (k_poll_sleep, which releases k_lock), then tries again.
 *   - The network watcher: one host thread that waits in the platform's
 *     poll for the sockets somebody waits on, and wakes the waiters
 *     (k_poll_wake). Interest is one-shot: what the watcher reports is
 *     dropped, and a waiter that still has nothing asks again. So only the
 *     watcher holds a bsd session while it waits on the console.
 *   - AF_UNIX, stream, datagram and seqpacket: here in the kernel, as pipes
 *     are: socketpair, bind (to a path, which gets a socket file, or to an
 *     abstract name), listen, connect, accept, SCM_RIGHTS, SCM_CREDENTIALS
 *     and SO_PEERCRED. As with pipes, a receiver's queue grows instead of
 *     blocking the sender (fork runs as vfork, proc.c), up to UNIX_MAX.
 *   - AF_INET6 where the platform has no IPv6 (the console's bsd:u): as
 *     Linux with no IPv6 route ("tier 1"). An AF_INET host socket carries
 *     what IPv6 can reach then: ::1 (127.0.0.1) and IPv4-mapped addresses.
 *     Any other address is unreachable (ENETUNREACH), and only :: and ::1
 *     can be bound (EADDRNOTAVAIL).
 *   - ICMP echo sockets for ping: SOCK_DGRAM (Linux's "ping sockets") and,
 *     for root, SOCK_RAW, IPPROTO_ICMP (and ICMPv6 echo to ::1). The
 *     platform's raw ICMP socket carries them; the loader does what Linux's
 *     ping sockets do (the identifier, the checksum, picking the replies).
 *   - AF_NETLINK, NETLINK_ROUTE: answered here from the network model
 *     (netif.c, netlink.c), as a Linux kernel would: "ip", getifaddrs,
 *     if_nameindex, GLib's network monitor. Other protocols, and the other
 *     families: EPROTONOSUPPORT and EAFNOSUPPORT.
 *
 * Every address, option, flag and errno here is Linux's (lx_abi.h).
 */
#include "kernel.h"
#include "cred.h"
#include "hooks.h"
#include "syscalls.h"
#include "netif.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UNIX_MAX (64u << 20)    /* bytes queued for one AF_UNIX socket before a sender waits */
#define UNIX_BACKLOG_MAX 4096   /* connections waiting for accept */
#define INET_CHUNK (256u << 10) /* a stream send goes to the platform in pieces this big */
#define SOCK_RECHECK_NS 200000000LL /* a waiter looks again at least this often (a kill must reach it) */

enum { SHUT_RD_BIT = 1, SHUT_WR_BIT = 2 };

typedef struct umsg umsg;
struct umsg {
    umsg *next;
    size_t len, off;        /* data, and how much of it was read (streams) */
    kfile **fds;            /* SCM_RIGHTS: references, handed over on receipt */
    int nfds;
    lx_ucred cred;          /* the sender */
    lx_sockaddr_un from;    /* datagrams: the sender's name */
    uint32_t fromlen;
    int aux;                /* ICMP: the reply's TTL; netlink: the multicast group (0: none) */
    uint8_t data[];
};

typedef struct ksock ksock;
struct ksock {
    int family, type, proto;
    uint64_t id;
    kfile *file;            /* NULL while a connection waits in a listener's queue */
    int64_t rcvtimeo, sndtimeo;   /* ns; 0: none */
    int shut;               /* SHUT_RD_BIT, SHUT_WR_BIT: this end's shutdown */
    int listening, backlog;
    int passcred;
    uint32_t uid;           /* the creator's effective uid (/proc/net) */
    /* AF_INET, AF_INET6 */
    int h;                  /* the platform's socket */
    int want;               /* events a waiter waits for: the watcher watches them */
    ksock *wnext;           /* on g_watch */
    int loopback;           /* connected to the loopback (netif.c's counters) */
    /* AF_INET6 without the platform's IPv6 ("tier 1"): an AF_INET host
     * socket carries the IPv4-mapped part; ::1 is 127.0.0.1. */
    int emu6;               /* carried by an AF_INET host socket */
    int v6only;             /* IPV6_V6ONLY (Linux's default: 0) */
    int loop6;              /* bound or connected through ::1: names say ::1 */
    int virt6;              /* bound where nothing can reach it (V6ONLY ::, or a ::1 the IPv4 side holds) */
    int bound6;             /* bound (virt6 sockets have no host binding) */
    lx_sockaddr_in6 name6;  /* a virt6 socket's bound name */
    /* AF_UNIX */
    ksock *peer;            /* stream: the other end (NULL once it closed); datagram: connect's target */
    int connected;          /* stream, seqpacket: connected once */
    int err;                /* SO_ERROR */
    umsg *rq, *rq_tail;     /* received and not yet read */
    size_t rq_bytes;
    ksock **pending;        /* a listener's connections, not yet accepted */
    int npending;
    lx_sockaddr_un name;    /* the bound name */
    uint32_t namelen;       /* 0: unbound */
    vnode *bound_vn;        /* bound to a path: its socket file */
    lx_ucred peercred;      /* SO_PEERCRED */
    ksock *unext;           /* on g_unix */
    /* ICMP echo sockets (h: the platform's raw ICMP socket); the received
     * replies wait in rq */
    int icmp;               /* ICMP_DGRAM, ICMP_RAW, or 0 */
    uint16_t icmp_id;       /* ICMP_DGRAM: the identifier, network order (Linux: the "port") */
    int icmp_bound;
    uint32_t icmp_addr;     /* the bound address, network order */
    uint32_t icmp_peer;     /* connect's address (icmp_connected) */
    int icmp_connected;
    uint32_t icmp_filter;   /* ICMP_RAW: ICMP_FILTER, the types it does not want */
    int recvttl;            /* IP_RECVTTL, IPV6_RECVHOPLIMIT */
    /* AF_NETLINK */
    uint32_t nl_pid, nl_groups;
    int nl_bound, nl_strict, nl_nobufs, nl_overrun, nl_pktinfo;
    ksock *nnext;           /* on g_netlink */
};

enum { ICMP_DGRAM = 1, ICMP_RAW = 2 };

static const fops sock_fops;
static ksock *g_watch;      /* the host sockets */
static ksock *g_unix;       /* the AF_UNIX sockets */
static ksock *g_netlink;    /* the AF_NETLINK sockets */
static uint64_t g_next_id = 1;
static int g_watcher_on;

static ksock *sock_of(kfile *f) { return f && f->ops == &sock_fops ? f->priv : NULL; }

static int is_stream(const ksock *s) { return s->type == LX_SOCK_STREAM || s->type == LX_SOCK_SEQPACKET; }

static int nonblocking(kfile *f, int flags) { return (f->flags & LX_O_NONBLOCK) || (flags & LX_MSG_DONTWAIT); }

static uint64_t deadline_of(int64_t timeo) { return timeo > 0 ? k_now_ns() + (uint64_t)timeo : 0; }

static lx_ucred my_cred(void)
{
    task *t = k_task();
    lx_ucred c = {t ? t->pid : 1, t ? t->cred.euid : 0, t ? t->cred.egid : 0};
    return c;
}

static int signal_pending(void) { return k_signal_interrupts(k_current()); }

/* The kill rule (as pipe_read's): SIGKILL waits, or the task is ending
 * (shutdown kills every process and waits for their calls to return). */
static int must_stop(void)
{
    task *t = k_task();
    return t && (t->state != TASK_RUNNING || (t->sigpending & (1ULL << (LX_SIGKILL - 1))));
}

static void watch(ksock *s, int events);

/* Waits until something may have changed for s: 0, or -ERESTARTSYS (a
 * signal waits: restarted after an SA_RESTART handler; -EINTR for a socket
 * with SO_RCVTIMEO or SO_SNDTIMEO, Linux's sock_intr_errno), or -EAGAIN
 * (the deadline passed). For a host socket, the watcher is asked to watch
 * for events first. */
static int sock_sleep(ksock *s, int events, uint64_t deadline)
{
    if (signal_pending() || must_stop())
        return deadline ? -LX_EINTR : -LX_ERESTARTSYS;
    int64_t left = SOCK_RECHECK_NS;
    if (deadline) {
        uint64_t now = k_now_ns();
        if (now >= deadline)
            return -LX_EAGAIN;
        if ((int64_t)(deadline - now) < left)
            left = (int64_t)(deadline - now);
    }
    if (s->h >= 0)
        watch(s, events);
    k_poll_sleep(left);
    return 0;
}

static ksock *sock_new(int family, int type, int proto)
{
    ksock *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->family = family;
    s->type = type;
    s->proto = proto;
    s->id = g_next_id++;
    s->h = -1;
    task *t = k_task();
    s->uid = t ? t->cred.euid : 0;
    return s;
}

static kfile *sock_file(ksock *s, int flags)
{
    kfile *f = kfile_new(&sock_fops, LX_O_RDWR | K_O_SOCKET | (flags & LX_O_NONBLOCK));
    f->priv = s;
    s->file = f;
    snprintf(f->path, sizeof(f->path), "socket:[%llu]", (unsigned long long)(s->id + 4096));
    return f;
}

static long sock_install(task *T, ksock *s, int flags)
{
    return fd_install(T, sock_file(s, flags), 0, flags & LX_O_CLOEXEC);
}

/* Copies an address out as accept, getsockname and recvfrom do: as much as
 * fits, and the full length. */
static int put_addr(uint64_t uaddr, uint64_t ulen, const void *addr, uint32_t alen)
{
    if (!uaddr || !ulen)
        return 0;
    int32_t ul;
    if (copy_from_user(&ul, ulen, 4))
        return -LX_EFAULT;
    if (ul < 0)
        return -LX_EINVAL;
    uint32_t n = (uint32_t)ul < alen ? (uint32_t)ul : alen;
    if (n && copy_to_user(uaddr, addr, n))
        return -LX_EFAULT;
    return copy_to_user(ulen, &alen, 4) ? -LX_EFAULT : 0;
}

static int get_addr(uint64_t uaddr, uint32_t len, lx_sockaddr_storage *a)
{
    if ((int32_t)len < 0 || len > sizeof(*a))
        return -LX_EINVAL;
    memset(a, 0, sizeof(*a));
    if (len && copy_from_user(a, uaddr, len))
        return -LX_EFAULT;
    return 0;
}

static int64_t timeval_ns(const lx_timeval *tv)
{
    if (tv->tv_sec < 0 || tv->tv_usec < 0 || tv->tv_usec >= 1000000)
        return -1;
    if (tv->tv_sec > 1000000000)
        return 0;   /* "for ever" */
    return tv->tv_sec * 1000000000LL + tv->tv_usec * 1000LL;
}

/* ---- the network watcher --------------------------------------------- */

static void net_watcher(void *arg)
{
    (void)arg;
    hsock_pollfd *set = NULL;
    uint64_t *ids = NULL;
    int cap = 0;
    ao_lock(&k_lock);
    while (!k_stopping) {
        int n = 0;
        for (ksock *s = g_watch; s; s = s->wnext) {
            if (!s->want)
                continue;
            if (n == cap) {
                int nc = cap ? cap * 2 : 32;
                hsock_pollfd *ns = realloc(set, sizeof(*set) * (size_t)nc);
                uint64_t *ni = realloc(ids, sizeof(*ids) * (size_t)nc);
                if (ns)
                    set = ns;
                if (ni)
                    ids = ni;
                if (!ns || !ni)
                    break;
                cap = nc;
            }
            set[n].h = s->h;
            set[n].events = s->want;
            set[n].revents = 0;
            ids[n] = s->id;
            n++;
        }
        ao_unlock(&k_lock);
        int r = hsock_wait(set, n, 250);   /* k_stopping is seen within 250 ms at worst */
        ao_lock(&k_lock);
        if (r <= 0)
            continue;
        int woke = 0;
        for (int i = 0; i < n; i++) {
            if (!set[i].revents)
                continue;
            for (ksock *s = g_watch; s; s = s->wnext)
                if (s->id == ids[i]) {
                    s->want = 0;   /* one-shot: a waiter asks again */
                    woke = 1;
                    break;
                }
        }
        if (woke)
            k_poll_wake();
    }
    ao_unlock(&k_lock);
    free(set);
    free(ids);
}

/* At shutdown (k_stopping is set, k_lock not held): the watcher leaves its
 * wait now, and the platform's sockets close, whatever still holds them.
 * A socket closed here answers EBADF from then on. */
static void watcher_stop(void *arg)
{
    (void)arg;
    hsock_kick();
    ao_lock(&k_lock);
    for (ksock *s = g_watch; s; s = s->wnext) {
        if (s->h >= 0)
            hsock_close(s->h);
        s->h = -1;
        s->want = 0;
    }
    ao_unlock(&k_lock);
}

static void watch(ksock *s, int events)
{
    /* A tier-1 socket bound where nothing can reach it (virt6) never uses
     * its host socket, which stays unbound: Linux reports POLLHUP for such
     * a TCP socket at once, so watching it would wake its waiter again and
     * again (a V6ONLY [::] listener kept the PC loader at full load). */
    if (s->virt6)
        return;
    events &= LX_POLLIN | LX_POLLPRI | LX_POLLOUT | LX_POLLRDNORM | LX_POLLWRNORM | LX_POLLRDHUP;
    if (!events)
        events = LX_POLLIN;
    if ((s->want | events) == s->want)
        return;
    s->want |= events;
    if (!g_watcher_on && !k_stopping) {
        g_watcher_on = 1;
        k_on_shutdown(watcher_stop, NULL);
        kplat_service_thread(net_watcher, NULL);
    }
    hsock_kick();
}

static void unwatch(ksock *s)
{
    for (ksock **p = &g_watch; *p; p = &(*p)->wnext)
        if (*p == s) {
            *p = s->wnext;
            break;
        }
    if (s->want)
        hsock_kick();
    s->want = 0;
}

/* ---- AF_INET, AF_INET6: the platform's sockets ------------------------- */

/* Whether the platform's sockets do IPv6 (-1: not asked yet). */
static int g_inet6 = -1;

static int platform_inet6(void)
{
    if (g_inet6 < 0) {
        int h = hsock_socket(LX_AF_INET6, LX_SOCK_DGRAM, 0);
        g_inet6 = h >= 0;
        if (h >= 0)
            hsock_close(h);
    }
    return g_inet6;
}

static int is_lo4(uint32_t a) { return (a & 0xff) == 127; }   /* 127/8 (network order) */

/* Does an address (Linux's) name the loopback? For netif.c's counters. */
static int addr_is_lo(const void *addr, uint32_t len)
{
    lx_sockaddr_in6 a;
    if (!addr || len < 8)
        return 0;
    memset(&a, 0, sizeof(a));
    memcpy(&a, addr, len < sizeof(a) ? len : sizeof(a));
    if (a.sin6_family == LX_AF_INET) {
        uint32_t v;
        memcpy(&v, (const uint8_t *)addr + 4, 4);
        return is_lo4(v);
    }
    if (a.sin6_family != LX_AF_INET6 || len < 24)
        return 0;
    static const uint8_t loop[16] = {[15] = 1}, mapped[12] = {[10] = 0xff, [11] = 0xff};
    return !memcmp(a.sin6_addr, loop, 16) || (!memcmp(a.sin6_addr, mapped, 12) && a.sin6_addr[12] == 127);
}

static long icmp_new(int family, int type, int proto, int emu6, ksock **out);

static long inet_new(int family, int type, int proto, ksock **out)
{
    if (type != LX_SOCK_STREAM && type != LX_SOCK_DGRAM && type != LX_SOCK_RAW)
        return -LX_ESOCKTNOSUPPORT;
    int emu6 = family == LX_AF_INET6 && !platform_inet6();
    if ((family == LX_AF_INET && proto == LX_IPPROTO_ICMP) || (emu6 && proto == LX_IPPROTO_ICMPV6))
        return icmp_new(family, type, proto, emu6, out);
    if (type == LX_SOCK_RAW) {
        task *t = k_task();
        if (t && t->cred.euid != 0)
            return -LX_EPERM;   /* CAP_NET_RAW is root's */
        if (emu6)
            return -LX_EPROTONOSUPPORT;   /* raw IPv6 needs IPv6 */
    }
    int h = hsock_socket(emu6 ? LX_AF_INET : family, type, proto);
    if (h < 0)
        return h;
    ksock *s = sock_new(family, type, proto);
    if (!s) {
        hsock_close(h);
        return -LX_ENOMEM;
    }
    s->h = h;
    s->emu6 = emu6;
    s->wnext = g_watch;
    g_watch = s;
    *out = s;
    return 0;
}

/* ---- tier 1: AF_INET6 over the platform's IPv4 -------------------------------- */

enum { A6_ANY, A6_LOOP, A6_MAPPED, A6_OTHER };

static int a6_kind(const uint8_t *a)
{
    static const uint8_t zero[16], loop[16] = {[15] = 1}, mapped[12] = {[10] = 0xff, [11] = 0xff};
    if (!memcmp(a, zero, 16))
        return A6_ANY;
    if (!memcmp(a, loop, 16))
        return A6_LOOP;
    if (!memcmp(a, mapped, 12))
        return A6_MAPPED;
    return A6_OTHER;
}

/* A Linux AF_INET6 address (as the guest gave it) to the AF_INET address the
 * host socket takes. *kind says which it was. 0, or -errno. */
static int a6_to_4(const lx_sockaddr_storage *in, uint32_t len, lx_sockaddr_in *out, int *kind)
{
    lx_sockaddr_in6 a;
    if (len < 24 || in->ss_family != LX_AF_INET6)
        return in->ss_family == LX_AF_UNSPEC && len >= 2 ? 1 : -LX_EINVAL;   /* 1: AF_UNSPEC, passed on */
    memset(&a, 0, sizeof(a));
    memcpy(&a, in, len < sizeof(a) ? len : sizeof(a));
    memset(out, 0, sizeof(*out));
    out->sin_family = LX_AF_INET;
    out->sin_port = a.sin6_port;
    *kind = a6_kind(a.sin6_addr);
    switch (*kind) {
    case A6_ANY: out->sin_addr = 0; break;
    case A6_LOOP: out->sin_addr = 0x0100007f; break;   /* 127.0.0.1, network order */
    case A6_MAPPED: memcpy(&out->sin_addr, a.sin6_addr + 12, 4); break;
    default: break;
    }
    return 0;
}

/* The host's AF_INET name back to the guest's AF_INET6 one. */
static uint32_t a4_to_6(const void *in4, int loop6, lx_sockaddr_storage *out)
{
    lx_sockaddr_in a;
    memcpy(&a, in4, sizeof(a));
    lx_sockaddr_in6 b;
    memset(&b, 0, sizeof(b));
    b.sin6_family = LX_AF_INET6;
    b.sin6_port = a.sin_port;
    if (a.sin_family != LX_AF_INET) {
        /* nothing (an unconnected UDP peer) */
    } else if (loop6 && a.sin_addr == 0x0100007f) {
        b.sin6_addr[15] = 1;
    } else if (a.sin_addr) {
        b.sin6_addr[10] = b.sin6_addr[11] = 0xff;
        memcpy(b.sin6_addr + 12, &a.sin_addr, 4);
    }
    memset(out, 0, sizeof(*out));
    memcpy(out, &b, sizeof(b));
    return sizeof(b);
}

static long emu6_bind(ksock *s, const lx_sockaddr_storage *a, uint32_t len)
{
    lx_sockaddr_in a4;
    int kind;
    int rc = a6_to_4(a, len, &a4, &kind);
    if (rc)
        return rc < 0 ? rc : -LX_EAFNOSUPPORT;
    if (s->bound6)
        return -LX_EINVAL;
    if (kind == A6_OTHER)
        return -LX_EADDRNOTAVAIL;   /* no IPv6 address here but ::1 */
    if (kind == A6_MAPPED && s->v6only)
        return -LX_EINVAL;
    if (kind == A6_ANY && s->v6only) {
        s->virt6 = s->bound6 = 1;   /* only IPv6 could reach it, and there is none */
        memcpy(&s->name6, a, sizeof(s->name6));
        return 0;
    }
    rc = hsock_bind(s->h, &a4, sizeof(a4));
    if (rc == -LX_EADDRINUSE && kind == A6_LOOP && s->v6only) {
        /* ::1 and 127.0.0.1 share the host's port: a program that binds
         * both (ssh -L localhost:N) gets the IPv4 one, the other stays apart */
        s->virt6 = 1;
        memcpy(&s->name6, a, sizeof(s->name6));
        rc = 0;
    }
    if (!rc) {
        s->bound6 = 1;
        s->loop6 = kind == A6_LOOP;
    }
    return rc;
}

static int emu6_dest(ksock *s, const lx_sockaddr_storage *a, uint32_t len, lx_sockaddr_in *a4)
{
    int kind;
    int rc = a6_to_4(a, len, a4, &kind);
    if (rc)
        return rc;   /* 1: AF_UNSPEC */
    if (kind == A6_OTHER || (kind == A6_MAPPED && s->v6only))
        return -LX_ENETUNREACH;   /* Linux, with no IPv6 route */
    if (kind == A6_ANY)
        a4->sin_addr = 0x0100007f;   /* Linux: connecting to :: means the loopback */
    if (kind == A6_LOOP || kind == A6_ANY)
        s->loop6 = 1;
    return 0;
}

static long inet_connect(kfile *f, ksock *s, const void *addr, uint32_t len)
{
    long r = hsock_connect(s->h, addr, len);
    /* (EALREADY: a blocking connect made again after a signal waits on) */
    if ((r != -LX_EINPROGRESS && r != -LX_EALREADY) || (f->flags & LX_O_NONBLOCK))
        return r;
    uint64_t deadline = deadline_of(s->sndtimeo);
    for (;;) {
        if (hsock_poll(s->h) & (LX_POLLOUT | LX_POLLERR | LX_POLLHUP)) {
            int err = 0;
            uint32_t l = sizeof(err);
            int rc = hsock_getsockopt(s->h, LX_SOL_SOCKET, LX_SO_ERROR, &err, &l);
            if (rc)
                return rc;
            return err ? -err : 0;
        }
        int w = sock_sleep(s, LX_POLLOUT, deadline);
        if (w)
            return w == -LX_EAGAIN ? -LX_EINPROGRESS : w;
    }
}

static long inet_send(kfile *f, ksock *s, const void *buf, size_t len, int flags, const void *addr,
                      uint32_t alen)
{
    int nb = nonblocking(f, flags);
    int hflags = flags & (LX_MSG_OOB | LX_MSG_DONTROUTE | LX_MSG_EOR | LX_MSG_MORE);
    uint64_t deadline = deadline_of(s->sndtimeo);
    size_t done = 0;
    for (;;) {
        size_t chunk = len - done;
        if (s->type == LX_SOCK_STREAM && chunk > INET_CHUNK)
            chunk = INET_CHUNK;
        long r = hsock_sendto(s->h, (const uint8_t *)buf + done, chunk, hflags, addr, alen);
        if (r >= 0) {
            netif_count(addr ? addr_is_lo(addr, alen) : s->loopback, 1, (size_t)r);
            done += (size_t)r;
            if (done >= len || s->type != LX_SOCK_STREAM)
                return (long)done;
            continue;
        }
        if (r != -LX_EAGAIN)
            return done ? (long)done : r;
        if (nb)
            return done ? (long)done : -LX_EAGAIN;
        int w = sock_sleep(s, LX_POLLOUT, deadline);
        if (w)
            return done ? (long)done : w;
    }
}

static long inet_recv(kfile *f, ksock *s, void *buf, size_t len, int flags, void *addr, uint32_t *alen)
{
    int nb = nonblocking(f, flags);
    int hflags = flags & (LX_MSG_OOB | LX_MSG_PEEK | LX_MSG_TRUNC);
    int waitall = (flags & LX_MSG_WAITALL) && s->type == LX_SOCK_STREAM && !(flags & LX_MSG_PEEK);
    uint64_t deadline = deadline_of(s->rcvtimeo);
    size_t done = 0;
    for (;;) {
        uint32_t al = alen ? *alen : 0;
        long r = hsock_recvfrom(s->h, (uint8_t *)buf + done, len - done, hflags, addr, alen ? &al : NULL);
        if (r > 0 && !(flags & LX_MSG_PEEK))
            netif_count(addr && al ? addr_is_lo(addr, al) : s->loopback, 0, (size_t)r);
        if (r > 0 && waitall && done + (size_t)r < len) {
            done += (size_t)r;
            if (alen)
                *alen = al;
            continue;
        }
        if (r >= 0) {
            if (alen)
                *alen = al;
            return (long)done + r;
        }
        if (r != -LX_EAGAIN)
            return done ? (long)done : r;
        if (nb)
            return done ? (long)done : -LX_EAGAIN;
        int w = sock_sleep(s, LX_POLLIN, deadline);
        if (w)
            return done ? (long)done : w;
    }
}

/* ---- AF_UNIX ------------------------------------------------------------ */

static void umsg_free(umsg *m)
{
    for (int i = 0; i < m->nfds; i++)
        kfile_put(m->fds[i]);
    free(m->fds);
    free(m);
}

static void rq_clear(ksock *s)
{
    while (s->rq) {
        umsg *m = s->rq;
        s->rq = m->next;
        umsg_free(m);
    }
    s->rq_tail = NULL;
    s->rq_bytes = 0;
}

static ksock *unix_new(int type)
{
    ksock *s = sock_new(LX_AF_UNIX, type, 0);
    if (!s)
        return NULL;
    s->unext = g_unix;
    g_unix = s;
    return s;
}

/* The name a socket reports: its bound name, or the family alone. */
static uint32_t unix_name(const ksock *s, lx_sockaddr_un *out)
{
    if (s && s->namelen) {
        *out = s->name;
        return s->namelen;
    }
    memset(out, 0, sizeof(*out));
    out->sun_family = LX_AF_UNIX;
    return 2;
}

static int abstract_name(const lx_sockaddr_un *a, uint32_t len) { return len > 2 && a->sun_path[0] == 0; }

static ksock *unix_find_abstract(const lx_sockaddr_un *a, uint32_t len)
{
    for (ksock *s = g_unix; s; s = s->unext)
        if (s->namelen == len && !s->bound_vn && !memcmp(s->name.sun_path, a->sun_path, len - 2))
            return s;
    return NULL;
}

/* The path in an address, NUL-terminated (it need not be in the address). */
static int unix_path(const lx_sockaddr_un *a, uint32_t len, char *path)
{
    size_t n = len - 2;
    if (n > LX_UNIX_PATH_MAX)
        n = LX_UNIX_PATH_MAX;
    memcpy(path, a->sun_path, n);
    path[n] = 0;
    return path[0] ? 0 : -LX_EINVAL;
}

/* The socket bound to an address: 0 with *out, or -errno. */
static int unix_lookup(task *T, const lx_sockaddr_un *a, uint32_t len, ksock **out)
{
    if (len < 2 || len > sizeof(lx_sockaddr_un) || a->sun_family != LX_AF_UNIX)
        return -LX_EINVAL;
    if (len == 2)
        return -LX_EINVAL;
    if (abstract_name(a, len)) {
        *out = unix_find_abstract(a, len);
        return *out ? 0 : -LX_ECONNREFUSED;
    }
    char path[LX_UNIX_PATH_MAX + 1];
    int rc = unix_path(a, len, path);
    if (rc)
        return rc;
    vnode *n;
    rc = vfs_lookup(T, LX_AT_FDCWD, path, 1, &n);
    if (rc)
        return rc;
    ksock *found = NULL;
    if ((n->mode & LX_S_IFMT) == LX_S_IFSOCK) {
        rc = T ? k_permission(&T->cred, n, K_MAY_WRITE) : 0;   /* connect needs write permission */
        if (rc) {
            vn_put(n);
            return rc;
        }
        for (ksock *s = g_unix; s && !found; s = s->unext)
            if (s->bound_vn == n)
                found = s;
    }
    vn_put(n);
    *out = found;
    return found ? 0 : -LX_ECONNREFUSED;
}

static long unix_bind(task *T, ksock *s, const lx_sockaddr_un *a, uint32_t len)
{
    if (len < 2 || len > sizeof(lx_sockaddr_un) || a->sun_family != LX_AF_UNIX)
        return -LX_EINVAL;
    if (s->namelen)
        return -LX_EINVAL;
    if (len == 2) {
        /* autobind: an abstract name of five hex digits */
        static unsigned next = 0x10000;
        lx_sockaddr_un n;
        memset(&n, 0, sizeof(n));
        n.sun_family = LX_AF_UNIX;
        do {
            snprintf(n.sun_path + 1, sizeof(n.sun_path) - 1, "%05x", next++ & 0xfffff);
        } while (unix_find_abstract(&n, 8));
        s->name = n;
        s->namelen = 8;
        return 0;
    }
    if (abstract_name(a, len)) {
        if (unix_find_abstract(a, len))
            return -LX_EADDRINUSE;
        memset(&s->name, 0, sizeof(s->name));
        memcpy(&s->name, a, len);
        s->namelen = len;
        return 0;
    }
    char path[LX_UNIX_PATH_MAX + 1];
    int rc = unix_path(a, len, path);
    if (rc)
        return rc;
    vnode *dir, *n = NULL;
    char base[256];
    rc = vfs_lookup_parent(T, LX_AT_FDCWD, path, &dir, base);
    if (rc)
        return rc;
    rc = k_create(T, dir, base, LX_S_IFSOCK | (0777 & ~(T ? T->umask : 022)), NULL, &n);
    vn_put(dir);
    if (rc)
        return rc == -LX_EEXIST ? -LX_EADDRINUSE : rc;
    s->bound_vn = n;
    memset(&s->name, 0, sizeof(s->name));
    s->name.sun_family = LX_AF_UNIX;
    size_t pl = strlen(path);
    memcpy(s->name.sun_path, path, pl);
    s->namelen = (uint32_t)(2 + pl + 1);
    return 0;
}

/* A stream end is done receiving: nothing queued will be followed by more. */
static int unix_eof(const ksock *s)
{
    return (s->shut & SHUT_RD_BIT) || (s->connected && (!s->peer || (s->peer->shut & SHUT_WR_BIT)));
}

static int unix_poll_bits(ksock *s)
{
    int r = 0;
    if (s->listening)
        return s->npending ? LX_POLLIN | LX_POLLRDNORM : 0;
    if (s->rq)
        r |= LX_POLLIN | LX_POLLRDNORM;
    if (is_stream(s)) {
        if (!s->connected)
            return r | LX_POLLOUT | LX_POLLHUP;   /* as Linux: an unconnected stream socket is hung up */
        if (unix_eof(s))
            r |= LX_POLLIN | LX_POLLRDNORM | LX_POLLRDHUP;
        if (!s->peer)
            r |= LX_POLLHUP | LX_POLLOUT;
        else if ((s->shut & SHUT_WR_BIT) || s->peer->rq_bytes < UNIX_MAX)
            r |= LX_POLLOUT | LX_POLLWRNORM;
        if (s->err)
            r |= LX_POLLERR;
    } else {
        if (!s->peer || s->peer->rq_bytes < UNIX_MAX)
            r |= LX_POLLOUT | LX_POLLWRNORM;
        if (s->shut & SHUT_RD_BIT)
            r |= LX_POLLIN | LX_POLLRDHUP;
    }
    return r;
}

static long unix_connect(task *T, kfile *f, ksock *s, const lx_sockaddr_un *a, uint32_t len)
{
    if (len >= 2 && a->sun_family == LX_AF_UNSPEC && s->type == LX_SOCK_DGRAM) {
        s->peer = NULL;   /* dissolves the association */
        return 0;
    }
    ksock *target;
    int rc = unix_lookup(T, a, len, &target);
    if (rc)
        return rc;
    if (target->type != s->type)
        return -LX_EPROTOTYPE;
    if (s->type == LX_SOCK_DGRAM) {
        s->peer = target;
        return 0;
    }
    if (s->connected)
        return -LX_EISCONN;
    if (s->listening || !target->listening)
        return -LX_ECONNREFUSED;
    if (target->npending >= UNIX_BACKLOG_MAX)
        return (f->flags & LX_O_NONBLOCK) ? -LX_EAGAIN : -LX_ECONNREFUSED;
    ksock *e = unix_new(s->type);   /* the server's end, until accept takes it */
    if (!e)
        return -LX_ENOMEM;
    ksock **np = realloc(target->pending, sizeof(*np) * (size_t)(target->npending + 1));
    if (!np) {
        e->connected = 1;
        return -LX_ENOMEM;
    }
    target->pending = np;
    target->pending[target->npending++] = e;
    e->name = target->name;
    e->namelen = target->namelen;
    e->peer = s;
    e->connected = 1;
    e->peercred = my_cred();
    e->passcred = target->passcred;
    s->peer = e;
    s->connected = 1;
    s->peercred = target->peercred;
    k_poll_wake();
    return 0;
}

static long unix_listen(ksock *s, int backlog)
{
    if (!is_stream(s))
        return -LX_EOPNOTSUPP;
    if (s->connected)
        return -LX_EINVAL;
    if (!s->namelen) {
        lx_sockaddr_un a = {LX_AF_UNIX, {0}};
        unix_bind(NULL, s, &a, 2);
    }
    s->listening = 1;
    s->backlog = backlog;
    s->peercred = my_cred();
    return 0;
}

/* Queues a message for dst. */
static long unix_queue(ksock *from, ksock *dst, const void *buf, size_t len, kfile **fds, int nfds)
{
    umsg *m = malloc(sizeof(*m) + (len ? len : 1));
    if (!m)
        return -LX_ENOMEM;
    memset(m, 0, sizeof(*m));
    if (len)
        memcpy(m->data, buf, len);
    m->len = len;
    m->cred = my_cred();
    m->fromlen = unix_name(from, &m->from);
    if (nfds) {
        m->fds = malloc(sizeof(kfile *) * (size_t)nfds);
        if (!m->fds) {
            free(m);
            return -LX_ENOMEM;
        }
        memcpy(m->fds, fds, sizeof(kfile *) * (size_t)nfds);
        m->nfds = nfds;
    }
    if (dst->rq_tail)
        dst->rq_tail->next = m;
    else
        dst->rq = m;
    dst->rq_tail = m;
    dst->rq_bytes += len;
    k_poll_wake();
    return (long)len;
}

/* fds: references the message takes over when it is queued (the caller
 * drops them otherwise). */
static long unix_send(task *T, kfile *f, ksock *s, const void *buf, size_t len, int flags,
                      const lx_sockaddr_un *to, uint32_t tolen, kfile **fds, int nfds, int *taken)
{
    *taken = 0;
    ksock *dst;
    int nb = nonblocking(f, flags);
    uint64_t deadline = deadline_of(s->sndtimeo);
    for (;;) {
        if (s->type == LX_SOCK_DGRAM) {
            if (to && tolen) {
                int rc = unix_lookup(T, to, tolen, &dst);
                if (rc)
                    return rc;
            } else if (s->peer) {
                dst = s->peer;
            } else {
                return -LX_ENOTCONN;
            }
            if (dst->type != LX_SOCK_DGRAM)
                return -LX_EPROTOTYPE;
            if (s->shut & SHUT_WR_BIT)
                return -LX_EPIPE;
            if (dst->peer && dst->peer != s)
                return -LX_EPERM;   /* a connected dst takes datagrams from its peer only */
        } else {
            if (!s->connected)
                return -LX_ENOTCONN;
            if ((s->shut & SHUT_WR_BIT) || !s->peer || (s->peer->shut & SHUT_RD_BIT))
                return -LX_EPIPE;
            dst = s->peer;
            if (!len && !nfds && s->type == LX_SOCK_STREAM)
                return 0;
        }
        if (dst->rq_bytes == 0 || dst->rq_bytes + len <= UNIX_MAX)
            break;
        if (nb)
            return -LX_EAGAIN;
        int w = sock_sleep(s, LX_POLLOUT, deadline);
        if (w)
            return w;
    }
    long r = unix_queue(s, dst, buf, len, fds, nfds);
    if (r >= 0)
        *taken = 1;
    return r;
}

typedef struct {
    lx_sockaddr_un from;
    uint32_t fromlen;
    kfile **fds;
    int nfds;
    lx_ucred cred;
    int have_cred;
    int msgflags;
    int aux;                /* ICMP: the TTL (-1: none); netlink: the multicast group (0: none) */
} urecv;

static long unix_recv(kfile *f, ksock *s, void *buf, size_t len, int flags, urecv *out)
{
    int nb = nonblocking(f, flags);
    int peek = flags & LX_MSG_PEEK;
    uint64_t deadline = deadline_of(s->rcvtimeo);
    memset(out, 0, sizeof(*out));
    size_t done = 0;
    for (;;) {
        if (s->listening)
            return -LX_EINVAL;
        if (s->rq)
            break;
        if (done)
            return (long)done;
        if (is_stream(s)) {
            if (!s->connected)
                return s->type == LX_SOCK_STREAM ? -LX_EINVAL : -LX_ENOTCONN;
            if (s->err) {
                int e = s->err;
                s->err = 0;
                return -e;
            }
            if (unix_eof(s))
                return 0;
        } else if (s->shut & SHUT_RD_BIT) {
            return 0;
        }
        if (nb)
            return -LX_EAGAIN;
        int w = sock_sleep(s, LX_POLLIN, deadline);
        if (w)
            return w;
    }
    if (s->type != LX_SOCK_STREAM) {
        /* One message, the rest of it dropped. */
        umsg *m = s->rq;
        size_t n = m->len < len ? m->len : len;
        memcpy(buf, m->data, n);
        if (m->len > len)
            out->msgflags |= LX_MSG_TRUNC;
        out->from = m->from;
        out->fromlen = m->fromlen;
        out->cred = m->cred;
        out->have_cred = 1;
        out->aux = m->aux;
        long r = (flags & LX_MSG_TRUNC) ? (long)m->len : (long)n;
        if (!peek) {
            out->fds = m->fds;
            out->nfds = m->nfds;
            m->fds = NULL;
            m->nfds = 0;
            s->rq = m->next;
            if (!s->rq)
                s->rq_tail = NULL;
            s->rq_bytes -= m->len;
            umsg_free(m);
            k_poll_wake();
        }
        return r;
    }
    /* A stream: across messages, but not past one that carries descriptors
     * once something has been read, nor beyond the first one's. */
    umsg *m = s->rq;
    int first = 1;
    while (m && done < len) {
        if (!first && m->nfds)
            break;
        size_t avail = m->len - m->off;
        size_t n = avail < len - done ? avail : len - done;
        memcpy((uint8_t *)buf + done, m->data + m->off, n);
        done += n;
        if (first) {
            out->from = m->from;
            out->fromlen = m->fromlen;
            out->cred = m->cred;
            out->have_cred = 1;
            if (!peek && m->nfds) {
                out->fds = m->fds;
                out->nfds = m->nfds;
                m->fds = NULL;
                m->nfds = 0;
            }
        }
        first = 0;
        if (peek) {
            m = m->next;
            continue;
        }
        m->off += n;
        s->rq_bytes -= n;
        if (m->off < m->len)
            break;
        s->rq = m->next;
        if (!s->rq)
            s->rq_tail = NULL;
        umsg_free(m);
        m = s->rq;
        if (out->nfds)
            break;
    }
    if (!peek)
        k_poll_wake();
    if ((flags & LX_MSG_WAITALL) && !peek && done < len && !unix_eof(s) && !out->nfds) {
        /* Wait for the rest. */
        urecv more;
        long r = unix_recv(f, s, (uint8_t *)buf + done, len - done, flags, &more);
        if (r > 0)
            done += (size_t)r;
        free(more.fds);   /* none: the loop above stops at descriptors */
    }
    return (long)done;
}

static void unix_close(ksock *s)
{
    for (ksock **p = &g_unix; *p; p = &(*p)->unext)
        if (*p == s) {
            *p = s->unext;
            break;
        }
    /* Connections nobody accepted: their clients see a reset. */
    for (int i = 0; i < s->npending; i++) {
        ksock *e = s->pending[i];
        if (e->peer) {
            e->peer->peer = NULL;
            e->peer->err = LX_ECONNRESET;
        }
        rq_clear(e);
        for (ksock **p = &g_unix; *p; p = &(*p)->unext)
            if (*p == e) {
                *p = e->unext;
                break;
            }
        free(e);
    }
    free(s->pending);
    if (is_stream(s) && s->peer && s->peer->peer == s)
        s->peer->peer = NULL;
    /* Datagram sockets connected to this one: their target is gone. */
    for (ksock *o = g_unix; o; o = o->unext)
        if (o->peer == s)
            o->peer = NULL;
    rq_clear(s);
    vn_put(s->bound_vn);
    k_poll_wake();
}

/* ---- ICMP echo sockets ------------------------------------------------------- */

#define ICMP_QUEUE_MAX (256u << 10)   /* replies kept for one socket before more are dropped */

/* The platform's raw ICMP socket carries both kinds. A platform that
 * refuses one (bsd:u may keep raw sockets to system programs) has no ICMP
 * for Linux programs at all, whoever asks: every ICMP socket then fails
 * with EPROTONOSUPPORT, which ping prints as "Protocol not supported"
 * (EPERM would read as a missing privilege, which root cannot fix), and
 * the log says once what the platform answered. Running out of sockets or
 * memory is not a refusal: that errno passes through. */
static int icmp_carrier(void)
{
    static int said;
    int h = hsock_socket(LX_AF_INET, LX_SOCK_RAW, LX_IPPROTO_ICMP);
    if (h >= 0 || h == -LX_EMFILE || h == -LX_ENFILE || h == -LX_ENOBUFS || h == -LX_ENOMEM)
        return h;
    if (!said) {
        said = 1;
        klog("net: the platform refuses raw ICMP sockets (errno %d), so ping and other ICMP programs cannot work "
             "here: their sockets fail with EPROTONOSUPPORT", -h);
    }
    return -LX_EPROTONOSUPPORT;
}

static long icmp_new(int family, int type, int proto, int emu6, ksock **out)
{
    if (type != LX_SOCK_DGRAM && type != LX_SOCK_RAW)
        return -LX_EPROTONOSUPPORT;
    if (type == LX_SOCK_RAW && emu6)
        return -LX_EPROTONOSUPPORT;   /* raw ICMPv6 needs IPv6 */
    /* The carrier first: where the platform has no ICMP, that is the answer
     * for every user (ping then says what is missing, not "be root"). */
    int h = icmp_carrier();
    if (h < 0)
        return h;
    if (type == LX_SOCK_RAW) {
        task *t = k_task();
        if (t && t->cred.euid != 0) {
            hsock_close(h);
            return -LX_EPERM;   /* CAP_NET_RAW is root's */
        }
    }
    ksock *s = sock_new(family, type, proto);
    if (!s) {
        hsock_close(h);
        return -LX_ENOMEM;
    }
    s->h = h;
    s->emu6 = emu6;
    s->icmp = type == LX_SOCK_RAW ? ICMP_RAW : ICMP_DGRAM;
    s->wnext = g_watch;
    g_watch = s;
    *out = s;
    return 0;
}

/* The Internet checksum (RFC 1071) of p, added to sum. */
static uint16_t icmp_csum(const uint8_t *p, size_t n, uint32_t sum)
{
    for (size_t i = 0; i + 1 < n; i += 2)
        sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1)
        sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return (uint16_t)~sum;
}

static void icmp_set_csum(uint8_t *p, size_t n, uint32_t sum)
{
    p[2] = p[3] = 0;
    uint16_t c = icmp_csum(p, n, sum);
    p[2] = (uint8_t)(c >> 8);
    p[3] = (uint8_t)c;
}

/* ICMPv6's checksum covers a pseudo-header: ::1 to ::1 here (tier 1 has no
 * other IPv6 address), the length and the next header (58). */
static uint32_t icmp6_pseudo(size_t len)
{
    return 1 + 1 + (uint32_t)(len >> 16) + (uint32_t)(len & 0xffff) + LX_IPPROTO_ICMPV6;
}

static int icmp_id_used(uint16_t id, const ksock *except)
{
    for (ksock *o = g_watch; o; o = o->wnext)
        if (o != except && o->icmp == ICMP_DGRAM && o->icmp_bound && o->icmp_id == id)
            return 1;
    return 0;
}

/* A ping socket's identifier, as Linux's "port": one no other has. */
static void icmp_autobind(ksock *s)
{
    static uint16_t rover;
    if (!rover)
        rover = (uint16_t)(k_now_ns() >> 10);
    uint16_t id;
    do {
        id = __builtin_bswap16(++rover ? rover : ++rover);
    } while (icmp_id_used(id, s));
    s->icmp_id = id;
    s->icmp_bound = 1;
}

/* An address this host has (the bind rule): any, the loopback, or the
 * model's. */
static int icmp_local(uint32_t a)
{
    if (!a || is_lo4(a))
        return 1;
    const netif_state *st = netif_now();
    for (int i = 0; i < st->naddr; i++)
        if (st->addr[i].family == LX_AF_INET && !memcmp(st->addr[i].addr, &a, 4))
            return 1;
    return 0;
}

/* The IPv4 address an ICMP socket's sockaddr names: 0 and *a, 1 for
 * AF_UNSPEC, or -errno. Tier 1's ICMPv6 reaches ::1 (and :: means it) only. */
static int icmp_addr(const ksock *s, const lx_sockaddr_storage *in, uint32_t len, uint32_t *a, uint16_t *port)
{
    if (len >= 2 && in->ss_family == LX_AF_UNSPEC)
        return 1;
    if (s->family == LX_AF_INET6) {
        lx_sockaddr_in a4;
        int kind;
        int rc = a6_to_4(in, len, &a4, &kind);
        if (rc)
            return rc < 0 ? rc : 1;
        if (kind != A6_LOOP && kind != A6_ANY)
            return -LX_ENETUNREACH;
        *a = kind == A6_LOOP ? a4.sin_addr : 0;
        *port = a4.sin_port;
        return 0;
    }
    lx_sockaddr_in sin;
    if (len < sizeof(sin))
        return -LX_EINVAL;
    memcpy(&sin, in, sizeof(sin));
    if (sin.sin_family != LX_AF_INET)
        return -LX_EAFNOSUPPORT;
    *a = sin.sin_addr;
    *port = sin.sin_port;
    return 0;
}

static long icmp_bind(ksock *s, const lx_sockaddr_storage *in, uint32_t len)
{
    uint32_t a = 0;
    uint16_t id = 0;
    int rc = icmp_addr(s, in, len, &a, &id);
    if (rc)
        return rc < 0 ? (rc == -LX_ENETUNREACH ? -LX_EADDRNOTAVAIL : rc) : -LX_EAFNOSUPPORT;
    if (!icmp_local(a))
        return -LX_EADDRNOTAVAIL;
    if (s->icmp_bound)
        return -LX_EINVAL;
    if (s->icmp == ICMP_DGRAM) {
        if (id && icmp_id_used(id, s))
            return -LX_EADDRINUSE;
        if (id)
            s->icmp_id = id;
        else
            icmp_autobind(s);
    }
    s->icmp_addr = a;
    s->icmp_bound = 1;
    return 0;
}

static long icmp_connect(ksock *s, const lx_sockaddr_storage *in, uint32_t len)
{
    uint32_t a = 0;
    uint16_t port = 0;
    int rc = icmp_addr(s, in, len, &a, &port);
    if (rc == 1) {
        s->icmp_connected = 0;   /* AF_UNSPEC: dissolves it */
        return 0;
    }
    if (rc)
        return rc;
    s->icmp_peer = a ? a : 0x0100007f;   /* (Linux: connecting to "any" means the loopback) */
    s->icmp_connected = 1;
    s->loopback = is_lo4(s->icmp_peer);
    return 0;
}

static uint32_t icmp_name(const ksock *s, int peer, lx_sockaddr_storage *out)
{
    uint32_t a = peer ? s->icmp_peer : s->icmp_addr;
    uint16_t port = peer || s->icmp != ICMP_DGRAM ? 0 : s->icmp_id;
    memset(out, 0, sizeof(*out));
    if (s->family == LX_AF_INET6) {
        lx_sockaddr_in6 b;
        memset(&b, 0, sizeof(b));
        b.sin6_family = LX_AF_INET6;
        b.sin6_port = port;
        if (a)
            b.sin6_addr[15] = 1;   /* (::1 is the only address tier 1 has) */
        memcpy(out, &b, sizeof(b));
        return sizeof(b);
    }
    lx_sockaddr_in b = {LX_AF_INET, port, a, {0}};
    memcpy(out, &b, sizeof(b));
    return sizeof(b);
}

/* What the carrier received (an IPv4 datagram, header first) that s wants
 * goes to its queue: for a ping socket, the echo replies with its
 * identifier, as ICMP without the IP header (ICMPv6 for tier 1's ICMPv6
 * sockets); for a raw socket, every ICMP message ICMP_FILTER lets through,
 * with its IP header. The header is made again from what is sure in it
 * (the platform may give the lengths in its own byte order, as BSD's raw
 * sockets did), so readers see Linux's. */
static void icmp_take(ksock *s, uint8_t *b, size_t n)
{
    if (n < 28 || (b[0] >> 4) != 4)
        return;
    size_t ihl = (size_t)(b[0] & 0x0f) * 4;
    if (ihl < 20 || ihl + 8 > n || b[9] != LX_IPPROTO_ICMP)
        return;
    uint8_t *ic = b + ihl;
    size_t il = n - ihl;
    uint32_t src;
    memcpy(&src, b + 12, 4);
    const uint8_t *data = b;
    size_t dlen = n;
    if (s->icmp == ICMP_DGRAM) {
        if (ic[0] != 0 || ic[1] != 0 || memcmp(ic + 4, &s->icmp_id, 2))
            return;   /* not an echo reply to this socket */
        if (s->family == LX_AF_INET6) {
            ic[0] = 129;   /* ICMPV6_ECHO_REPLY */
            icmp_set_csum(ic, il, icmp6_pseudo(il));
        }
        data = ic;
        dlen = il;
    } else {
        if (ic[0] < 32 && (s->icmp_filter & (1u << ic[0])))
            return;
        b[2] = (uint8_t)(n >> 8);
        b[3] = (uint8_t)n;
        b[6] = b[7] = 0;
        b[10] = b[11] = 0;
        uint16_t c = icmp_csum(b, ihl, 0);
        b[10] = (uint8_t)(c >> 8);
        b[11] = (uint8_t)c;
    }
    if (s->rq_bytes + dlen > ICMP_QUEUE_MAX)
        return;   /* as a full receive buffer: dropped */
    umsg *m = malloc(sizeof(*m) + dlen);
    if (!m)
        return;
    memset(m, 0, sizeof(*m));
    memcpy(m->data, data, dlen);
    m->len = dlen;
    m->aux = b[8];
    lx_sockaddr_storage from;
    ksock tmp = *s;
    tmp.icmp_peer = src;
    m->fromlen = icmp_name(&tmp, 1, &from);
    memcpy(&m->from, &from, m->fromlen);
    if (s->rq_tail)
        s->rq_tail->next = m;
    else
        s->rq = m;
    s->rq_tail = m;
    s->rq_bytes += dlen;
    netif_count(is_lo4(src), 0, dlen);
}

/* Reads what waits on the carrier, keeping what s wants. */
static void icmp_drain(ksock *s)
{
    if (s->h < 0)
        return;
    uint8_t *b = malloc(65536);
    if (!b)
        return;
    for (int i = 0; i < 64; i++) {
        long r = hsock_recvfrom(s->h, b, 65536, 0, NULL, NULL);
        if (r <= 0)
            break;
        icmp_take(s, b, (size_t)r);
    }
    free(b);
}

static long icmp_send(kfile *f, ksock *s, const void *buf, size_t len, int flags, const lx_sockaddr_storage *to,
                      uint32_t tolen)
{
    uint32_t dst = 0;
    uint16_t port = 0;
    if (to && tolen) {
        int rc = icmp_addr(s, to, tolen, &dst, &port);
        if (rc)
            return rc < 0 ? rc : -LX_EAFNOSUPPORT;
        if (!dst)
            dst = 0x0100007f;
    } else if (s->icmp_connected) {
        dst = s->icmp_peer;
    } else {
        return -LX_EDESTADDRREQ;
    }
    if (len < 8)
        return -LX_EINVAL;
    if (len > 65507)
        return -LX_EMSGSIZE;
    uint8_t *pkt = malloc(len);
    if (!pkt)
        return -LX_ENOMEM;
    memcpy(pkt, buf, len);
    if (s->icmp == ICMP_DGRAM) {
        /* Linux's ping sockets send echo requests only, with the socket's
         * identifier and the checksum filled in. */
        if (pkt[0] != (s->family == LX_AF_INET6 ? 128 : 8) || pkt[1]) {
            free(pkt);
            return -LX_EINVAL;
        }
        if (!s->icmp_bound)
            icmp_autobind(s);
        pkt[0] = 8;
        memcpy(pkt + 4, &s->icmp_id, 2);
        icmp_set_csum(pkt, len, 0);
    }
    lx_sockaddr_in sin = {LX_AF_INET, 0, dst, {0}};
    long r = inet_send(f, s, pkt, len, flags, &sin, sizeof(sin));
    free(pkt);
    return r;
}

static long icmp_recv(kfile *f, ksock *s, void *buf, size_t len, int flags, lx_sockaddr_storage *a, uint32_t *alen,
                      int *ttl)
{
    /* The error queue is always empty (the carrier reports no ICMP errors,
     * IP_RECVERR only being accepted), and Linux says EAGAIN then. A reply
     * handed out here instead would be lost, read as an error report: ping
     * aborts on one that carries no IP_RECVERR message. */
    if (flags & LX_MSG_ERRQUEUE)
        return -LX_EAGAIN;
    int nb = nonblocking(f, flags);
    uint64_t deadline = deadline_of(s->rcvtimeo);
    for (;;) {
        if (!s->rq)
            icmp_drain(s);
        if (s->rq)
            break;
        if (s->shut & SHUT_RD_BIT)
            return 0;
        if (nb)
            return -LX_EAGAIN;
        int w = sock_sleep(s, LX_POLLIN, deadline);
        if (w)
            return w;
    }
    umsg *m = s->rq;
    size_t n = m->len < len ? m->len : len;
    memcpy(buf, m->data, n);
    if (a && alen) {
        memcpy(a, &m->from, m->fromlen);
        *alen = m->fromlen;
    }
    *ttl = m->aux;
    long r = (flags & LX_MSG_TRUNC) ? (long)m->len : (long)n;
    if (!(flags & LX_MSG_PEEK)) {
        s->rq = m->next;
        if (!s->rq)
            s->rq_tail = NULL;
        s->rq_bytes -= m->len;
        umsg_free(m);
    }
    return r;
}

/* ICMP sockets' options: the ones the carrier takes go to it, the ones
 * about what Linux's ping sockets report are kept here, and the rest that
 * only tune are accepted. */
static long icmp_setsockopt(ksock *s, int level, int name, const void *val, uint32_t len, int ival)
{
    switch (level) {
    case LX_SOL_SOCKET:
        if (name == LX_SO_BROADCAST || name == LX_SO_SNDBUF || name == LX_SO_RCVBUF) {
            long r = hsock_setsockopt(s->h, level, name, val, len);
            return name == LX_SO_BROADCAST ? r : 0;
        }
        return 0;   /* SO_TIMESTAMP and the like: ping takes the time itself without them */
    case LX_IPPROTO_IP:
        if (name == LX_IP_RECVTTL) {
            s->recvttl = ival != 0;
            return 0;
        }
        if (name == LX_IP_TTL || name == LX_IP_TOS || name == LX_IP_MULTICAST_TTL || name == LX_IP_MULTICAST_IF ||
            name == LX_IP_MULTICAST_LOOP)
            return hsock_setsockopt(s->h, level, name, val, len);
        if (name == LX_IP_HDRINCL)
            return -LX_ENOPROTOOPT;   /* (the platform builds the header) */
        return 0;   /* IP_RECVERR, IP_RETOPTS, IP_MTU_DISCOVER, IP_PKTINFO... */
    case LX_IPPROTO_IPV6:
        if (name == LX_IPV6_RECVHOPLIMIT) {
            s->recvttl = ival != 0;
            return 0;
        }
        if (name == LX_IPV6_UNICAST_HOPS || name == LX_IPV6_MULTICAST_HOPS)
            return ival == -1 ? 0 : hsock_setsockopt(s->h, LX_IPPROTO_IP, LX_IP_TTL, val, len);
        return 0;
    case LX_SOL_RAW:
        if (name == LX_ICMP_FILTER && s->icmp == ICMP_RAW && len >= 4) {
            memcpy(&s->icmp_filter, val, 4);
            return 0;
        }
        return -LX_ENOPROTOOPT;
    case LX_IPPROTO_ICMPV6:
        return 0;   /* ICMP6_FILTER */
    }
    return -LX_ENOPROTOOPT;
}

/* ---- AF_NETLINK ------------------------------------------------------------- */

#define NL_RCVBUF 212992    /* Linux's default receive buffer: the events a socket may hold */
#define SOL_NETLINK 270
#define NETLINK_SOCK_DIAG 4
enum {
    NETLINK_ADD_MEMBERSHIP = 1, NETLINK_DROP_MEMBERSHIP = 2, NETLINK_PKTINFO = 3, NETLINK_NO_ENOBUFS = 5,
    NETLINK_LIST_MEMBERSHIPS = 9, NETLINK_GET_STRICT_CHK = 12,
};

typedef struct {
    uint16_t nl_family, nl_pad;
    uint32_t nl_pid, nl_groups;
} lx_sockaddr_nl;

static ksock *nl_new(int type, int proto)
{
    ksock *s = sock_new(LX_AF_NETLINK, type, proto);
    if (!s)
        return NULL;
    s->nnext = g_netlink;
    g_netlink = s;
    return s;
}

/* The groups changed: the model is watched while some socket listens. */
static void nl_set_groups(ksock *s, uint32_t groups)
{
    if (!s->nl_groups != !groups)
        netif_watch(groups ? 1 : -1);
    s->nl_groups = groups;
}

static int nl_pid_used(uint32_t pid, ksock *except)
{
    for (ksock *o = g_netlink; o; o = o->nnext)
        if (o != except && o->nl_bound && o->nl_pid == pid)
            return 1;
    return 0;
}

/* Linux's rule: the process's pid for its first socket, then -4096, -4097... */
static void nl_autobind(task *T, ksock *s)
{
    if (s->nl_bound)
        return;
    uint32_t pid = T ? (uint32_t)T->pid : 1;
    static uint32_t rover = (uint32_t)-4096;
    while (nl_pid_used(pid, s))
        pid = rover--;
    s->nl_pid = pid;
    s->nl_bound = 1;
}

static long nl_bind(task *T, ksock *s, const void *addr, uint32_t len)
{
    lx_sockaddr_nl a;
    if (len < sizeof(a))
        return -LX_EINVAL;
    memcpy(&a, addr, sizeof(a));
    if (a.nl_family != LX_AF_NETLINK)
        return -LX_EINVAL;
    if (a.nl_pid) {
        if (s->nl_bound && s->nl_pid != a.nl_pid)
            return -LX_EINVAL;
        if (nl_pid_used(a.nl_pid, s))
            return -LX_EADDRINUSE;
        s->nl_pid = a.nl_pid;
        s->nl_bound = 1;
    } else {
        nl_autobind(T, s);
    }
    nl_set_groups(s, a.nl_groups);
    return 0;
}

static uint32_t nl_name(const ksock *s, int peer, lx_sockaddr_nl *out)
{
    memset(out, 0, sizeof(*out));
    out->nl_family = LX_AF_NETLINK;
    if (!peer) {
        out->nl_pid = s->nl_pid;
        out->nl_groups = s->nl_groups;
    }
    return sizeof(*out);
}

/* A datagram from the kernel (port id 0) for s; group: a multicast's. */
static void nl_queue(ksock *s, const void *buf, size_t len, int group)
{
    umsg *m = malloc(sizeof(*m) + len);
    if (!m)
        return;
    memset(m, 0, sizeof(*m));
    memcpy(m->data, buf, len);
    m->len = len;
    m->aux = group;
    lx_sockaddr_nl from = {LX_AF_NETLINK, 0, 0, group ? 1u << (group - 1) : 0};
    memcpy(&m->from, &from, sizeof(from));
    m->fromlen = sizeof(from);
    if (s->rq_tail)
        s->rq_tail->next = m;
    else
        s->rq = m;
    s->rq_tail = m;
    s->rq_bytes += len;
}

static void nl_emit(void *ctx, const void *buf, size_t len) { nl_queue(ctx, buf, len, 0); }

void nl_broadcast(int group, const void *msg, size_t len)
{
    if (group < 1 || group > 32)
        return;
    int woke = 0;
    for (ksock *s = g_netlink; s; s = s->nnext) {
        if (!(s->nl_groups & (1u << (group - 1))))
            continue;
        if (s->rq_bytes + len > NL_RCVBUF) {
            /* As Linux: a listener that falls behind loses events and is
             * told so once (ENOBUFS), and then dumps the state again. */
            if (!s->nl_nobufs)
                s->nl_overrun = 1;
            continue;
        }
        nl_queue(s, msg, len, group);
        woke = 1;
    }
    if (woke)
        k_poll_wake();
}

static long nl_send(task *T, ksock *s, const void *buf, size_t len)
{
    nl_autobind(T, s);
    int rc = s->proto == NETLINK_SOCK_DIAG ? nl_refuse_request(s->nl_pid, -LX_ENOENT, buf, len, nl_emit, s)
                                           : nl_route_request(s->nl_pid, s->nl_strict, buf, len, nl_emit, s);
    k_poll_wake();
    return rc < 0 ? rc : (long)len;
}

static void nl_close(ksock *s)
{
    for (ksock **p = &g_netlink; *p; p = &(*p)->nnext)
        if (*p == s) {
            *p = s->nnext;
            break;
        }
    nl_set_groups(s, 0);
    rq_clear(s);
}

static long nl_setsockopt(ksock *s, int level, int name, int ival)
{
    if (level == LX_SOL_SOCKET) {
        if (name == LX_SO_PASSCRED)
            s->passcred = ival != 0;
        return 0;   /* SO_SNDBUF, SO_RCVBUF (and FORCE), SO_PRIORITY...: nothing to change */
    }
    if (level != SOL_NETLINK)
        return -LX_ENOPROTOOPT;
    switch (name) {
    case NETLINK_ADD_MEMBERSHIP:
    case NETLINK_DROP_MEMBERSHIP:
        if (ival < 1 || ival > 32)
            return ival < 1 ? -LX_EINVAL : 0;   /* (groups past 32 exist only for other protocols) */
        nl_set_groups(s, name == NETLINK_ADD_MEMBERSHIP ? s->nl_groups | 1u << (ival - 1)
                                                        : s->nl_groups & ~(1u << (ival - 1)));
        return 0;
    case NETLINK_PKTINFO: s->nl_pktinfo = ival != 0; return 0;
    case NETLINK_NO_ENOBUFS: s->nl_nobufs = ival != 0; return 0;
    case NETLINK_GET_STRICT_CHK: s->nl_strict = ival != 0; return 0;
    }
    return 0;   /* LISTEN_ALL_NSID, CAP_ACK, EXT_ACK: accepted */
}

/* ---- the file ------------------------------------------------------------ */

static long sock_read(kfile *f, void *buf, size_t len)
{
    ksock *s = f->priv;
    if (s->icmp) {
        int ttl;
        return icmp_recv(f, s, buf, len, 0, NULL, NULL, &ttl);
    }
    if (s->family != LX_AF_UNIX && s->family != LX_AF_NETLINK)
        return inet_recv(f, s, buf, len, 0, NULL, NULL);
    if (s->nl_overrun) {
        s->nl_overrun = 0;
        return -LX_ENOBUFS;
    }
    urecv u;
    long r = unix_recv(f, s, buf, len, 0, &u);
    for (int i = 0; i < u.nfds; i++)   /* read() takes no descriptors */
        kfile_put(u.fds[i]);
    free(u.fds);
    return r;
}

static long sock_write(kfile *f, const void *buf, size_t len)
{
    ksock *s = f->priv;
    if (s->family == LX_AF_NETLINK)
        return nl_send(k_task(), s, buf, len);
    if (s->icmp)
        return icmp_send(f, s, buf, len, 0, NULL, 0);
    if (s->family != LX_AF_UNIX)
        return inet_send(f, s, buf, len, 0, NULL, 0);
    int taken;
    return unix_send(k_task(), f, s, buf, len, 0, NULL, 0, NULL, 0, &taken);
}

static int sock_poll(kfile *f)
{
    ksock *s = f->priv;
    if (s->family == LX_AF_NETLINK)
        return LX_POLLOUT | LX_POLLWRNORM | (s->rq || s->nl_overrun ? LX_POLLIN | LX_POLLRDNORM : 0);
    if (s->icmp) {
        if (!s->rq)
            icmp_drain(s);
        return LX_POLLOUT | LX_POLLWRNORM | (s->rq ? LX_POLLIN | LX_POLLRDNORM : 0);
    }
    if (s->virt6)
        return s->listening ? 0 : LX_POLLOUT | LX_POLLWRNORM;
    if (s->family != LX_AF_UNIX)
        return hsock_poll(s->h);
    return unix_poll_bits(s);
}

static void sock_poll_arm(kfile *f, int events)
{
    ksock *s = f->priv;
    if (s->h >= 0)
        watch(s, events);
}

static long sock_ioctl(kfile *f, unsigned long req, uint64_t arg)
{
    ksock *s = f->priv;
    long nr = netif_ioctl(req, arg);   /* interface ioctls: any socket, as Linux's sock_ioctl */
    if (nr != -LX_ENOTTY)
        return nr;
    switch (req) {
    case LX_FIONREAD: {
        int n;
        if (s->icmp) {
            if (!s->rq)
                icmp_drain(s);
            n = s->rq ? (int)s->rq->len : 0;
        } else if (s->family != LX_AF_UNIX && s->family != LX_AF_NETLINK) {
            n = hsock_nread(s->h);
            if (n < 0)
                return n;
        } else if (s->listening) {
            return -LX_EINVAL;
        } else if (s->type == LX_SOCK_STREAM) {
            n = (int)(s->rq_bytes > 0x7fffffff ? 0x7fffffff : s->rq_bytes);
        } else {
            n = s->rq ? (int)s->rq->len : 0;
        }
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    case LX_TIOCOUTQ: {
        int n = 0;
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    case LX_SIOCATMARK: {
        int n = 0;
        return copy_to_user(arg, &n, 4) ? -LX_EFAULT : 0;
    }
    }
    return -LX_ENOTTY;
}

static void sock_close(kfile *f)
{
    ksock *s = f->priv;
    if (s->family == LX_AF_UNIX) {
        unix_close(s);
    } else if (s->family == LX_AF_NETLINK) {
        nl_close(s);
    } else {
        unwatch(s);
        if (s->h >= 0)
            hsock_close(s->h);
        rq_clear(s);   /* (ICMP's replies) */
    }
    free(s);
}

static const fops sock_fops = {
    .read = sock_read,
    .write = sock_write,
    .ioctl = sock_ioctl,
    .poll = sock_poll,
    .close = sock_close,
    .poll_arm = sock_poll_arm,
};

/* ---- the system calls ------------------------------------------------------ */

#define GET_SOCK(f, s, fd)              \
    kfile *f = fd_get(T, (fd));         \
    if (!f)                             \
        return -LX_EBADF;               \
    ksock *s = sock_of(f);              \
    if (!s) {                           \
        kfile_put(f);                   \
        return -LX_ENOTSOCK;            \
    }

long sys_socket(task *T, int family, int type, int proto)
{
    int flags = type & ~LX_SOCK_TYPE_MASK;
    type &= LX_SOCK_TYPE_MASK;
    if (flags & ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC))
        return -LX_EINVAL;
    ksock *s = NULL;
    switch (family) {
    case LX_AF_UNIX:
        if (type != LX_SOCK_STREAM && type != LX_SOCK_DGRAM && type != LX_SOCK_SEQPACKET)
            return -LX_ESOCKTNOSUPPORT;
        if (proto != 0 && proto != LX_AF_UNIX)
            return -LX_EPROTONOSUPPORT;
        s = unix_new(type);
        if (!s)
            return -LX_ENOMEM;
        break;
    case LX_AF_INET:
    case LX_AF_INET6: {
        long r = inet_new(family, type, proto, &s);
        if (r)
            return r;
        break;
    }
    case LX_AF_NETLINK:
        if (type != LX_SOCK_RAW && type != LX_SOCK_DGRAM)
            return -LX_ESOCKTNOSUPPORT;
        /* NETLINK_ROUTE, and NETLINK_SOCK_DIAG as a kernel without its
         * modules has it (every request: ENOENT), on which ss reads
         * /proc/net instead, quietly. The rest stay "not in this kernel":
         * libaudit sees a kernel without audit, and libudev's monitor fails
         * as it did before. */
        if (proto != 0 && proto != NETLINK_SOCK_DIAG)
            return -LX_EPROTONOSUPPORT;
        s = nl_new(type, proto);
        if (!s)
            return -LX_ENOMEM;
        break;
    default:
        return -LX_EAFNOSUPPORT;
    }
    return sock_install(T, s, flags);
}

long sys_socketpair(task *T, int family, int type, int proto, uint64_t usv)
{
    int flags = type & ~LX_SOCK_TYPE_MASK;
    type &= LX_SOCK_TYPE_MASK;
    if (flags & ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC))
        return -LX_EINVAL;
    if (family != LX_AF_UNIX)
        return family == LX_AF_INET || family == LX_AF_INET6 ? -LX_EOPNOTSUPP : -LX_EAFNOSUPPORT;
    if (type != LX_SOCK_STREAM && type != LX_SOCK_DGRAM && type != LX_SOCK_SEQPACKET)
        return -LX_ESOCKTNOSUPPORT;
    if (proto != 0 && proto != LX_AF_UNIX)
        return -LX_EPROTONOSUPPORT;
    ksock *a = unix_new(type), *b = unix_new(type);
    if (!a || !b) {
        if (a)
            unix_close(a), free(a);
        if (b)
            unix_close(b), free(b);
        return -LX_ENOMEM;
    }
    a->peer = b;
    b->peer = a;
    a->connected = b->connected = 1;
    a->peercred = b->peercred = my_cred();
    long fa = sock_install(T, a, flags);
    if (fa < 0) {
        unix_close(b);
        free(b);
        return fa;
    }
    long fb = sock_install(T, b, flags);
    if (fb < 0) {
        sys_close(T, (int)fa);
        return fb;
    }
    int sv[2] = {(int)fa, (int)fb};
    if (copy_to_user(usv, sv, sizeof(sv))) {
        sys_close(T, (int)fa);
        sys_close(T, (int)fb);
        return -LX_EFAULT;
    }
    return 0;
}

long sys_bind(task *T, int fd, uint64_t uaddr, uint32_t len)
{
    lx_sockaddr_storage a;
    int rc = get_addr(uaddr, len, &a);
    if (rc)
        return rc;
    GET_SOCK(f, s, fd);
    long r;
    if (s->family == LX_AF_UNIX)
        r = unix_bind(T, s, (lx_sockaddr_un *)&a, len);
    else if (s->family == LX_AF_NETLINK)
        r = nl_bind(T, s, &a, len);
    else if (s->icmp)
        r = icmp_bind(s, &a, len);
    else if (s->emu6)
        r = emu6_bind(s, &a, len);
    else
        r = hsock_bind(s->h, &a, len);
    kfile_put(f);
    return r;
}

long sys_listen(task *T, int fd, int backlog)
{
    GET_SOCK(f, s, fd);
    long r;
    if (s->family == LX_AF_UNIX) {
        r = unix_listen(s, backlog);
    } else if (s->family == LX_AF_NETLINK || s->icmp) {
        r = -LX_EOPNOTSUPP;
    } else if (s->virt6) {
        r = 0;   /* nothing will ever connect */
        s->listening = 1;
    } else {
        r = hsock_listen(s->h, backlog);
        if (!r)
            s->listening = 1;
    }
    kfile_put(f);
    return r;
}

long sys_accept4(ao_thread *th, int fd, uint64_t uaddr, uint64_t ulen, int flags)
{
    task *T = th->task;
    if (flags & ~(LX_SOCK_NONBLOCK | LX_SOCK_CLOEXEC))
        return -LX_EINVAL;
    GET_SOCK(f, s, fd);
    long r;
    lx_sockaddr_storage a;
    uint32_t alen = sizeof(a);
    ksock *n = NULL;
    uint64_t deadline = deadline_of(s->rcvtimeo);
    if (s->family == LX_AF_UNIX) {
        r = 0;
        for (;;) {
            if (!s->listening) {
                r = -LX_EINVAL;
                break;
            }
            if (s->npending)
                break;
            if (f->flags & LX_O_NONBLOCK) {
                r = -LX_EAGAIN;
                break;
            }
            r = sock_sleep(s, LX_POLLIN, deadline);
            if (r)
                break;
        }
        if (!r) {
            n = s->pending[0];
            memmove(s->pending, s->pending + 1, sizeof(*s->pending) * (size_t)(--s->npending));
            alen = unix_name(n->peer, (lx_sockaddr_un *)&a);
        }
    } else if (s->family == LX_AF_NETLINK || s->icmp) {
        r = -LX_EOPNOTSUPP;
    } else {
        for (;;) {
            /* A virt6 socket has nothing to accept, and is no listener
             * unless listen made it one (Linux: EINVAL then). */
            r = s->virt6 ? (s->listening ? -LX_EAGAIN : -LX_EINVAL) : hsock_accept(s->h, &a, &alen);
            if (r != -LX_EAGAIN)
                break;
            if (f->flags & LX_O_NONBLOCK)
                break;
            long w = sock_sleep(s, LX_POLLIN, deadline);
            if (w) {
                r = w;
                break;
            }
            alen = sizeof(a);
        }
        if (r >= 0) {
            n = sock_new(s->family, s->type, s->proto);
            if (!n) {
                hsock_close((int)r);
                r = -LX_ENOMEM;
            } else {
                n->h = (int)r;
                n->wnext = g_watch;
                g_watch = n;
                n->emu6 = s->emu6;
                n->loop6 = s->loop6;
                n->loopback = addr_is_lo(&a, alen);
                if (s->emu6)
                    alen = a4_to_6(&a, s->loop6, &a);
                r = 0;
            }
        }
    }
    kfile_put(f);
    if (r < 0)
        return r;
    long nfd = sock_install(T, n, flags);
    if (nfd < 0)
        return nfd;
    int rc = put_addr(uaddr, ulen, &a, alen);
    if (rc) {
        sys_close(T, (int)nfd);
        return rc;
    }
    return nfd;
}

long sys_connect(ao_thread *th, int fd, uint64_t uaddr, uint32_t len)
{
    task *T = th->task;
    lx_sockaddr_storage a;
    int rc = get_addr(uaddr, len, &a);
    if (rc)
        return rc;
    GET_SOCK(f, s, fd);
    long r;
    if (s->family == LX_AF_UNIX) {
        r = unix_connect(T, f, s, (lx_sockaddr_un *)&a, len);
    } else if (s->family == LX_AF_NETLINK) {
        /* iproute2 connects to the kernel (port id 0): the only peer there is */
        uint32_t pid = 0;
        if (len >= 8)
            memcpy(&pid, (uint8_t *)&a + 4, 4);
        r = len < 2 ? -LX_EINVAL : a.ss_family == LX_AF_UNSPEC ? 0
          : a.ss_family != LX_AF_NETLINK || len < 12 ? -LX_EINVAL : pid ? -LX_ECONNREFUSED : 0;
        if (!r)
            nl_autobind(T, s);
    } else if (s->icmp) {
        r = icmp_connect(s, &a, len);
    } else if (s->emu6) {
        lx_sockaddr_in a4;
        r = emu6_dest(s, &a, len, &a4);
        if (r == 1)
            r = inet_connect(f, s, &a, len);   /* AF_UNSPEC: dissolve (UDP) */
        else if (!r)
            r = inet_connect(f, s, &a4, sizeof(a4));
        s->loopback = !r && s->loop6;
    } else {
        r = inet_connect(f, s, &a, len);
        s->loopback = addr_is_lo(&a, len);
    }
    kfile_put(f);
    return r;
}

long sys_getsockname(task *T, int fd, uint64_t uaddr, uint64_t ulen, int peer)
{
    GET_SOCK(f, s, fd);
    lx_sockaddr_storage a;
    uint32_t alen = sizeof(a);
    long r = 0;
    if (s->family == LX_AF_UNIX) {
        if (!peer)
            alen = unix_name(s, (lx_sockaddr_un *)&a);
        else if (s->peer)
            alen = unix_name(s->peer, (lx_sockaddr_un *)&a);
        else
            r = -LX_ENOTCONN;
    } else if (s->family == LX_AF_NETLINK) {
        alen = nl_name(s, peer, (lx_sockaddr_nl *)&a);
    } else if (s->icmp) {
        if (peer && !s->icmp_connected)
            r = -LX_ENOTCONN;
        else
            alen = icmp_name(s, peer, &a);
    } else if (s->virt6) {
        if (peer) {
            r = -LX_ENOTCONN;
        } else {
            memset(&a, 0, sizeof(a));
            memcpy(&a, &s->name6, sizeof(s->name6));
            alen = sizeof(lx_sockaddr_in6);
        }
    } else {
        r = hsock_name(s->h, peer, &a, &alen);
        if (!r && s->emu6)
            alen = a4_to_6(&a, s->loop6, &a);
    }
    kfile_put(f);
    if (r)
        return r;
    return put_addr(uaddr, ulen, &a, alen);
}

static void raise_sigpipe(task *T, int flags)
{
    if (!(flags & LX_MSG_NOSIGNAL))
        k_raise(T, LX_SIGPIPE);   /* dropped when ignored: never left pending */
}

/* One send of a kernel or guest buffer, with descriptors to pass. */
static long do_send(task *T, kfile *f, ksock *s, const void *buf, size_t len, int flags, const void *addr,
                    uint32_t alen, kfile **fds, int nfds, int *taken)
{
    long r;
    *taken = 0;
    if (s->family == LX_AF_UNIX)
        r = unix_send(T, f, s, buf, len, flags, alen ? addr : NULL, alen, fds, nfds, taken);
    else if (s->family == LX_AF_NETLINK)
        r = nl_send(T, s, buf, len);
    else if (s->icmp)
        r = icmp_send(f, s, buf, len, flags, alen ? addr : NULL, alen);
    else if (s->emu6 && alen) {
        lx_sockaddr_in a4;
        int rc = emu6_dest(s, addr, alen, &a4);
        r = rc < 0 ? rc : s->virt6 ? -LX_ENETUNREACH
          : inet_send(f, s, buf, len, flags, rc ? addr : (const void *)&a4, rc ? alen : sizeof(a4));
    } else if (s->virt6)
        r = -LX_ENOTCONN;
    else
        r = inet_send(f, s, buf, len, flags, alen ? addr : NULL, alen);
    if (r == -LX_EPIPE)
        raise_sigpipe(T, flags);
    return r;
}

long sys_sendto(ao_thread *th, int fd, uint64_t ubuf, size_t len, int flags, uint64_t uaddr, uint32_t alen)
{
    task *T = th->task;
    lx_sockaddr_storage a;
    if (!uaddr)
        alen = 0;
    int rc = get_addr(uaddr, alen, &a);
    if (rc)
        return rc;
    if (len > 0x7ffff000)
        len = 0x7ffff000;
    if (len && mm_check(T->mm, ubuf, len, 0))
        return -LX_EFAULT;
    GET_SOCK(f, s, fd);
    int taken;
    long r = do_send(T, f, s, (const void *)(uintptr_t)ubuf, len, flags, &a, alen, NULL, 0, &taken);
    kfile_put(f);
    return r;
}

/* One receive into a kernel or guest buffer; the sender's address in a. */
static long do_recv(kfile *f, ksock *s, void *buf, size_t len, int flags, lx_sockaddr_storage *a, uint32_t *alen,
                    urecv *u)
{
    memset(u, 0, sizeof(*u));
    u->aux = -1;
    if (s->icmp)
        return icmp_recv(f, s, buf, len, flags, a, alen, &u->aux);
    if (s->nl_overrun) {
        s->nl_overrun = 0;
        return -LX_ENOBUFS;
    }
    if (s->family != LX_AF_UNIX && s->family != LX_AF_NETLINK) {
        if (s->virt6) {
            /* nothing can arrive: wait as an empty socket does */
            uint64_t deadline = deadline_of(s->rcvtimeo);
            for (;;) {
                if (nonblocking(f, flags))
                    return -LX_EAGAIN;
                int w = sock_sleep(s, LX_POLLIN, deadline);
                if (w)
                    return w;
            }
        }
        long r = inet_recv(f, s, buf, len, flags, a, alen);
        if (r >= 0 && s->emu6 && alen && *alen)
            *alen = a4_to_6(a, s->loop6, a);
        return r;
    }
    long r = unix_recv(f, s, buf, len, flags, u);
    if (r >= 0 && alen) {
        if (s->type == LX_SOCK_DGRAM || s->family == LX_AF_NETLINK) {
            memcpy(a, &u->from, sizeof(u->from));
            *alen = u->fromlen;
        } else {
            *alen = 0;   /* a connected stream gives no address */
        }
    }
    return r;
}

static void drop_fds(urecv *u)
{
    for (int i = 0; i < u->nfds; i++)
        kfile_put(u->fds[i]);
    free(u->fds);
    u->fds = NULL;
    u->nfds = 0;
}

long sys_recvfrom(ao_thread *th, int fd, uint64_t ubuf, size_t len, int flags, uint64_t uaddr, uint64_t ualen)
{
    task *T = th->task;
    if (len > 0x7ffff000)
        len = 0x7ffff000;
    if (len && mm_check(T->mm, ubuf, len, 1))
        return -LX_EFAULT;
    GET_SOCK(f, s, fd);
    lx_sockaddr_storage a;
    uint32_t alen = sizeof(a);
    urecv u;
    long r = do_recv(f, s, (void *)(uintptr_t)ubuf, len, flags, &a, &alen, &u);
    drop_fds(&u);
    kfile_put(f);
    if (r >= 0 && uaddr) {
        int rc = put_addr(uaddr, ualen, &a, alen);
        if (rc)
            return rc;
    }
    return r;
}

/* Options the platform may not know that only tune or report: accepted. */
static int advisory(int level, int name)
{
    switch (level) {
    case LX_SOL_SOCKET:
        return name == LX_SO_PRIORITY || name == LX_SO_TIMESTAMP_OLD || name == LX_SO_MARK ||
               name == LX_SO_SNDBUFFORCE || name == LX_SO_RCVBUFFORCE || name == LX_SO_PASSSEC ||
               name == LX_SO_DEBUG || name == LX_SO_BINDTODEVICE;
    case LX_IPPROTO_IP:
        return name == LX_IP_RECVERR || name == LX_IP_MTU_DISCOVER || name == LX_IP_BIND_ADDRESS_NO_PORT ||
               name == LX_IP_RECVTOS || name == LX_IP_PKTINFO || name == LX_IP_TOS;
    case LX_IPPROTO_IPV6:
        return name == LX_IPV6_RECVERR || name == LX_IPV6_MTU_DISCOVER || name == LX_IPV6_RECVPKTINFO ||
               name == LX_IPV6_TCLASS || name == LX_IPV6_RECVHOPLIMIT;
    case LX_IPPROTO_TCP:
        return name == LX_TCP_QUICKACK || name == LX_TCP_CORK || name == LX_TCP_USER_TIMEOUT ||
               name == LX_TCP_NOTSENT_LOWAT || name == LX_TCP_CONGESTION || name == LX_TCP_KEEPCNT ||
               name == LX_TCP_KEEPIDLE || name == LX_TCP_KEEPINTVL;
    }
    return 0;
}

long sys_setsockopt(task *T, int fd, int level, int name, uint64_t uval, uint32_t len)
{
    uint8_t val[64];
    if ((int32_t)len < 0)
        return -LX_EINVAL;
    if (len > sizeof(val))
        len = sizeof(val);
    if (len && copy_from_user(val, uval, len))
        return -LX_EFAULT;
    int ival = 0;
    if (len >= 4)
        memcpy(&ival, val, 4);
    GET_SOCK(f, s, fd);
    long r = 0;
    if (level == LX_SOL_SOCKET && (name == LX_SO_RCVTIMEO_OLD || name == LX_SO_SNDTIMEO_OLD ||
                                   name == LX_SO_RCVTIMEO_NEW || name == LX_SO_SNDTIMEO_NEW)) {
        lx_timeval tv;
        int64_t ns;
        if (len < sizeof(tv)) {
            r = -LX_EINVAL;
        } else {
            memcpy(&tv, val, sizeof(tv));
            ns = timeval_ns(&tv);
            if (ns < 0)
                r = -LX_EDOM;
            else if (name == LX_SO_RCVTIMEO_OLD || name == LX_SO_RCVTIMEO_NEW)
                s->rcvtimeo = ns;
            else
                s->sndtimeo = ns;
        }
    } else if (s->family == LX_AF_UNIX) {
        if (level != LX_SOL_SOCKET)
            r = -LX_EOPNOTSUPP;
        else if (name == LX_SO_PASSCRED)
            s->passcred = ival != 0;
        /* SO_SNDBUF, SO_RCVBUF, SO_REUSEADDR and the rest: nothing to change */
    } else if (s->family == LX_AF_NETLINK) {
        r = nl_setsockopt(s, level, name, ival);
    } else if (s->icmp) {
        r = icmp_setsockopt(s, level, name, val, len, ival);
    } else if (s->emu6 && level == LX_IPPROTO_IPV6) {
        /* tier 1: IPv6's options on the IPv4 host socket, where there is one */
        int map = name == LX_IPV6_UNICAST_HOPS ? LX_IP_TTL : name == LX_IPV6_MULTICAST_HOPS ? LX_IP_MULTICAST_TTL
                : name == LX_IPV6_TCLASS ? LX_IP_TOS : 0;
        if (name == LX_IPV6_V6ONLY)
            r = s->bound6 ? -LX_EINVAL : (s->v6only = ival != 0, 0);
        else if (map)
            r = ival == -1 ? 0 : hsock_setsockopt(s->h, LX_IPPROTO_IP, map, val, len);
        else
            r = advisory(level, name) ? 0 : -LX_ENOPROTOOPT;
    } else {
        r = hsock_setsockopt(s->h, level, name, val, len);
        if (r == -LX_ENOPROTOOPT && advisory(level, name))
            r = 0;
    }
    kfile_put(f);
    return r;
}

long sys_getsockopt(task *T, int fd, int level, int name, uint64_t uval, uint64_t ulen)
{
    int32_t ul;
    if (copy_from_user(&ul, ulen, 4))
        return -LX_EFAULT;
    if (ul < 0)
        return -LX_EINVAL;
    GET_SOCK(f, s, fd);
    uint8_t val[64];
    uint32_t vlen = 4;
    int ival = 0, have_int = 1;
    long r = 0;
    memset(val, 0, sizeof(val));
    if (level == LX_SOL_SOCKET) {
        switch (name) {
        case LX_SO_TYPE: ival = s->type; break;
        case LX_SO_DOMAIN: ival = s->family; break;
        case LX_SO_PROTOCOL:
            ival = s->proto ? s->proto
                 : s->family == LX_AF_UNIX || s->family == LX_AF_NETLINK ? 0
                 : s->type == LX_SOCK_STREAM ? LX_IPPROTO_TCP : LX_IPPROTO_UDP;
            break;
        case LX_SO_ACCEPTCONN: ival = s->listening; break;
        case LX_SO_RCVTIMEO_OLD:
        case LX_SO_SNDTIMEO_OLD:
        case LX_SO_RCVTIMEO_NEW:
        case LX_SO_SNDTIMEO_NEW: {
            int64_t ns = (name == LX_SO_RCVTIMEO_OLD || name == LX_SO_RCVTIMEO_NEW) ? s->rcvtimeo : s->sndtimeo;
            lx_timeval tv = {ns / 1000000000LL, ns % 1000000000LL / 1000};
            memcpy(val, &tv, sizeof(tv));
            vlen = sizeof(tv);
            have_int = 0;
            break;
        }
        default:
            have_int = 0;
            break;
        }
    } else {
        have_int = 0;
    }
    if (have_int) {
        memcpy(val, &ival, 4);
    } else if (vlen == 4 && s->family == LX_AF_NETLINK) {
        if (level == LX_SOL_SOCKET && (name == LX_SO_SNDBUF || name == LX_SO_RCVBUF))
            ival = NL_RCVBUF;
        else if (level == LX_SOL_SOCKET && name == LX_SO_PASSCRED)
            ival = s->passcred;
        else if (level == LX_SOL_SOCKET && name == LX_SO_ERROR)
            ival = 0;
        else if (level == SOL_NETLINK && name == NETLINK_LIST_MEMBERSHIPS)
            ival = (int)s->nl_groups;
        else if (level == SOL_NETLINK && name == NETLINK_PKTINFO)
            ival = s->nl_pktinfo;
        else if (level == SOL_NETLINK && name == NETLINK_NO_ENOBUFS)
            ival = s->nl_nobufs;
        else if (level == SOL_NETLINK && name == NETLINK_GET_STRICT_CHK)
            ival = s->nl_strict;
        else if (level != SOL_NETLINK)
            r = -LX_ENOPROTOOPT;
        memcpy(val, &ival, 4);
    } else if (vlen == 4 && s->icmp && level == LX_SOL_SOCKET && name == LX_SO_ERROR) {
        memcpy(val, &ival, 4);   /* (no ICMP errors are queued) */
    } else if (vlen == 4 && s->icmp && (level == LX_IPPROTO_IPV6 || level == LX_SOL_RAW ||
                                        (level == LX_IPPROTO_IP && name == LX_IP_RECVTTL))) {
        if (level == LX_SOL_RAW && name == LX_ICMP_FILTER)
            ival = (int)s->icmp_filter;
        else if (name == LX_IP_RECVTTL || name == LX_IPV6_RECVHOPLIMIT)
            ival = s->recvttl;
        else if (level == LX_IPPROTO_IPV6 && (name == LX_IPV6_UNICAST_HOPS || name == LX_IPV6_MULTICAST_HOPS))
            ival = 64;
        else
            r = -LX_ENOPROTOOPT;
        memcpy(val, &ival, 4);
    } else if (vlen == 4 && s->family == LX_AF_UNIX) {
        if (level != LX_SOL_SOCKET) {
            r = -LX_EOPNOTSUPP;
        } else if (name == LX_SO_PEERCRED) {
            if (!s->connected && !s->listening) {
                r = -LX_ENOTCONN;
            } else {
                memcpy(val, &s->peercred, sizeof(s->peercred));
                vlen = sizeof(s->peercred);
            }
        } else {
            switch (name) {
            case LX_SO_ERROR: ival = s->err; s->err = 0; break;
            case LX_SO_PASSCRED: ival = s->passcred; break;
            case LX_SO_SNDBUF:
            case LX_SO_RCVBUF: ival = 212992; break;
            case LX_SO_REUSEADDR:
            case LX_SO_KEEPALIVE:
            case LX_SO_BROADCAST:
            case LX_SO_DONTROUTE:
            case LX_SO_OOBINLINE: ival = 0; break;
            case LX_SO_LINGER:
                vlen = sizeof(lx_linger);
                break;
            case LX_SO_PEERSEC:
                r = -LX_ENOPROTOOPT;
                break;
            default:
                r = -LX_ENOPROTOOPT;
            }
            if (!r && vlen == 4)
                memcpy(val, &ival, 4);
        }
    } else if (vlen == 4 && s->emu6 && level == LX_IPPROTO_IPV6) {
        if (name == LX_IPV6_V6ONLY) {
            ival = s->v6only;
            memcpy(val, &ival, 4);
        } else {
            int map = name == LX_IPV6_UNICAST_HOPS ? LX_IP_TTL : name == LX_IPV6_MULTICAST_HOPS ? LX_IP_MULTICAST_TTL
                    : name == LX_IPV6_TCLASS ? LX_IP_TOS : 0;
            uint32_t l = sizeof(val);
            r = map ? hsock_getsockopt(s->h, LX_IPPROTO_IP, map, val, &l) : -LX_ENOPROTOOPT;
            vlen = map ? l : 4;
        }
    } else if (vlen == 4) {
        uint32_t l = sizeof(val);
        r = hsock_getsockopt(s->h, level, name, val, &l);
        vlen = l;
    }
    kfile_put(f);
    if (r)
        return r;
    uint32_t n = (uint32_t)ul < vlen ? (uint32_t)ul : vlen;
    if (n && copy_to_user(uval, val, n))
        return -LX_EFAULT;
    return copy_to_user(ulen, &n, 4) ? -LX_EFAULT : 0;
}

long sys_shutdown(task *T, int fd, int how)
{
    if (how < LX_SHUT_RD || how > LX_SHUT_RDWR)
        return -LX_EINVAL;
    GET_SOCK(f, s, fd);
    long r = 0;
    int bits = how == LX_SHUT_RD ? SHUT_RD_BIT : how == LX_SHUT_WR ? SHUT_WR_BIT : SHUT_RD_BIT | SHUT_WR_BIT;
    if (s->family == LX_AF_UNIX) {
        if (is_stream(s) && !s->connected)
            r = -LX_ENOTCONN;
        else
            s->shut |= bits;
        k_poll_wake();
    } else if (s->family == LX_AF_NETLINK || s->icmp) {
        s->shut |= bits;   /* (nothing of the platform's to shut) */
        k_poll_wake();
    } else {
        r = hsock_shutdown(s->h, how);
        if (!r)
            s->shut |= bits;
    }
    kfile_put(f);
    return r;
}

/* ---- sendmsg and recvmsg ------------------------------------------------ */

#define IOV_MAX 1024

static long get_iov(task *T, const lx_msghdr *m, lx_iovec **iov, size_t *total, int write)
{
    if (m->msg_iovlen > IOV_MAX)
        return -LX_EMSGSIZE;
    size_t n = (size_t)m->msg_iovlen;
    *iov = malloc(sizeof(lx_iovec) * (n ? n : 1));
    if (!*iov)
        return -LX_ENOMEM;
    if (n && copy_from_user(*iov, m->msg_iov, sizeof(lx_iovec) * n)) {
        free(*iov);
        return -LX_EFAULT;
    }
    size_t t = 0;
    for (size_t i = 0; i < n; i++) {
        if ((*iov)[i].len > 0x7ffff000 || t + (*iov)[i].len > 0x7ffff000) {
            free(*iov);
            return -LX_EINVAL;
        }
        if ((*iov)[i].len && mm_check(T->mm, (*iov)[i].base, (*iov)[i].len, write)) {
            free(*iov);
            return -LX_EFAULT;
        }
        t += (*iov)[i].len;
    }
    *total = t;
    return 0;
}

/* The descriptors of a sendmsg's SCM_RIGHTS (references), or -errno. */
static long get_rights(task *T, const lx_msghdr *m, kfile ***fds, int *nfds)
{
    *fds = NULL;
    *nfds = 0;
    if (!m->msg_control || m->msg_controllen < sizeof(lx_cmsghdr))
        return 0;
    if (m->msg_controllen > 65536)
        return -LX_ENOBUFS;
    uint8_t *c = malloc((size_t)m->msg_controllen);
    if (!c)
        return -LX_ENOMEM;
    if (copy_from_user(c, m->msg_control, (size_t)m->msg_controllen)) {
        free(c);
        return -LX_EFAULT;
    }
    long rc = 0;
    size_t off = 0;
    while (off + sizeof(lx_cmsghdr) <= m->msg_controllen) {
        lx_cmsghdr h;
        memcpy(&h, c + off, sizeof(h));
        if (h.cmsg_len < sizeof(h) || off + h.cmsg_len > m->msg_controllen) {
            rc = -LX_EINVAL;
            break;
        }
        if (h.cmsg_level == LX_SOL_SOCKET && h.cmsg_type == LX_SCM_RIGHTS) {
            int k = (int)((h.cmsg_len - sizeof(h)) / 4);
            kfile **nf = realloc(*fds, sizeof(kfile *) * (size_t)(*nfds + k));
            if (!nf) {
                rc = -LX_ENOMEM;
                break;
            }
            *fds = nf;
            for (int i = 0; i < k; i++) {
                int fd;
                memcpy(&fd, c + off + sizeof(h) + 4 * (size_t)i, 4);
                kfile *f = fd_get(T, fd);
                if (!f) {
                    rc = -LX_EBADF;
                    break;
                }
                (*fds)[(*nfds)++] = f;
            }
            if (rc)
                break;
        }
        /* SCM_CREDENTIALS: the receiver gets the real ones anyway. */
        off += LX_CMSG_ALIGN(h.cmsg_len);
    }
    free(c);
    if (rc) {
        for (int i = 0; i < *nfds; i++)
            kfile_put((*fds)[i]);
        free(*fds);
        *fds = NULL;
        *nfds = 0;
    }
    return rc;
}

static long do_sendmsg(task *T, kfile *f, ksock *s, const lx_msghdr *m, int flags)
{
    lx_sockaddr_storage a;
    uint32_t alen = m->msg_name ? m->msg_namelen : 0;
    int rc = get_addr(m->msg_name, alen, &a);
    if (rc)
        return rc;
    lx_iovec *iov;
    size_t total;
    long r = get_iov(T, m, &iov, &total, 0);
    if (r)
        return r;
    kfile **fds = NULL;
    int nfds = 0;
    if (s->family == LX_AF_UNIX) {
        r = get_rights(T, m, &fds, &nfds);
        if (r) {
            free(iov);
            return r;
        }
    }
    int taken = 0;
    if (is_stream(s) && s->type == LX_SOCK_STREAM && !nfds) {
        /* A stream: each piece in turn. */
        size_t done = 0;
        r = 0;
        for (size_t i = 0; i < m->msg_iovlen; i++) {
            if (!iov[i].len)
                continue;
            r = do_send(T, f, s, (const void *)(uintptr_t)iov[i].base, iov[i].len, flags, &a, alen, NULL, 0,
                        &taken);
            if (r < 0)
                break;
            done += (size_t)r;
            if ((size_t)r < iov[i].len)
                break;
        }
        if (done)
            r = (long)done;
    } else {
        /* One message: gathered. */
        uint8_t *buf = NULL;
        const void *data;
        if (m->msg_iovlen == 1) {
            data = (const void *)(uintptr_t)iov[0].base;
        } else {
            buf = malloc(total ? total : 1);
            if (!buf) {
                r = -LX_ENOMEM;
                goto out;
            }
            size_t off = 0;
            for (size_t i = 0; i < m->msg_iovlen; i++) {
                memcpy(buf + off, (const void *)(uintptr_t)iov[i].base, iov[i].len);
                off += iov[i].len;
            }
            data = buf;
        }
        r = do_send(T, f, s, data, total, flags, &a, alen, fds, nfds, &taken);
        free(buf);
    }
out:
    if (!taken)
        for (int i = 0; i < nfds; i++)
            kfile_put(fds[i]);
    free(fds);
    free(iov);
    return r;
}

/* Fills msg_name, msg_control, msg_flags of a received message. */
static long finish_recvmsg(task *T, ksock *s, lx_msghdr *m, uint64_t umsg, int flags, lx_sockaddr_storage *a,
                           uint32_t alen, urecv *u)
{
    if (m->msg_name && m->msg_namelen) {
        uint32_t n = m->msg_namelen < alen ? m->msg_namelen : alen;
        if (n && copy_to_user(m->msg_name, a, n))
            return -LX_EFAULT;
    }
    m->msg_namelen = m->msg_name ? alen : 0;
    int mflags = u->msgflags;
    uint64_t used = 0;
    uint64_t room = m->msg_control ? m->msg_controllen : 0;
    if (u->nfds) {
        uint64_t need = LX_CMSG_SPACE(4 * (size_t)u->nfds);
        int fit = u->nfds;
        if (need > room) {
            mflags |= LX_MSG_CTRUNC;
            fit = room >= LX_CMSG_LEN(4) ? (int)((room - sizeof(lx_cmsghdr)) / 4) : 0;
        }
        if (fit > 0) {
            uint8_t cbuf[sizeof(lx_cmsghdr) + 4 * 256];
            if (fit > 256)
                fit = 256;
            lx_cmsghdr h = {LX_CMSG_LEN(4 * (size_t)fit), LX_SOL_SOCKET, LX_SCM_RIGHTS};
            memcpy(cbuf, &h, sizeof(h));
            int k = 0;
            for (; k < fit; k++) {
                int nfd = fd_install(T, u->fds[k], 0, flags & LX_MSG_CMSG_CLOEXEC);
                u->fds[k] = NULL;
                if (nfd < 0) {
                    mflags |= LX_MSG_CTRUNC;
                    break;
                }
                memcpy(cbuf + sizeof(h) + 4 * (size_t)k, &nfd, 4);
            }
            if (k) {
                h.cmsg_len = LX_CMSG_LEN(4 * (size_t)k);
                memcpy(cbuf, &h, sizeof(h));
                if (copy_to_user(m->msg_control, cbuf, (size_t)h.cmsg_len))
                    return -LX_EFAULT;
                used = LX_CMSG_SPACE(4 * (size_t)k);
                if (used > room)
                    used = room;
            }
        }
        for (int k = 0; k < u->nfds; k++)
            kfile_put(u->fds[k]);   /* those that did not fit */
    }
    if ((s->family == LX_AF_UNIX || s->family == LX_AF_NETLINK) && s->passcred && u->have_cred) {
        uint64_t need = LX_CMSG_SPACE(sizeof(lx_ucred));
        if (used + need <= room) {
            uint8_t cbuf[LX_CMSG_SPACE(sizeof(lx_ucred))];
            memset(cbuf, 0, sizeof(cbuf));
            lx_cmsghdr h = {LX_CMSG_LEN(sizeof(lx_ucred)), LX_SOL_SOCKET, LX_SCM_CREDENTIALS};
            memcpy(cbuf, &h, sizeof(h));
            memcpy(cbuf + sizeof(h), &u->cred, sizeof(u->cred));
            if (copy_to_user(m->msg_control + used, cbuf, sizeof(cbuf)))
                return -LX_EFAULT;
            used += need;
        } else {
            mflags |= LX_MSG_CTRUNC;
        }
    }
    /* An int that comes with the datagram: ICMP's TTL (IP_RECVTTL,
     * IPV6_RECVHOPLIMIT), netlink's multicast group (NETLINK_PKTINFO). */
    int lvl = -1, typ = 0;
    if (s->icmp && s->recvttl && u->aux >= 0) {
        lvl = s->family == LX_AF_INET6 ? LX_IPPROTO_IPV6 : LX_IPPROTO_IP;
        typ = s->family == LX_AF_INET6 ? LX_IPV6_HOPLIMIT : LX_IP_TTL;
    } else if (s->family == LX_AF_NETLINK && s->nl_pktinfo && u->aux > 0) {
        lvl = SOL_NETLINK;
        typ = NETLINK_PKTINFO;
    }
    if (lvl >= 0) {
        uint64_t need = LX_CMSG_SPACE(sizeof(int32_t));
        if (used + need <= room) {
            uint8_t cbuf[LX_CMSG_SPACE(sizeof(int32_t))];
            memset(cbuf, 0, sizeof(cbuf));
            lx_cmsghdr h = {LX_CMSG_LEN(sizeof(int32_t)), lvl, typ};
            int32_t v = u->aux;
            memcpy(cbuf, &h, sizeof(h));
            memcpy(cbuf + sizeof(h), &v, sizeof(v));
            if (copy_to_user(m->msg_control + used, cbuf, sizeof(cbuf)))
                return -LX_EFAULT;
            used += need;
        } else {
            mflags |= LX_MSG_CTRUNC;
        }
    }
    m->msg_controllen = used;
    m->msg_flags = mflags;
    if (!umsg)
        return 0;   /* readv: no msghdr to update */
    if (copy_to_user(umsg + __builtin_offsetof(lx_msghdr, msg_namelen), &m->msg_namelen, 4) ||
        copy_to_user(umsg + __builtin_offsetof(lx_msghdr, msg_controllen), &m->msg_controllen, 8) ||
        copy_to_user(umsg + __builtin_offsetof(lx_msghdr, msg_flags), &m->msg_flags, 4))
        return -LX_EFAULT;
    return 0;
}

static long do_recvmsg(task *T, kfile *f, ksock *s, lx_msghdr *m, uint64_t umsg, int flags)
{
    lx_iovec *iov;
    size_t total;
    long r = get_iov(T, m, &iov, &total, 1);
    if (r)
        return r;
    uint8_t *buf = NULL;
    void *dst;
    if (m->msg_iovlen == 1) {
        dst = (void *)(uintptr_t)iov[0].base;
    } else {
        buf = malloc(total ? total : 1);
        if (!buf) {
            free(iov);
            return -LX_ENOMEM;
        }
        dst = buf;
    }
    lx_sockaddr_storage a;
    uint32_t alen = sizeof(a);
    urecv u;
    r = do_recv(f, s, dst, total, flags & ~LX_MSG_CMSG_CLOEXEC, &a, &alen, &u);
    if (r >= 0) {
        if (buf) {
            size_t left = (size_t)r < total ? (size_t)r : total, off = 0;
            for (size_t i = 0; i < m->msg_iovlen && left; i++) {
                size_t n = iov[i].len < left ? iov[i].len : left;
                memcpy((void *)(uintptr_t)iov[i].base, buf + off, n);
                off += n;
                left -= n;
            }
        }
        if (s->family != LX_AF_UNIX && s->family != LX_AF_NETLINK) {
            int aux = u.aux;
            memset(&u, 0, sizeof(u));
            u.aux = aux;
        }
        long rc = finish_recvmsg(T, s, m, umsg, flags, &a, alen, &u);
        if (rc)
            r = rc;
    }
    free(u.fds);
    free(buf);
    free(iov);
    return r;
}

long sys_sendmsg(ao_thread *th, int fd, uint64_t umsg, int flags)
{
    task *T = th->task;
    lx_msghdr m;
    if (copy_from_user(&m, umsg, sizeof(m)))
        return -LX_EFAULT;
    GET_SOCK(f, s, fd);
    long r = do_sendmsg(T, f, s, &m, flags);
    kfile_put(f);
    return r;
}

long sys_recvmsg(ao_thread *th, int fd, uint64_t umsg, int flags)
{
    task *T = th->task;
    lx_msghdr m;
    if (copy_from_user(&m, umsg, sizeof(m)))
        return -LX_EFAULT;
    GET_SOCK(f, s, fd);
    long r = do_recvmsg(T, f, s, &m, umsg, flags);
    kfile_put(f);
    return r;
}

long sock_rwv(task *T, int fd, uint64_t uiov, int cnt, int write)
{
    lx_msghdr m;
    memset(&m, 0, sizeof(m));
    m.msg_iov = uiov;
    m.msg_iovlen = (uint64_t)cnt;
    GET_SOCK(f, s, fd);
    long r = write ? do_sendmsg(T, f, s, &m, 0) : do_recvmsg(T, f, s, &m, 0, 0);   /* do_send raises SIGPIPE */
    kfile_put(f);
    return r;
}

long sys_sendmmsg(ao_thread *th, int fd, uint64_t uvec, unsigned vlen, int flags)
{
    task *T = th->task;
    if (vlen > IOV_MAX)
        vlen = IOV_MAX;
    GET_SOCK(f, s, fd);
    long r = 0;
    unsigned i;
    for (i = 0; i < vlen; i++) {
        uint64_t um = uvec + (uint64_t)i * sizeof(lx_mmsghdr);
        lx_msghdr m;
        if (copy_from_user(&m, um, sizeof(m))) {
            r = -LX_EFAULT;
            break;
        }
        r = do_sendmsg(T, f, s, &m, flags);
        if (r < 0)
            break;
        uint32_t len = (uint32_t)r;
        if (copy_to_user(um + __builtin_offsetof(lx_mmsghdr, msg_len), &len, 4)) {
            r = -LX_EFAULT;
            break;
        }
    }
    kfile_put(f);
    return i ? (long)i : r;
}

long sys_recvmmsg(ao_thread *th, int fd, uint64_t uvec, unsigned vlen, int flags, uint64_t uts)
{
    task *T = th->task;
    (void)uts;   /* glibc does not pass one; the calls below wait as recvmsg does */
    if (vlen > IOV_MAX)
        vlen = IOV_MAX;
    GET_SOCK(f, s, fd);
    long r = 0;
    unsigned i;
    for (i = 0; i < vlen; i++) {
        uint64_t um = uvec + (uint64_t)i * sizeof(lx_mmsghdr);
        lx_msghdr m;
        if (copy_from_user(&m, um, sizeof(m))) {
            r = -LX_EFAULT;
            break;
        }
        int fl = flags & ~LX_MSG_WAITFORONE;
        if (i && (flags & LX_MSG_WAITFORONE))
            fl |= LX_MSG_DONTWAIT;
        r = do_recvmsg(T, f, s, &m, um, fl);
        if (r < 0)
            break;
        uint32_t len = (uint32_t)r;
        if (copy_to_user(um + __builtin_offsetof(lx_mmsghdr, msg_len), &len, 4)) {
            r = -LX_EFAULT;
            break;
        }
    }
    kfile_put(f);
    return i ? (long)i : r;
}

/* ---- /proc/net's socket tables ---------------------------------------------- */

typedef struct {
    char *p;
    size_t len, cap;
} pbuf;

static void pb_printf(pbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void pb_printf(pbuf *b, const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0)
            return;
        if (b->p && b->len + (size_t)n < b->cap) {
            b->len += (size_t)n;
            return;
        }
        size_t cap = (b->cap + (size_t)n + 1) * 2;
        char *p = realloc(b->p, cap);
        if (!p)
            return;
        b->p = p;
        b->cap = cap;
    }
}

/* A socket's names as Linux shows them: IPv6 for AF_INET6 sockets (tier 1's
 * included), IPv4 otherwise. 0, or -1 when the platform cannot say. */
static int table_names(ksock *s, lx_sockaddr_in6 *loc, lx_sockaddr_in6 *rem, int *connected)
{
    lx_sockaddr_storage a;
    uint32_t alen;
    memset(loc, 0, sizeof(*loc));
    memset(rem, 0, sizeof(*rem));
    *connected = 0;
    if (s->icmp) {
        icmp_name(s, 0, &a);
        memcpy(loc, &a, sizeof(*loc));
        if (s->icmp_connected) {
            icmp_name(s, 1, &a);
            memcpy(rem, &a, sizeof(*rem));
            *connected = 1;
        }
        return 0;
    }
    if (s->virt6) {
        memcpy(loc, &s->name6, sizeof(*loc));
        return 0;
    }
    alen = sizeof(a);
    if (hsock_name(s->h, 0, &a, &alen))
        return -1;
    if (s->emu6)
        a4_to_6(&a, s->loop6, &a);
    memcpy(loc, &a, sizeof(*loc));
    alen = sizeof(a);
    if (!s->listening && !hsock_name(s->h, 1, &a, &alen) && a.ss_family != LX_AF_UNSPEC) {
        if (s->emu6)
            a4_to_6(&a, s->loop6, &a);
        memcpy(rem, &a, sizeof(*rem));
        *connected = 1;
    }
    return 0;
}

static void table_addr(pbuf *b, const lx_sockaddr_in6 *a, int v6)
{
    uint32_t w[4];
    if (v6) {
        memcpy(w, a->sin6_addr, 16);
        pb_printf(b, "%08X%08X%08X%08X:%04X", w[0], w[1], w[2], w[3], __builtin_bswap16(a->sin6_port));
    } else {
        lx_sockaddr_in in;
        memcpy(&in, a, sizeof(in));
        pb_printf(b, "%08X:%04X", in.sin_addr, __builtin_bswap16(in.sin_port));
    }
}

/* The rows of /proc/net/{tcp,tcp6,udp,udp6,raw,icmp} and /proc/net/unix,
 * in Linux's columns (what ss, netstat, lsof and psutil parse). The inode
 * is the one /proc/<pid>/fd and fstat show. Names come from the platform,
 * one or two calls per socket. */
int sock_table(int which, char **out, size_t *len)
{
    pbuf b = {0};
    int v6 = which == SOCK_TABLE_TCP6 || which == SOCK_TABLE_UDP6;
    if (which == SOCK_TABLE_UNIX) {
        pb_printf(&b, "Num       RefCount Protocol Flags    Type St Inode Path\n");
        for (ksock *s = g_unix; s; s = s->unext) {
            if (!s->file)
                continue;   /* a connection still in a listener's queue */
            int st = s->connected ? 3 : 1;   /* SS_CONNECTED, SS_UNCONNECTED */
            pb_printf(&b, "%016llx: %08X %08X %08X %04X %02X %5llu", (unsigned long long)s->id, 2, 0,
                      s->listening ? 0x00010000 : 0, s->type, st, (unsigned long long)(s->id + 4096));
            if (s->namelen > 2) {
                pb_printf(&b, " %c", s->name.sun_path[0] ? s->name.sun_path[0] : '@');
                for (uint32_t i = 1; i + 2 < s->namelen && i < sizeof(s->name.sun_path); i++) {
                    char c = s->name.sun_path[i];
                    if (!c && s->name.sun_path[0])
                        break;   /* a path ends at its NUL; an abstract name does not */
                    pb_printf(&b, "%c", c ? c : '@');
                }
            }
            pb_printf(&b, "\n");
        }
    } else {
        int tcp = which == SOCK_TABLE_TCP || which == SOCK_TABLE_TCP6;
        if (tcp && !v6)
            pb_printf(&b, "%-149s\n", "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  "
                                      "timeout inode");
        else if (tcp)
            pb_printf(&b, "  sl  local_address                         remote_address                        st "
                          "tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
        else if (!v6)
            pb_printf(&b, "%-127s\n", "   sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid "
                                      " timeout inode ref pointer drops");
        else
            pb_printf(&b, "   sl  local_address                         remote_address                        st "
                          "tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n");
        int sl = 0;
        for (ksock *s = g_watch; s; s = s->wnext) {
            int fam = s->family == LX_AF_INET6 ? LX_AF_INET6 : LX_AF_INET;
            int want;
            switch (which) {
            case SOCK_TABLE_TCP: want = fam == LX_AF_INET && s->type == LX_SOCK_STREAM; break;
            case SOCK_TABLE_TCP6: want = fam == LX_AF_INET6 && s->type == LX_SOCK_STREAM; break;
            case SOCK_TABLE_UDP: want = fam == LX_AF_INET && s->type == LX_SOCK_DGRAM && !s->icmp; break;
            case SOCK_TABLE_UDP6: want = fam == LX_AF_INET6 && s->type == LX_SOCK_DGRAM && !s->icmp; break;
            case SOCK_TABLE_RAW: want = fam == LX_AF_INET && s->type == LX_SOCK_RAW; break;
            case SOCK_TABLE_ICMP: want = fam == LX_AF_INET && s->icmp == ICMP_DGRAM; break;
            default: want = 0;
            }
            if (!want || !s->file)
                continue;
            lx_sockaddr_in6 loc, rem;
            int connected;
            if (table_names(s, &loc, &rem, &connected))
                continue;
            if (which == SOCK_TABLE_RAW) {
                lx_sockaddr_in in;
                memcpy(&in, &loc, sizeof(in));
                in.sin_port = __builtin_bswap16((uint16_t)(s->proto ? s->proto : 255));   /* raw: the protocol */
                memcpy(&loc, &in, sizeof(in));
            }
            /* TCP_ESTABLISHED 01, TCP_LISTEN 0A, TCP_CLOSE 07 */
            int st = s->listening ? 0x0a : connected ? 0x01 : 0x07;
            pb_printf(&b, tcp ? "%4d: " : "%5d: ", sl++);
            table_addr(&b, &loc, v6);
            pb_printf(&b, " ");
            table_addr(&b, &rem, v6);
            if (tcp)
                pb_printf(&b, " %02X %08X:%08X 00:00000000 00000000 %5u %8d %llu 1 0000000000000000 100 0 0 10 %d",
                          st, 0, 0, s->uid, 0, (unsigned long long)(s->id + 4096), s->listening ? 0 : -1);
            else
                pb_printf(&b, " %02X %08X:%08X 00:00000000 00000000 %5u %8d %llu 2 0000000000000000 0", st, 0, 0,
                          s->uid, 0, (unsigned long long)(s->id + 4096));
            pb_printf(&b, "\n");
        }
    }
    if (!b.p)
        b.p = calloc(1, 1);
    if (!b.p)
        return -LX_ENOMEM;
    *out = b.p;
    *len = b.len;
    return 0;
}

/* ---- start-up ------------------------------------------------------------- */

/* The network model's first reading, with /proc/net, /sys/class/net and
 * /etc/resolv.conf from it (netif.c). */
void net_init(void)
{
    k_poll_init();
    netif_init();
}
