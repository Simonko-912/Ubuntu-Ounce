/* SPDX-License-Identifier: MIT
 *
 * gnet: glibc's own network-interface calls, as Ubuntu's programs make them,
 * printed in a stable form for tests/net-if-test.sh to compare with the
 * fixture (net-if/console.net). Built there against Ubuntu's glibc. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *ntop(const struct sockaddr *sa, char *b, size_t n)
{
    if (!sa) return "-";
    if (sa->sa_family == AF_INET) return inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr, b, n);
    if (sa->sa_family == AF_INET6) return inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)sa)->sin6_addr, b, n);
    if (sa->sa_family == AF_PACKET) {
        const struct sockaddr_ll *l = (const void *)sa;
        size_t o = 0;
        for (int i = 0; i < l->sll_halen && o + 3 < n; i++) o += snprintf(b + o, n - o, i ? ":%02x" : "%02x", l->sll_addr[i]);
        if (!l->sll_halen) snprintf(b, n, "(none)");
        return b;
    }
    snprintf(b, n, "family%d", sa->sa_family);
    return b;
}

int main(int argc, char **argv)
{
    struct ifaddrs *ifa;
    if (getifaddrs(&ifa)) { printf("getifaddrs: error %d\n", errno); }
    else {
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            char a[64], m[64], d[64];
            int fam = p->ifa_addr ? p->ifa_addr->sa_family : -1;
            printf("ifaddr %s %s %s mask %s %s %s flags %#x\n", p->ifa_name,
                   fam == AF_PACKET ? "packet" : fam == AF_INET ? "inet" : fam == AF_INET6 ? "inet6" : "?",
                   ntop(p->ifa_addr, a, sizeof a), ntop(p->ifa_netmask, m, sizeof m),
                   (p->ifa_flags & IFF_BROADCAST) ? "brd" : "dst", ntop(p->ifa_broadaddr, d, sizeof d), p->ifa_flags);
        }
        freeifaddrs(ifa);
    }
    struct if_nameindex *ni = if_nameindex();
    if (!ni) printf("if_nameindex: error %d\n", errno);
    else { for (struct if_nameindex *q = ni; q->if_index; q++) printf("nameindex %u %s\n", q->if_index, q->if_name); if_freenameindex(ni); }
    printf("nametoindex lo %u wlan0 %u nope0 %u\n", if_nametoindex("lo"), if_nametoindex("wlan0"), if_nametoindex("nope0"));
    char n[IF_NAMESIZE];
    printf("indextoname 2 %s\n", if_indextoname(2, n) ? n : "(error)");
    /* getaddrinfo with AI_ADDRCONFIG: what the model's addresses allow */
    const char *names[] = {"localhost", "::1", "127.0.0.1", NULL};
    for (int i = 0; names[i]; i++) {
        struct addrinfo h = {0}, *r;
        h.ai_flags = AI_ADDRCONFIG;
        h.ai_socktype = SOCK_STREAM;
        int e = getaddrinfo(names[i], "80", &h, &r);
        printf("gai(ADDRCONFIG) %s:", names[i]);
        if (e) printf(" %s", gai_strerror(e));
        else { for (struct addrinfo *q = r; q; q = q->ai_next) { char b[64]; printf(" %s", ntop(q->ai_addr, b, sizeof b)); } freeaddrinfo(r); }
        printf("\n");
    }
    /* AF_INET6 sockets */
    int s6 = socket(AF_INET6, SOCK_DGRAM, 0);
    printf("socket(AF_INET6, DGRAM): %s\n", s6 >= 0 ? "ok" : strerror(errno));
    if (s6 >= 0) {
        struct sockaddr_in6 a = {.sin6_family = AF_INET6};
        printf("bind([::]:0): %s\n", bind(s6, (void *)&a, sizeof a) ? strerror(errno) : "ok");
        close(s6);
    }
    return 0;
}
