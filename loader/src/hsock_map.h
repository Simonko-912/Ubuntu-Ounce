/* SPDX-License-Identifier: MIT
 *
 * Linux's socket values (lx_abi.h) and the platform's, both ways, for the
 * two halves of hsock_* (kernel.h): kplat_host.c includes it after the
 * PC's <sys/socket.h>, <netinet/in.h>, <netinet/tcp.h> and <poll.h>, and
 * kplat_nx.c after libounce's, whose values are FreeBSD's (SOL_SOCKET is
 * 0xffff there, AF_INET6 28, MSG_DONTWAIT 0x80). So the same table gives
 * each platform its own numbers. kplat_nx.c defines HS_SIN_LEN first: BSD
 * addresses begin with a length byte.
 *
 * errno is not translated: bionic's is Linux's, and bsd:u numbers errno as
 * Linux does (cordial-switch2 measured it on the console, in connect's
 * reply and in SO_ERROR).
 */
#pragma once
#include "lx_abi.h"

#include <stdint.h>
#include <string.h>

static int hs_family(int lx)
{
    switch (lx) {
    case LX_AF_UNSPEC: return AF_UNSPEC;
    case LX_AF_INET: return AF_INET;
    case LX_AF_INET6: return AF_INET6;
    }
    return -1;
}

static int hs_type(int lx)
{
    switch (lx) {
    case LX_SOCK_STREAM: return SOCK_STREAM;
    case LX_SOCK_DGRAM: return SOCK_DGRAM;
    case LX_SOCK_RAW: return SOCK_RAW;
    }
    return -1;
}

static int lx_type(int h)
{
    if (h == SOCK_STREAM)
        return LX_SOCK_STREAM;
    if (h == SOCK_DGRAM)
        return LX_SOCK_DGRAM;
    if (h == SOCK_RAW)
        return LX_SOCK_RAW;
    return h;
}

static int hs_proto(int lx)
{
    switch (lx) {
    case 0: return 0;
    case LX_IPPROTO_TCP: return IPPROTO_TCP;
    case LX_IPPROTO_UDP: return IPPROTO_UDP;
    case LX_IPPROTO_ICMP: return IPPROTO_ICMP;
#ifdef IPPROTO_ICMPV6
    case LX_IPPROTO_ICMPV6: return IPPROTO_ICMPV6;
#endif
    }
    return -1;
}

/* send/recv flags the platform gets: the rest are the kernel's business
 * (MSG_DONTWAIT, MSG_WAITALL, MSG_NOSIGNAL, MSG_CMSG_CLOEXEC). */
static int hs_msgflags(int lx)
{
    int h = 0;
    if (lx & LX_MSG_OOB)
        h |= MSG_OOB;
    if (lx & LX_MSG_PEEK)
        h |= MSG_PEEK;
    if (lx & LX_MSG_DONTROUTE)
        h |= MSG_DONTROUTE;
#ifdef MSG_EOR
    if (lx & LX_MSG_EOR)
        h |= MSG_EOR;
#endif
#if defined(MSG_TRUNC) && defined(__linux__)
    if (lx & LX_MSG_TRUNC)
        h |= MSG_TRUNC;   /* Linux's meaning (the datagram's real size) only */
#endif
#if defined(MSG_MORE) && defined(__linux__)
    if (lx & LX_MSG_MORE)
        h |= MSG_MORE;
#endif
    return h;
}

