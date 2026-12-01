/* SPDX-License-Identifier: MIT
 *
 * icmptest: ICMP echo sockets as ping and its kin use them (sock.c): Linux's
 * ping sockets (SOCK_DGRAM, IPPROTO_ICMP: the kernel picks the identifier and
 * the checksum, and hands back only the replies to it, without their IP
 * header), raw ICMP sockets for root (replies with their header, ICMP_FILTER)
 * and ICMPv6 echo to ::1. Built by tests/net-if-test.sh against Ubuntu's glibc.
 *
 *   icmptest            the checks, as root, then as nobody
 *   icmptest refused    the platform refuses raw ICMP (AO_NET_RAW=0): every
 *                       ICMP socket fails with EPROTONOSUPPORT, nothing faults
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/icmp6.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef ICMP_FILTER
#define ICMP_FILTER 1   /* linux/icmp.h's, which clashes with glibc's headers */
#endif

static int fails;
#define CHECK(c, ...) do { int c_ = !!(c); printf("%s ", c_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!c_) fails++; } while (0)

static uint16_t csum(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t s = 0;
    for (size_t i = 0; i + 1 < n; i += 2)
        s += (uint32_t)b[i] << 8 | b[i + 1];
    if (n & 1)
        s += (uint32_t)b[n - 1] << 8;
    while (s >> 16)
        s = (s & 0xffff) + (s >> 16);
    return htons((uint16_t)~s);
}

static int readable(int fd, int ms)
{
    struct pollfd p = {fd, POLLIN, 0};
    return poll(&p, 1, ms) == 1 && (p.revents & POLLIN);
}

static struct sockaddr_in lo4(void)
{
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    return a;
}

/* An echo request: type 8 (128 for ICMPv6), the given identifier and
 * sequence, 16 bytes of payload. */
static size_t echo(uint8_t *b, int type, uint16_t id, uint16_t seq, int with_csum)
{
    memset(b, 0, 24);
    b[0] = (uint8_t)type;
    memcpy(b + 4, &id, 2);
    seq = htons(seq);
    memcpy(b + 6, &seq, 2);
    memcpy(b + 8, "ubuntu-ounce ping!", 16);
    if (with_csum) {
        uint16_t c = csum(b, 24);
        memcpy(b + 2, &c, 2);
    }
    return 24;
}

static void t_dgram(void)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    CHECK(s >= 0, "ping socket (SOCK_DGRAM, IPPROTO_ICMP): %s", s >= 0 ? "ok" : strerror(errno));
    if (s < 0)
        return;
    int one = 1;
    CHECK(setsockopt(s, IPPROTO_IP, IP_RECVTTL, &one, sizeof one) == 0, "IP_RECVTTL");
    struct sockaddr_in to = lo4();
    uint8_t q[64], r[256];
    size_t n = echo(q, ICMP_ECHO, 0, 1, 0);   /* the kernel's to fill: identifier and checksum */
    CHECK(sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)n, "echo request to 127.0.0.1");
    struct sockaddr_in me;
    socklen_t ml = sizeof me;
    CHECK(getsockname(s, (struct sockaddr *)&me, &ml) == 0 && me.sin_port != 0,
          "the socket got an identifier: %u", ntohs(me.sin_port));
    CHECK(readable(s, 5000), "a reply comes (poll)");
    struct sockaddr_in from;
    char cbuf[64];
    struct iovec iov = {r, sizeof r};
    struct msghdr m = {&from, sizeof from, &iov, 1, cbuf, sizeof cbuf, 0};
    /* ping reads the error queue after an error; the reply must stay for
     * the read after it (the next check). */
    ssize_t got = recvmsg(s, &m, MSG_ERRQUEUE | MSG_DONTWAIT);
    CHECK(got < 0 && errno == EAGAIN, "the error queue is empty: EAGAIN (%zd)", got);
    m.msg_namelen = sizeof from;
    m.msg_controllen = sizeof cbuf;
    got = recvmsg(s, &m, 0);
    uint16_t id;
    memcpy(&id, r + 4, 2);
    CHECK(got == (ssize_t)n && r[0] == ICMP_ECHOREPLY && id == me.sin_port && !memcmp(r + 8, q + 8, 16),
          "the echo reply, without its IP header: %zd bytes, type %d, identifier %u", got, r[0], ntohs(id));
    CHECK(got > 0 && csum(r, (size_t)got) == 0, "its checksum is right");
    CHECK(from.sin_family == AF_INET && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK), "from 127.0.0.1");
    int ttl = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL)
            memcpy(&ttl, CMSG_DATA(c), sizeof ttl);
    CHECK(ttl > 0 && ttl <= 255, "IP_TTL with it: %d", ttl);
    n = echo(q, ICMP_TIMESTAMP, 0, 2, 0);
    CHECK(sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof to) < 0 && errno == EINVAL,
          "only echo requests are sent (timestamp: EINVAL)");
    close(s);
    /* bind names the identifier; connect then send */
    s = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_ICMP);
    struct sockaddr_in b = lo4();
    b.sin_port = htons(4242);
    CHECK(bind(s, (struct sockaddr *)&b, sizeof b) == 0, "bind to identifier 4242");
    int s2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    CHECK(bind(s2, (struct sockaddr *)&b, sizeof b) < 0 && errno == EADDRINUSE, "a second one: EADDRINUSE");
    close(s2);
    CHECK(connect(s, (struct sockaddr *)&to, sizeof to) == 0, "connect to 127.0.0.1");
    CHECK(recv(s, r, sizeof r, 0) < 0 && errno == EAGAIN, "nothing yet: EAGAIN");
    n = echo(q, ICMP_ECHO, 0, 3, 0);
    CHECK(send(s, q, n, 0) == (ssize_t)n, "send without an address");
    got = readable(s, 5000) ? recv(s, r, sizeof r, 0) : -1;
    memcpy(&id, r + 4, 2);
    CHECK(got == (ssize_t)n && ntohs(id) == 4242, "the reply carries identifier %u", ntohs(id));
    close(s);
}

