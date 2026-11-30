/* SPDX-License-Identifier: MIT
 *
 * gv6: AF_INET6 sockets the way Linux programs use them on a host whose
 * IPv6 has no route (sock.c's tier 1): dual-stack listeners, IPv4-mapped
 * peers, ::1, V6ONLY.
 *
 *   gv6         the checks
 *   gv6 idle    waits 3 s on a V6ONLY [::] listener, as sshd does: a poll,
 *               then an accept with a timeout (tests/net-if-test.sh checks
 *               that the loader stays idle meanwhile) */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { int c_ = !!(c); printf("%s ", c_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!c_) fails++; } while (0)

static const char *name(const struct sockaddr_storage *a, char *b, size_t n)
{
    char h[64];
    if (a->ss_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const void *)a;
        inet_ntop(AF_INET6, &s->sin6_addr, h, sizeof h);
        snprintf(b, n, "[%s]:%u", h, ntohs(s->sin6_port));
    } else if (a->ss_family == AF_INET) {
        const struct sockaddr_in *s = (const void *)a;
        inet_ntop(AF_INET, &s->sin_addr, h, sizeof h);
        snprintf(b, n, "%s:%u", h, ntohs(s->sin_port));
    } else snprintf(b, n, "family %d", a->ss_family);
    return b;
}

static struct sockaddr_in6 sa6(const char *addr, int port)
{
    struct sockaddr_in6 a = {.sin6_family = AF_INET6, .sin6_port = htons(port)};
    inet_pton(AF_INET6, addr, &a.sin6_addr);
    return a;
}

/* Nothing can reach a V6ONLY [::] listener here (tier 1 binds it nowhere):
 * waiting on it must cost nothing. */