/* A socket option: 0 with the platform's level and name, or -ENOPROTOOPT. */
static int hs_option(int level, int name, int *hl, int *hn)
{
    switch (level) {
    case LX_SOL_SOCKET:
        *hl = SOL_SOCKET;
        switch (name) {
        case LX_SO_REUSEADDR: *hn = SO_REUSEADDR; return 0;
        case LX_SO_TYPE: *hn = SO_TYPE; return 0;
        case LX_SO_ERROR: *hn = SO_ERROR; return 0;
        case LX_SO_DONTROUTE: *hn = SO_DONTROUTE; return 0;
        case LX_SO_BROADCAST: *hn = SO_BROADCAST; return 0;
        case LX_SO_SNDBUF: *hn = SO_SNDBUF; return 0;
        case LX_SO_RCVBUF: *hn = SO_RCVBUF; return 0;
        case LX_SO_KEEPALIVE: *hn = SO_KEEPALIVE; return 0;
        case LX_SO_OOBINLINE: *hn = SO_OOBINLINE; return 0;
        case LX_SO_LINGER: *hn = SO_LINGER; return 0;
#ifdef SO_REUSEPORT
        case LX_SO_REUSEPORT: *hn = SO_REUSEPORT; return 0;
#endif
        case LX_SO_RCVLOWAT: *hn = SO_RCVLOWAT; return 0;
        case LX_SO_SNDLOWAT: *hn = SO_SNDLOWAT; return 0;
        }
        break;
    case LX_IPPROTO_IP:
        *hl = IPPROTO_IP;
        switch (name) {
        case LX_IP_TOS: *hn = IP_TOS; return 0;
        case LX_IP_TTL: *hn = IP_TTL; return 0;
        case LX_IP_MULTICAST_IF: *hn = IP_MULTICAST_IF; return 0;
        case LX_IP_MULTICAST_TTL: *hn = IP_MULTICAST_TTL; return 0;
        case LX_IP_MULTICAST_LOOP: *hn = IP_MULTICAST_LOOP; return 0;
        case LX_IP_ADD_MEMBERSHIP: *hn = IP_ADD_MEMBERSHIP; return 0;
        case LX_IP_DROP_MEMBERSHIP: *hn = IP_DROP_MEMBERSHIP; return 0;
        }
        break;
    case LX_IPPROTO_TCP:
        *hl = IPPROTO_TCP;
        switch (name) {
        case LX_TCP_NODELAY: *hn = TCP_NODELAY; return 0;
        case LX_TCP_MAXSEG: *hn = TCP_MAXSEG; return 0;
#ifdef TCP_KEEPIDLE
        case LX_TCP_KEEPIDLE: *hn = TCP_KEEPIDLE; return 0;
#endif
#ifdef TCP_KEEPINTVL
        case LX_TCP_KEEPINTVL: *hn = TCP_KEEPINTVL; return 0;
#endif
#ifdef TCP_KEEPCNT
        case LX_TCP_KEEPCNT: *hn = TCP_KEEPCNT; return 0;
#endif
        }
        break;
    case LX_IPPROTO_IPV6:
        *hl = IPPROTO_IPV6;
        switch (name) {
#ifdef IPV6_V6ONLY
        case LX_IPV6_V6ONLY: *hn = IPV6_V6ONLY; return 0;
#endif
#ifdef IPV6_UNICAST_HOPS
        case LX_IPV6_UNICAST_HOPS: *hn = IPV6_UNICAST_HOPS; return 0;
#endif
#ifdef IPV6_MULTICAST_HOPS
        case LX_IPV6_MULTICAST_HOPS: *hn = IPV6_MULTICAST_HOPS; return 0;
#endif
        }
        break;
    }
    return -LX_ENOPROTOOPT;
}

static int hs_pollev(int lx)
{
    int h = 0;
    if (lx & (LX_POLLIN | LX_POLLRDNORM))
        h |= POLLIN;
    if (lx & LX_POLLPRI)
        h |= POLLPRI;
    if (lx & (LX_POLLOUT | LX_POLLWRNORM))
        h |= POLLOUT;
#if defined(POLLRDHUP) && defined(__linux__)
    if (lx & LX_POLLRDHUP)
        h |= POLLRDHUP;
#endif
    return h;
}

