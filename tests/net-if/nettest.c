/* SPDX-License-Identifier: MIT
 *
 * nettest: the network-interface calls Linux programs make, checked against
 * the model under the fixture net-if/console.net (lo 127.0.0.1/8 and ::1,
 * wlan0 192.0.2.191/24 via 192.0.2.1, eth0 down): getifaddrs, the SIOCGIF*
 * ioctls on AF_UNIX and AF_NETLINK sockets, and NETLINK_ROUTE the ways
 * iproute2, GLib and Qt use it. One line per check, "ok" or "FAIL", then a
 * summary. Built by tests/net-if-test.sh against Ubuntu's glibc. Linux's
 * wireless.h clashes with glibc's net/if.h, so iwreq is spelled out. */
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#define SIOCGIWMODE 0x8B07
#define IW_MODE_INFRA 2
struct iwreq { union { char ifrn_name[16]; } ifr_ifrn; union { unsigned mode; char pad[16]; } u; };
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...) do { int c_ = (cond); printf("%s ", c_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); if (!c_) fails++; } while (0)

static void t_getifaddrs(void)
{
    struct ifaddrs *ifa;
    int r = getifaddrs(&ifa);
    CHECK(r == 0, "getifaddrs: %d (errno %d)", r, r ? errno : 0);
    if (r)
        return;
    int seen_v4 = 0, seen_lo = 0, seen_packet = 0;
    for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
        char buf[64] = "-";
        int fam = p->ifa_addr ? p->ifa_addr->sa_family : -1;
        if (fam == AF_INET)
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, buf, sizeof(buf));
        else if (fam == AF_INET6)
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr, buf, sizeof(buf));
        printf("     ifaddr %-6s family %2d flags %#x %s\n", p->ifa_name, fam, p->ifa_flags, buf);
        if (fam == AF_INET && !strcmp(p->ifa_name, "wlan0") && !strcmp(buf, "192.0.2.191"))
            seen_v4 = 1;
        if (fam == AF_INET6 && !strcmp(p->ifa_name, "lo") && !strcmp(buf, "::1"))
            seen_lo = 1;
        if (fam == AF_PACKET)
            seen_packet++;
    }
    CHECK(seen_v4 && seen_lo && seen_packet == 3, "getifaddrs lists wlan0 192.0.2.191, lo ::1 and 3 links");
    freeifaddrs(ifa);
}