static void t_raw(void)
{
    int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    CHECK(s >= 0, "raw ICMP socket for root: %s", s >= 0 ? "ok" : strerror(errno));
    if (s < 0)
        return;
    struct sockaddr_in to = lo4();
    uint8_t q[64], r[256];
    uint16_t want = htons(0x5a5a);
    size_t n = echo(q, ICMP_ECHO, want, 7, 1);
    CHECK(sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)n, "raw echo request to 127.0.0.1");
    ssize_t got = -1;
    for (int i = 0; i < 8 && readable(s, 5000); i++) {
        got = recv(s, r, sizeof r, 0);
        if (got >= 28 && r[20] == ICMP_ECHOREPLY && !memcmp(r + 24, &want, 2))
            break;
        got = -1;
    }
    struct ip h;
    memcpy(&h, r, sizeof h);
    CHECK(got == (ssize_t)(20 + n) && h.ip_v == 4 && h.ip_hl == 5 && h.ip_p == IPPROTO_ICMP &&
              ntohs(h.ip_len) == got && csum(r, 20) == 0,
          "the reply with its IP header: %zd bytes, total length %u", got, ntohs(h.ip_len));
    /* ICMP_FILTER: a bit for each type it does not want */
    uint32_t filt = 1u << ICMP_ECHOREPLY;
    CHECK(setsockopt(s, SOL_RAW, ICMP_FILTER, &filt, sizeof filt) == 0, "ICMP_FILTER without echo replies");
    n = echo(q, ICMP_ECHO, want, 8, 1);
    sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof to);
    int seen = 0;
    while (readable(s, 1000)) {
        got = recv(s, r, sizeof r, 0);
        if (got >= 28 && r[20] == ICMP_ECHOREPLY)
            seen = 1;
    }
    CHECK(!seen, "then none comes");
    close(s);
}

static void t_v6(void)
{
    int s = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6);
    CHECK(s >= 0, "ICMPv6 ping socket: %s", s >= 0 ? "ok" : strerror(errno));
    if (s < 0)
        return;
    struct sockaddr_in6 to = {.sin6_family = AF_INET6};
    inet_pton(AF_INET6, "::1", &to.sin6_addr);
    uint8_t q[64], r[256];
    size_t n = echo(q, ICMP6_ECHO_REQUEST, 0, 1, 0);
    CHECK(sendto(s, q, n, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)n, "echo request to ::1");
    struct sockaddr_in6 from;
    socklen_t fl = sizeof from;
    ssize_t got = readable(s, 5000) ? recvfrom(s, r, sizeof r, 0, (struct sockaddr *)&from, &fl) : -1;
    char b[64] = "?";
    inet_ntop(AF_INET6, &from.sin6_addr, b, sizeof b);
    CHECK(got == (ssize_t)n && r[0] == ICMP6_ECHO_REPLY && !strcmp(b, "::1"), "the reply: type %d from %s",
          got > 0 ? r[0] : -1, b);
    struct sockaddr_in6 far = to;
    inet_pton(AF_INET6, "2001:db8::1", &far.sin6_addr);
    CHECK(sendto(s, q, n, 0, (struct sockaddr *)&far, sizeof far) < 0 && errno == ENETUNREACH,
          "to 2001:db8::1: ENETUNREACH (no IPv6 route)");
    close(s);
    CHECK(socket(AF_INET6, SOCK_RAW, IPPROTO_ICMPV6) < 0 && errno == EPROTONOSUPPORT,
          "raw ICMPv6 needs IPv6: EPROTONOSUPPORT");
}

/* As a user (nobody): ping sockets work, raw ones need CAP_NET_RAW. */
static void t_user(void)
{
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) {
        if (setgid(65534) || setuid(65534))
            _exit(3);
        int d = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
        int r = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        _exit(d >= 0 && r < 0 && errno == EPERM ? 0 : 1);
    }
    int st = -1;
    waitpid(p, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "as nobody: a ping socket, and EPERM for a raw one (status %#x)", st);
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "refused")) {
        int d = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP), e1 = errno;
        int r = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP), e2 = errno;
        int v = socket(AF_INET6, SOCK_DGRAM, IPPROTO_ICMPV6), e3 = errno;
        CHECK(d < 0 && e1 == EPROTONOSUPPORT, "ping socket: EPROTONOSUPPORT (%s)", strerror(e1));
        CHECK(r < 0 && e2 == EPROTONOSUPPORT, "raw ICMP socket: EPROTONOSUPPORT (%s)", strerror(e2));
        CHECK(v < 0 && e3 == EPROTONOSUPPORT, "ICMPv6 ping socket: EPROTONOSUPPORT (%s)", strerror(e3));
    } else {
        t_dgram();
        t_raw();
        t_v6();
        t_user();
    }
    printf("icmptest: %s (%d failed)\n", fails ? "FAILED" : "all ok", fails);
    return fails != 0;
}
