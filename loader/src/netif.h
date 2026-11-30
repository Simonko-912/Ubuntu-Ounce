/* SPDX-License-Identifier: MIT
 *
 * The network model (netif.c): the interfaces, addresses and routes that
 * Linux programs see, made from what the platform says of the network it is
 * on (kplat_net_read: nifm on the console, the PC's own network or a
 * fixture file under qemu). One snapshot answers netlink (netlink.c), the
 * interface ioctls, /proc/net, /sys/class/net and /etc/resolv.conf, so they
 * always agree.
 *
 * The interfaces never change: lo (1), wlan0 (2) and eth0 (3, the dock's
 * LAN, down unless the platform says the network is wired). Only their
 * state does. IPv6 has ::1 on lo and nothing else: the console's bsd:u has
 * no AF_INET6, and sock.c makes AF_INET6 sockets behave as Linux does with
 * no IPv6 route (glibc's check_pf takes any other IPv6 address, link-local
 * included, as "this host has IPv6").
 */
#pragma once
#include "kernel.h"

/* What the platform knows of its network. Addresses are IPv4, in network
 * order. */
typedef struct {
    int connected;          /* it has an address */
    int wired;              /* through eth0 (the dock's LAN), not Wi-Fi */
    uint32_t addr, mask, gw;    /* gw 0: no default route */
    int mtu;                /* 0: the link's default */
    int signal;             /* Wi-Fi bars, 0..3; -1: unknown */
    int ndns;
    char dns[3][48];        /* name servers, as resolv.conf names them */
} kplat_netinfo;

/* Fills *out: 0, or -1 when the platform cannot tell (nothing is changed
 * then). Called without k_lock: it may make IPC calls (nifm). */
int kplat_net_read(kplat_netinfo *out);

/* Linux's interface values (if.h, if_arp.h, rtnetlink.h) the model keeps. */
enum {
    NETIF_LO = 1, NETIF_WLAN = 2, NETIF_ETH = 3, NETIF_NLINKS = 3,
    NETIF_ARPHRD_ETHER = 1, NETIF_ARPHRD_LOOPBACK = 772,
    NETIF_IFF_UP = 0x1, NETIF_IFF_BROADCAST = 0x2, NETIF_IFF_LOOPBACK = 0x8, NETIF_IFF_RUNNING = 0x40,
    NETIF_IFF_MULTICAST = 0x1000, NETIF_IFF_LOWER_UP = 0x10000,
    NETIF_OPER_UNKNOWN = 0, NETIF_OPER_DOWN = 2, NETIF_OPER_UP = 6,
    NETIF_RT_TABLE_MAIN = 254, NETIF_RT_TABLE_LOCAL = 255,
    NETIF_RTPROT_KERNEL = 2, NETIF_RTPROT_DHCP = 16,
    NETIF_SCOPE_UNIVERSE = 0, NETIF_SCOPE_LINK = 253, NETIF_SCOPE_HOST = 254,
    NETIF_RTN_UNICAST = 1, NETIF_RTN_LOCAL = 2, NETIF_RTN_BROADCAST = 3,
};

typedef struct {
    char name[16];
    int index, type;        /* NETIF_ARPHRD_* */
    uint32_t flags;         /* NETIF_IFF_*: RUNNING and LOWER_UP only with a carrier */
    int mtu, carrier, oper, wireless;
    uint8_t mac[6];
    uint32_t carrier_changes;
    /* The loader's own counters: what Linux programs sent and received
     * through this link (sock.c), not the console's whole traffic. */
    uint64_t rx_bytes, rx_packets, tx_bytes, tx_packets;
} netif_link;

typedef struct {
    int family, index, prefix, scope;   /* family: LX_AF_INET or LX_AF_INET6 */
    uint8_t addr[16], brd[4];
    int has_brd;
} netif_addr;

typedef struct {
    int family, index, dst_len, table, proto, scope, type, metric;
    uint8_t dst[16], gw[16], src[16];
    int has_gw, has_src;
} netif_route;

#define NETIF_MAX_ADDRS 8
#define NETIF_MAX_ROUTES 16

typedef struct {
    uint64_t gen;           /* changes whenever the rest does */
    netif_link link[NETIF_NLINKS];  /* link[i].index == i + 1 */
    netif_addr addr[NETIF_MAX_ADDRS];
    int naddr;
    netif_route route[NETIF_MAX_ROUTES];
    int nroute;
    kplat_netinfo info;     /* what it was made from */
} netif_state;

/* The current model (k_lock held, and kept: this never waits). When the
 * snapshot is old, the service thread is asked to read the platform again,
 * and this caller still gets the old one: the change shows from the next
 * look on (netif.c says why: no system call waits for nifm). */
const netif_state *netif_now(void);
const netif_link *netif_link_by_index(const netif_state *st, int index);
const netif_link *netif_link_by_name(const netif_state *st, const char *name);
/* The first IPv4 address of a link, or NULL. */
const netif_addr *netif_v4_of(const netif_state *st, int index);

/* SIOCGIF* and the other interface ioctls, on any socket (Linux's
 * sock_ioctl does them for every family): -LX_ENOTTY when req is not one. */
long netif_ioctl(unsigned long req, uint64_t arg);

/* sock.c's counters: a guest's bytes over the loopback or the network. */
void netif_count(int loopback, int tx, size_t bytes);

/* net_init (sock.c): the first snapshot, /proc/net, /sys/class/net and
 * /etc/resolv.conf. */
void netif_init(void);

/* A netlink socket subscribed to a group (delta 1), or no longer (-1):
 * while any is, the model is read again every few seconds, so that its
 * changes reach them (netlink.c's events, through sock.c's nl_broadcast).
 * k_lock held. */
void netif_watch(int delta);

/* ---- netlink.c: NETLINK_ROUTE ------------------------------------------- */

/* A datagram from the kernel is at most this big: glibc's __check_pf reads
 * 4096 bytes at a time and gives up on MSG_TRUNC. */
#define NL_DGRAM_MAX 4096

typedef void (*nl_emit_fn)(void *ctx, const void *dgram, size_t len);
/* The requests a NETLINK_ROUTE socket with port id pid sent: every one is
 * answered at once, through emit, one datagram at a time. strict: the
 * socket set NETLINK_GET_STRICT_CHK (dumps then honour their filters). 0,
 * or -errno. */
int nl_route_request(uint32_t pid, int strict, const void *buf, size_t len, nl_emit_fn emit, void *ctx);
/* Every request answered with the error err (NETLINK_SOCK_DIAG: a kernel
 * without its modules answers ENOENT). */
int nl_refuse_request(uint32_t pid, int err, const void *buf, size_t len, nl_emit_fn emit, void *ctx);
/* The model changed from old to cur: RTM_NEW* and RTM_DEL* to the groups
 * that watch them (k_lock held). */
void nl_route_changed(const netif_state *old, const netif_state *cur);

/* sock.c: a kernel message to every NETLINK_ROUTE socket in group (1..32). */
void nl_broadcast(int group, const void *msg, size_t len);
/* sock.c: /proc/net/{tcp,tcp6,udp,udp6,unix,raw,icmp} as text (malloc'd). */
enum { SOCK_TABLE_TCP, SOCK_TABLE_TCP6, SOCK_TABLE_UDP, SOCK_TABLE_UDP6, SOCK_TABLE_UNIX, SOCK_TABLE_RAW,
       SOCK_TABLE_ICMP };
int sock_table(int which, char **out, size_t *len);