static void t_ioctls(int fd, const char *what)
{
    struct ifreq r;
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "wlan0");
    CHECK(ioctl(fd, SIOCGIFINDEX, &r) == 0 && r.ifr_ifindex == 2, "%s: SIOCGIFINDEX wlan0 = %d", what, r.ifr_ifindex);
    CHECK(ioctl(fd, SIOCGIFFLAGS, &r) == 0 && (r.ifr_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING),
          "%s: SIOCGIFFLAGS wlan0 = %#x", what, (unsigned)(unsigned short)r.ifr_flags);
    char b[32] = "";
    int ok = ioctl(fd, SIOCGIFADDR, &r) == 0;
    inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_addr)->sin_addr, b, sizeof(b));
    CHECK(ok && !strcmp(b, "192.0.2.191"), "%s: SIOCGIFADDR wlan0 = %s", what, b);
    ok = ioctl(fd, SIOCGIFNETMASK, &r) == 0;
    inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_netmask)->sin_addr, b, sizeof(b));
    CHECK(ok && !strcmp(b, "255.255.255.0"), "%s: SIOCGIFNETMASK wlan0 = %s", what, b);
    ok = ioctl(fd, SIOCGIFMTU, &r) == 0;
    CHECK(ok && r.ifr_mtu == 1400, "%s: SIOCGIFMTU wlan0 = %d", what, r.ifr_mtu);
    ok = ioctl(fd, SIOCGIFHWADDR, &r) == 0;
    CHECK(ok && r.ifr_hwaddr.sa_family == 1 && (unsigned char)r.ifr_hwaddr.sa_data[0] == 0x02,
          "%s: SIOCGIFHWADDR wlan0 family %d", what, r.ifr_hwaddr.sa_family);
    struct iwreq w;
    memset(&w, 0, sizeof(w));
    strcpy(w.ifr_name, "wlan0");
    CHECK(ioctl(fd, SIOCGIWMODE, &w) == 0 && w.u.mode == IW_MODE_INFRA, "%s: SIOCGIWMODE wlan0 (Qt's Wi-Fi test)", what);
    strcpy(w.ifr_name, "eth0");
    CHECK(ioctl(fd, SIOCGIWMODE, &w) < 0, "%s: SIOCGIWMODE eth0 fails (errno %d)", what, errno);
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "eth0");
    CHECK(ioctl(fd, SIOCGIFADDR, &r) < 0 && errno == EADDRNOTAVAIL, "%s: SIOCGIFADDR eth0: EADDRNOTAVAIL", what);
    strcpy(r.ifr_name, "nope0");
    CHECK(ioctl(fd, SIOCGIFFLAGS, &r) < 0 && errno == ENODEV, "%s: SIOCGIFFLAGS nope0: ENODEV", what);
    r.ifr_ifindex = 1;
    CHECK(ioctl(fd, SIOCGIFNAME, &r) == 0 && !strcmp(r.ifr_name, "lo"), "%s: SIOCGIFNAME 1 = %s", what, r.ifr_name);
    struct ifconf c = {0};
    CHECK(ioctl(fd, SIOCGIFCONF, &c) == 0 && c.ifc_len == 2 * (int)sizeof(struct ifreq),
          "%s: SIOCGIFCONF without a buffer: %d bytes needed", what, c.ifc_len);
    struct ifreq list[8];
    c.ifc_len = sizeof(list);
    c.ifc_req = list;
    CHECK(ioctl(fd, SIOCGIFCONF, &c) == 0 && c.ifc_len == 2 * (int)sizeof(struct ifreq) &&
              !strcmp(list[1].ifr_name, "wlan0"),
          "%s: SIOCGIFCONF: lo and wlan0", what);
    strcpy(r.ifr_name, "wlan0");
    r.ifr_flags = 0;
    CHECK(ioctl(fd, SIOCSIFFLAGS, &r) < 0 && errno == EPERM, "%s: SIOCSIFFLAGS: EPERM (errno %d)", what, errno);
}

/* One request; the reply datagrams, sized the iproute2 way (MSG_PEEK|MSG_TRUNC). */
static int nl_talk(int fd, void *req, size_t len, int (*each)(struct nlmsghdr *, void *), void *arg)
{
    if (send(fd, req, len, 0) != (ssize_t)len)
        return -1;
    for (;;) {
        char peek[1];
        struct iovec iov0 = {peek, 0};
        struct sockaddr_nl from;
        struct msghdr m0 = {&from, sizeof(from), &iov0, 1, NULL, 0, 0};
        ssize_t need = recvmsg(fd, &m0, MSG_PEEK | MSG_TRUNC);
        if (need <= 0)
            return -2;
        char *buf = malloc((size_t)need);
        struct iovec iov = {buf, (size_t)need};
        struct msghdr m = {&from, sizeof(from), &iov, 1, NULL, 0, 0};
        ssize_t n = recvmsg(fd, &m, 0);
        if (n != need || m.msg_namelen != sizeof(from) || from.nl_pid != 0 || (m.msg_flags & MSG_TRUNC)) {
            free(buf);
            return -3;
        }
        for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
            int r = each(h, arg);
            if (r) {
                free(buf);
                return r;
            }
        }
        free(buf);
    }
}

struct routes { int count, dflt, done, err; unsigned pid, seq; int bad_hdr; };