static int lx_pollev(int h)
{
    int lx = 0;
    if (h & POLLIN)
        lx |= LX_POLLIN | LX_POLLRDNORM;
    if (h & POLLPRI)
        lx |= LX_POLLPRI;
    if (h & POLLOUT)
        lx |= LX_POLLOUT | LX_POLLWRNORM;
    if (h & POLLERR)
        lx |= LX_POLLERR;
    if (h & POLLHUP)
        lx |= LX_POLLHUP;
    if (h & POLLNVAL)
        lx |= LX_POLLNVAL;
#if defined(POLLRDHUP) && defined(__linux__)
    if (h & POLLRDHUP)
        lx |= LX_POLLRDHUP;
#endif
    return lx;
}

/* A Linux address to the platform's: 0, or -errno. */
static int hs_addr_in(const void *lx, uint32_t len, struct sockaddr_storage *out, socklen_t *olen)
{
    uint16_t fam;
    if (len < 2)
        return -LX_EINVAL;
    memcpy(&fam, lx, 2);
    memset(out, 0, sizeof(*out));
    if (fam == LX_AF_INET) {
        lx_sockaddr_in a;
        if (len < sizeof(a))
            return -LX_EINVAL;
        memcpy(&a, lx, sizeof(a));
        struct sockaddr_in *h = (struct sockaddr_in *)out;
#ifdef HS_SIN_LEN
        h->sin_len = sizeof(*h);
#endif
        h->sin_family = AF_INET;
        h->sin_port = a.sin_port;
        h->sin_addr.s_addr = a.sin_addr;
        *olen = sizeof(*h);
        return 0;
    }
    if (fam == LX_AF_INET6) {
        lx_sockaddr_in6 a;
        if (len < 24)
            return -LX_EINVAL;
        memset(&a, 0, sizeof(a));
        memcpy(&a, lx, len < sizeof(a) ? len : sizeof(a));
        struct sockaddr_in6 *h = (struct sockaddr_in6 *)out;   /* libounce's has no length byte */
        h->sin6_family = AF_INET6;
        h->sin6_port = a.sin6_port;
        h->sin6_flowinfo = a.sin6_flowinfo;
        memcpy(&h->sin6_addr, a.sin6_addr, 16);
        h->sin6_scope_id = a.sin6_scope_id;
        *olen = sizeof(*h);
        return 0;
    }
    if (fam == LX_AF_UNSPEC) {
        out->ss_family = AF_UNSPEC;
        *olen = sizeof(struct sockaddr);
        return 0;
    }
    return -LX_EAFNOSUPPORT;
}

/* The platform's address to Linux's; returns its length. */
static uint32_t hs_addr_out(const struct sockaddr_storage *h, void *lx)
{
    if (h->ss_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)h;
        lx_sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family = LX_AF_INET;
        a.sin_port = s->sin_port;
        a.sin_addr = s->sin_addr.s_addr;
        memcpy(lx, &a, sizeof(a));
        return sizeof(a);
    }
    if (h->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)h;
        lx_sockaddr_in6 a;
        memset(&a, 0, sizeof(a));
        a.sin6_family = LX_AF_INET6;
        a.sin6_port = s->sin6_port;
        a.sin6_flowinfo = s->sin6_flowinfo;
        memcpy(a.sin6_addr, &s->sin6_addr, 16);
        a.sin6_scope_id = s->sin6_scope_id;
        memcpy(lx, &a, sizeof(a));
        return sizeof(a);
    }
    uint16_t fam = LX_AF_UNSPEC;
    memcpy(lx, &fam, 2);
    return 2;
}

/* An option's value to the platform (most are ints, as on Linux). */
static int hs_optval_in(int level, int name, const void *val, uint32_t len, void *out, socklen_t *olen)
{
    (void)level;
    (void)name;
    if (len > 64)
        return -LX_EINVAL;
    memcpy(out, val, len);
    *olen = len;
    return 0;
}

/* An option's value from the platform: SO_TYPE's number is the platform's. */
static void hs_optval_out(int level, int name, void *val, uint32_t len)
{
    if (level == LX_SOL_SOCKET && name == LX_SO_TYPE && len >= 4) {
        int t;
        memcpy(&t, val, 4);
        t = lx_type(t);
        memcpy(val, &t, 4);
    }
}