static int idle(void)
{
    int s6 = socket(AF_INET6, SOCK_STREAM, 0), on = 1;
    setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on);
    struct sockaddr_in6 a6 = sa6("::", 0);
    CHECK(bind(s6, (void *)&a6, sizeof a6) == 0 && listen(s6, 4) == 0, "V6ONLY [::] listener");
    struct pollfd p = {s6, POLLIN, 0};
    CHECK(poll(&p, 1, 2000) == 0, "a 2 s poll on it: nothing (revents %#x)", p.revents);
    struct timeval tv = {1, 0};
    setsockopt(s6, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    int r = accept(s6, NULL, NULL);
    CHECK(r < 0 && errno == EAGAIN, "accept with a 1 s timeout: %s", r < 0 ? strerror(errno) : "accepted?!");
    close(s6);
    printf("gv6: %s (%d failed)\n", fails ? "FAILED" : "all ok", fails);
    return fails != 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "idle"))
        return idle();
    char b1[80], b2[80];
    struct sockaddr_storage n;
    socklen_t nl;
    int srv = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(srv >= 0, "socket(AF_INET6, SOCK_STREAM): %s", srv >= 0 ? "ok" : strerror(errno));
    int v = -1;
    socklen_t vl = sizeof v;
    CHECK(getsockopt(srv, IPPROTO_IPV6, IPV6_V6ONLY, &v, &vl) == 0 && v == 0, "IPV6_V6ONLY defaults to 0 (Linux), got %d", v);
    struct sockaddr_in6 any = sa6("::", 0);
    int br = bind(srv, (void *)&any, sizeof any);
    CHECK(br == 0, "bind [::]:0: %s", br ? strerror(errno) : "ok");
    listen(srv, 8);
    nl = sizeof n;
    getsockname(srv, (void *)&n, &nl);
    int port = ntohs(((struct sockaddr_in6 *)&n)->sin6_port);
    CHECK(n.ss_family == AF_INET6 && nl == sizeof(struct sockaddr_in6), "getsockname %s (len %u)", name(&n, b1, sizeof b1), nl);
    /* an IPv4 client reaches the dual-stack listener */
    int c4 = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in l4 = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(connect(c4, (void *)&l4, sizeof l4) == 0, "AF_INET client to 127.0.0.1:%d", port);
    nl = sizeof n;
    int a = accept(srv, (void *)&n, &nl);
    CHECK(a >= 0 && n.ss_family == AF_INET6 && strstr(name(&n, b1, sizeof b1), "::ffff:127.0.0.1"), "accept: peer %s", b1);
    nl = sizeof n;
    getsockname(a, (void *)&n, &nl);
    CHECK(strstr(name(&n, b1, sizeof b1), "[::ffff:127.0.0.1]"), "accepted socket's name %s", b1);
    write(c4, "x", 1);
    char ch = 0;
    CHECK(read(a, &ch, 1) == 1 && ch == 'x', "data across");
    close(a), close(c4);
    /* an IPv6 client to the IPv4-mapped loopback */
    int c6 = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 m = sa6("::ffff:127.0.0.1", port);
    CHECK(connect(c6, (void *)&m, sizeof m) == 0, "AF_INET6 client to [::ffff:127.0.0.1]:%d", port);
    nl = sizeof n;
    getpeername(c6, (void *)&n, &nl);
    CHECK(strstr(name(&n, b1, sizeof b1), "[::ffff:127.0.0.1]"), "its peer %s", b1);
    a = accept(srv, NULL, NULL);
    close(a), close(c6);
    /* ::1 */
    c6 = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 one = sa6("::1", port);
    CHECK(connect(c6, (void *)&one, sizeof one) == 0, "AF_INET6 client to [::1]:%d", port);
    nl = sizeof n;
    getpeername(c6, (void *)&n, &nl);
    nl = sizeof n;
    struct sockaddr_storage me;
    socklen_t ml = sizeof me;
    getsockname(c6, (void *)&me, &ml);
    CHECK(strstr(name(&n, b1, sizeof b1), "[::1]") && strstr(name(&me, b2, sizeof b2), "[::1]"), "its peer %s, its name %s", b1, b2);
    nl = sizeof n;
    a = accept(srv, (void *)&n, &nl);
    printf("     (the listener sees %s; Linux would say [::1])\n", name(&n, b1, sizeof b1));
    close(a), close(c6);
    /* a real IPv6 destination: no route */
    c6 = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 far = sa6("2001:db8::1", 80);
    int r = connect(c6, (void *)&far, sizeof far);
    CHECK(r < 0 && errno == ENETUNREACH, "connect [2001:db8::1]:80: %s", r ? strerror(errno) : "connected?!");
    close(c6);
    struct sockaddr_in6 notmine = sa6("2001:db8::2", 0);
    int u = socket(AF_INET6, SOCK_DGRAM, 0);
    r = bind(u, (void *)&notmine, sizeof notmine);
    CHECK(r < 0 && errno == EADDRNOTAVAIL, "bind [2001:db8::2]: %s", r ? strerror(errno) : "bound?!");
    close(u);
    /* UDP over ::1 */
    int ur = socket(AF_INET6, SOCK_DGRAM, 0), us = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 o = sa6("::1", 0);
    bind(ur, (void *)&o, sizeof o);
    nl = sizeof n;
    getsockname(ur, (void *)&n, &nl);
    CHECK(strstr(name(&n, b1, sizeof b1), "[::1]"), "UDP bound to %s", b1);
    sendto(us, "hi", 2, 0, (void *)&n, nl);
    char buf[8];
    struct sockaddr_storage from;
    socklen_t fl = sizeof from;
    r = recvfrom(ur, buf, sizeof buf, 0, (void *)&from, &fl);
    CHECK(r == 2 && strstr(name(&from, b1, sizeof b1), "[::1]"), "UDP datagram from %s", b1);
    close(ur), close(us);
    /* sshd: [::]:N with V6ONLY next to 0.0.0.0:N */
    int s6 = socket(AF_INET6, SOCK_STREAM, 0), s4 = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on);
    struct sockaddr_in6 a6 = sa6("::", 0);
    CHECK(bind(s6, (void *)&a6, sizeof a6) == 0 && listen(s6, 4) == 0, "V6ONLY [::] listener");
    struct sockaddr_in a4 = {.sin_family = AF_INET, .sin_port = htons(port + 1)};
    r = bind(s4, (void *)&a4, sizeof a4);
    CHECK(r == 0, "0.0.0.0:%d next to it: %s", port + 1, r ? strerror(errno) : "ok");
    close(s6), close(s4);
    /* accept on such a socket that never listened: EINVAL, at once */
    s6 = socket(AF_INET6, SOCK_STREAM, 0);
    setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on);
    bind(s6, (void *)&a6, sizeof a6);
    r = accept(s6, NULL, NULL);
    CHECK(r < 0 && errno == EINVAL, "accept on a V6ONLY [::] socket that never listened: %s",
          r < 0 ? strerror(errno) : "accepted?!");
    close(s6);
    /* ssh -L localhost:N: 127.0.0.1:N, then [::1]:N with V6ONLY */
    s4 = socket(AF_INET, SOCK_STREAM, 0);
    s6 = socket(AF_INET6, SOCK_STREAM, 0);
    setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on);
    struct sockaddr_in lo4 = {.sin_family = AF_INET, .sin_port = htons(port + 2), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in6 lo6 = sa6("::1", port + 2);
    int r4 = bind(s4, (void *)&lo4, sizeof lo4), r6 = bind(s6, (void *)&lo6, sizeof lo6);
    CHECK(r4 == 0 && r6 == 0, "ssh -L: 127.0.0.1:%d %s, [::1]:%d (V6ONLY) %s", port + 2, r4 ? strerror(errno) : "ok", port + 2, r6 ? strerror(errno) : "ok");
    close(s6), close(s4);
    /* Python's http.server: the first AI_PASSIVE result */
    struct addrinfo h = {.ai_flags = AI_PASSIVE, .ai_socktype = SOCK_STREAM}, *res;
    getaddrinfo(NULL, "0", &h, &res);
    int ps = socket(res->ai_family, res->ai_socktype, 0);
    CHECK(ps >= 0 && bind(ps, res->ai_addr, res->ai_addrlen) == 0, "AI_PASSIVE's first (%s) binds", res->ai_family == AF_INET6 ? "AF_INET6" : "AF_INET");
    close(ps);
    freeaddrinfo(res);
    printf("gv6: %s (%d failed)\n", fails ? "FAILED" : "all ok", fails);
    return fails != 0;
}