static int on_route(struct nlmsghdr *h, void *arg)
{
    struct routes *r = arg;
    if (h->nlmsg_pid != r->pid || h->nlmsg_seq != r->seq)
        r->bad_hdr++;
    if (h->nlmsg_type == NLMSG_DONE) {
        r->done = h->nlmsg_len >= NLMSG_LENGTH(sizeof(int)) ? 1 : -1;
        return 1;
    }
    if (h->nlmsg_type == NLMSG_ERROR) {
        r->err = ((struct nlmsgerr *)NLMSG_DATA(h))->error;
        return 1;
    }
    if (h->nlmsg_type == RTM_NEWROUTE) {
        struct rtmsg *m = NLMSG_DATA(h);
        r->count++;
        int has_oif = 0;
        int len = (int)RTM_PAYLOAD(h);
        for (struct rtattr *a = RTM_RTA(m); RTA_OK(a, len); a = RTA_NEXT(a, len))
            if (a->rta_type == RTA_OIF)
                has_oif = 1;
        if (m->rtm_dst_len == 0 && m->rtm_table == RT_TABLE_MAIN && has_oif)
            r->dflt++;
        if (!(h->nlmsg_flags & NLM_F_MULTI) && r->seq != 7)   /* dumps are multipart */
            r->bad_hdr++;
        if (r->seq == 7)
            return 1;   /* the single answer of a lookup */
    }
    return 0;
}

static void t_netlink(void)
{
    int a = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_AUDIT);
    CHECK(a < 0 && errno == EPROTONOSUPPORT, "NETLINK_AUDIT: EPROTONOSUPPORT (libaudit: not in kernel), errno %d", errno);
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    CHECK(fd >= 0, "socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)");
    int sz = 32768;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0, "SO_SNDBUF (iproute2 needs it)");
    sz = 1 << 20;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0, "SO_RCVBUF");
    int one = 1;
    CHECK(setsockopt(fd, SOL_NETLINK, NETLINK_EXT_ACK, &one, sizeof(one)) == 0, "NETLINK_EXT_ACK accepted");
    struct sockaddr_nl sa = {AF_NETLINK, 0, 0, RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE};
    CHECK(bind(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0, "bind (groups IPV4_ROUTE|IPV6_ROUTE)");
    struct sockaddr_nl k = {AF_NETLINK, 0, 0, 0};
    CHECK(connect(fd, (struct sockaddr *)&k, sizeof(k)) == 0, "connect to the kernel (iproute2)");
    struct sockaddr_nl me;
    socklen_t ml = sizeof(me);
    CHECK(getsockname(fd, (struct sockaddr *)&me, &ml) == 0 && ml == sizeof(me) && me.nl_family == AF_NETLINK &&
              me.nl_pid == (unsigned)getpid() && me.nl_groups == (RTMGRP_IPV4_ROUTE | RTMGRP_IPV6_ROUTE),
          "getsockname: 12 bytes, nl_pid %u (the pid %d), groups %#x", me.nl_pid, getpid(), me.nl_groups);
    int fd2 = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE);   /* Qt's kind: unbound, SOCK_DGRAM */
    struct sockaddr_nl me2 = {0};
    socklen_t ml2 = sizeof(me2);
    struct { struct nlmsghdr h; struct rtmsg r; } dq;
    memset(&dq, 0, sizeof(dq));
    dq.h.nlmsg_len = sizeof(dq);
    dq.h.nlmsg_type = RTM_GETROUTE;
    dq.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    dq.h.nlmsg_seq = 42;
    struct routes rr = {0};
    rr.seq = 42;
    rr.pid = me.nl_pid;
    int t = nl_talk(fd, &dq, sizeof(dq), on_route, &rr);
    CHECK(t == 1 && rr.done == 1 && rr.count >= 2 && rr.dflt == 1 && !rr.bad_hdr,
          "RTM_GETROUTE dump (GLib's request): %d routes, %d default, DONE %d, bad headers %d", rr.count, rr.dflt,
          rr.done, rr.bad_hdr);
    /* GLib's can_reach: RTM_GETROUTE for one destination */
    struct { struct nlmsghdr h; struct rtmsg r; char buf[64]; } gq;
    memset(&gq, 0, sizeof(gq));
    gq.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
    gq.h.nlmsg_type = RTM_GETROUTE;
    gq.h.nlmsg_flags = NLM_F_REQUEST;
    gq.h.nlmsg_seq = 7;
    gq.r.rtm_family = AF_INET;
    gq.r.rtm_dst_len = 32;
    gq.r.rtm_flags = RTM_F_FIB_MATCH;
    struct rtattr *ra = (struct rtattr *)((char *)&gq + NLMSG_ALIGN(gq.h.nlmsg_len));
    ra->rta_type = RTA_DST;
    ra->rta_len = RTA_LENGTH(4);
    inet_pton(AF_INET, "1.1.1.1", RTA_DATA(ra));
    gq.h.nlmsg_len = NLMSG_ALIGN(gq.h.nlmsg_len) + ra->rta_len;
    memset(&rr, 0, sizeof(rr));
    rr.seq = 7;
    rr.pid = me.nl_pid;
    t = nl_talk(fd, &gq, gq.h.nlmsg_len, on_route, &rr);
    CHECK(t == 1 && rr.count == 1 && rr.dflt == 1, "route get 1.1.1.1 (FIB_MATCH): the default route");
    gq.r.rtm_family = AF_INET6;
    gq.r.rtm_dst_len = 128;
    ra->rta_len = RTA_LENGTH(16);
    inet_pton(AF_INET6, "2001:db8::1", RTA_DATA(ra));
    gq.h.nlmsg_len = NLMSG_ALIGN(NLMSG_LENGTH(sizeof(struct rtmsg))) + ra->rta_len;
    memset(&rr, 0, sizeof(rr));
    rr.seq = 7;
    rr.pid = me.nl_pid;
    t = nl_talk(fd, &gq, gq.h.nlmsg_len, on_route, &rr);
    CHECK(t == 1 && rr.err == -ENETUNREACH, "route get 2001:db8::1: ENETUNREACH (no IPv6 route), %d", rr.err);
    /* a change: refused */
    struct { struct nlmsghdr h; struct ifaddrmsg a; } nq;
    memset(&nq, 0, sizeof(nq));
    nq.h.nlmsg_len = sizeof(nq);
    nq.h.nlmsg_type = RTM_NEWADDR;
    nq.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE;
    nq.h.nlmsg_seq = 9;
    memset(&rr, 0, sizeof(rr));
    rr.seq = 9;
    rr.pid = me.nl_pid;
    t = nl_talk(fd, &nq, sizeof(nq), on_route, &rr);
    CHECK(t == 1 && rr.err == -EPERM, "RTM_NEWADDR: EPERM (%d)", rr.err);
    /* Qt: an unbound SOCK_DGRAM socket, send() then recv() */
    struct { struct nlmsghdr h; struct ifinfomsg i; } lq;
    memset(&lq, 0, sizeof(lq));
    lq.h.nlmsg_len = sizeof(lq);
    lq.h.nlmsg_type = RTM_GETLINK;
    lq.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    CHECK(send(fd2, &lq, sizeof(lq), 0) == sizeof(lq), "Qt: send on an unbound SOCK_DGRAM socket");
    getsockname(fd2, (struct sockaddr *)&me2, &ml2);
    CHECK(me2.nl_pid != 0 && me2.nl_pid != me.nl_pid, "the second socket's port id %d is its own", (int)me2.nl_pid);
    char buf[8192];
    int links = 0, multi = 1, done = 0;
    while (!done) {
        ssize_t n = recv(fd2, buf, sizeof(buf), 0);
        if (n <= 0)
            break;
        for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
            if (!(h->nlmsg_flags & NLM_F_MULTI))
                multi = 0;
            if (h->nlmsg_type == NLMSG_DONE)
                done = 1;
            else if (h->nlmsg_type == RTM_NEWLINK)
                links++;
        }
    }
    CHECK(done && links == 3 && multi, "Qt's RTM_GETLINK dump: %d links, all NLM_F_MULTI %d", links, multi);
    close(fd2);
    close(fd);
}

int main(void)
{
    t_getifaddrs();
    unsigned i = if_nametoindex("wlan0");
    char n[IF_NAMESIZE] = "";
    CHECK(i == 2 && if_indextoname(3, n) && !strcmp(n, "eth0"), "if_nametoindex(wlan0) = %u, if_indextoname(3) = %s", i, n);
    int u = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);   /* glibc's __opensock tries AF_UNIX first */
    t_ioctls(u, "AF_UNIX");
    close(u);
    int nl = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE);   /* Qt asks SIOCGIWMODE on its netlink socket */
    t_ioctls(nl, "AF_NETLINK");
    close(nl);
    t_netlink();
    printf("nettest: %s (%d failed)\n", fails ? "FAILED" : "all ok", fails);
    return fails != 0;
}
