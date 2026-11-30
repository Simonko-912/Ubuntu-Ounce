/* SPDX-License-Identifier: MIT
 *
 * NETLINK_ROUTE: the answers a Linux kernel gives to "ip", glibc's
 * getifaddrs and if_nameindex, GLib's network monitor and the rest, made
 * from the network model (netif.c). sock.c holds the sockets (port ids,
 * groups, queues); this file only turns requests into answers, and model
 * changes into events.
 *
 * What the readers need, checked against their sources: every request gets
 * an answer, so no reader waits for ever; a dump ends with NLMSG_DONE; each
 * message carries the requester's sequence number and port id (glibc's
 * getifaddrs and iproute2 drop others); a datagram is never longer than
 * NL_DGRAM_MAX (glibc's __check_pf reads 4096 bytes and gives up on
 * MSG_TRUNC), and never shorter than a header (glibc's
 * __netlink_assert_response calls __libc_fatal on that).
 */
#include "netif.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Linux's rtnetlink values ------------------------------------------ */
enum {
    NLMSG_NOOP = 1, NLMSG_ERROR = 2, NLMSG_DONE = 3,
    NLM_F_REQUEST = 1, NLM_F_MULTI = 2, NLM_F_ACK = 4, NLM_F_ROOT = 0x100, NLM_F_MATCH = 0x200,
    NLM_F_DUMP = 0x300, NLM_F_CAPPED = 0x100,
    RTM_NEWLINK = 16, RTM_DELLINK = 17, RTM_GETLINK = 18, RTM_NEWADDR = 20, RTM_DELADDR = 21, RTM_GETADDR = 22,
    RTM_NEWROUTE = 24, RTM_DELROUTE = 25, RTM_GETROUTE = 26, RTM_GETNEIGH = 30, RTM_NEWRULE = 32,
    RTM_GETRULE = 34, RTM_GETQDISC = 38, RTM_GETTCLASS = 42, RTM_GETTFILTER = 46, RTM_GETACTION = 50,
    RTM_GETMULTICAST = 58, RTM_GETANYCAST = 62, RTM_GETNEIGHTBL = 66, RTM_GETADDRLABEL = 74, RTM_GETDCB = 78,
    RTM_GETNETCONF = 82, RTM_GETMDB = 86, RTM_GETNSID = 90, RTM_GETSTATS = 94, RTM_GETCHAIN = 102,
    RTM_GETNEXTHOP = 106, RTM_GETLINKPROP = 110, RTM_GETVLAN = 114, RTM_GETNEXTHOPBUCKET = 118,
    RTM_GETTUNNEL = 122, RTM_MAX_TYPE = 127,
    IFLA_ADDRESS = 1, IFLA_BROADCAST = 2, IFLA_IFNAME = 3, IFLA_MTU = 4, IFLA_QDISC = 6, IFLA_STATS = 7,
    IFLA_TXQLEN = 13, IFLA_MAP = 14, IFLA_OPERSTATE = 16, IFLA_LINKMODE = 17, IFLA_STATS64 = 23,
    IFLA_GROUP = 27, IFLA_PROMISCUITY = 30, IFLA_NUM_TX_QUEUES = 31, IFLA_NUM_RX_QUEUES = 32,
    IFLA_CARRIER = 33, IFLA_CARRIER_CHANGES = 35, IFLA_PROTO_DOWN = 39, IFLA_GSO_MAX_SEGS = 40,
    IFLA_GSO_MAX_SIZE = 41, IFLA_MIN_MTU = 50, IFLA_MAX_MTU = 51, IFLA_PERM_ADDRESS = 54,
    IFA_ADDRESS = 1, IFA_LOCAL = 2, IFA_LABEL = 3, IFA_BROADCAST = 4, IFA_CACHEINFO = 6, IFA_FLAGS = 8,
    IFA_F_NOPREFIXROUTE = 0x200, IFA_F_PERMANENT = 0x80,
    RTA_DST = 1, RTA_OIF = 4, RTA_GATEWAY = 5, RTA_PRIORITY = 6, RTA_PREFSRC = 7, RTA_TABLE = 15,
    RTA_PREF = 20, RTA_UID = 25,
    RTM_F_CLONED = 0x200, RTM_F_LOOKUP_TABLE = 0x1000, RTM_F_FIB_MATCH = 0x2000,
    RT_TABLE_UNSPEC = 0, RT_TABLE_COMPAT = 252, RT_TABLE_DEFAULT = 253,
    FRA_PRIORITY = 6, FRA_TABLE = 15, FRA_PROTOCOL = 21, FR_ACT_TO_TBL = 1,
    /* the multicast groups */
    RTNLGRP_LINK = 1, RTNLGRP_IPV4_IFADDR = 5, RTNLGRP_IPV4_ROUTE = 7, RTNLGRP_IPV6_IFADDR = 9,
    RTNLGRP_IPV6_ROUTE = 11,
};

typedef struct { uint32_t len; uint16_t type, flags; uint32_t seq, pid; } nlhdr;
typedef struct { uint8_t family, pad; uint16_t type; int32_t index; uint32_t flags, change; } ifinfomsg;
typedef struct { uint8_t family, prefixlen, flags, scope; uint32_t index; } ifaddrmsg;
typedef struct { uint8_t family, dst_len, src_len, tos, table, protocol, scope, type; uint32_t flags; } rtmsg;
typedef struct { uint8_t family, dst_len, src_len, tos, table, res1, res2, action; uint32_t flags; } fibrulehdr;
typedef struct { uint16_t len, type; } rtattr;

#define NL_ALIGN(n) (((n) + 3u) & ~3u)

static int alen(int family) { return family == LX_AF_INET ? 4 : 16; }

/* ---- building datagrams --------------------------------------------------- */

typedef struct {
    uint8_t buf[NL_DGRAM_MAX];
    size_t used;
    nl_emit_fn emit;
    void *ctx;
    uint8_t msg[1024];      /* the message being built */
    size_t mlen;
} out_t;

static void flush(out_t *o)
{
    if (o->used) {
        o->emit(o->ctx, o->buf, o->used);
        o->used = 0;
    }
}

static void m_begin(out_t *o, uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid, const void *fixed, size_t flen)
{
    nlhdr h = {0, type, flags, seq, pid};
    memset(o->msg, 0, sizeof(o->msg));
    memcpy(o->msg, &h, sizeof(h));
    memcpy(o->msg + sizeof(h), fixed, flen);
    o->mlen = NL_ALIGN(sizeof(h) + flen);
}

static void m_attr(out_t *o, uint16_t type, const void *data, size_t len)
{
    rtattr a = {(uint16_t)(4 + len), type};
    if (o->mlen + NL_ALIGN(4 + len) > sizeof(o->msg))
        return;
    memcpy(o->msg + o->mlen, &a, 4);
    memcpy(o->msg + o->mlen + 4, data, len);
    o->mlen += NL_ALIGN(4 + len);
}

static void m_u32(out_t *o, uint16_t type, uint32_t v) { m_attr(o, type, &v, 4); }
static void m_u8(out_t *o, uint16_t type, uint8_t v) { m_attr(o, type, &v, 1); }
static void m_str(out_t *o, uint16_t type, const char *s) { m_attr(o, type, s, strlen(s) + 1); }

/* Ends the message and adds it to the datagram (a full datagram goes first). */
static void m_end(out_t *o)
{
    uint32_t len = (uint32_t)o->mlen;
    memcpy(o->msg, &len, 4);
    if (o->used + o->mlen > sizeof(o->buf))
        flush(o);
    memcpy(o->buf + o->used, o->msg, o->mlen);
    o->used += o->mlen;
}

static void put_link(out_t *o, const netif_link *l, uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid)
{
    ifinfomsg m = {0, 0, (uint16_t)l->type, l->index, l->flags, type == RTM_NEWLINK && !seq ? 0xffffffffu : 0};
    int lo = l->type == NETIF_ARPHRD_LOOPBACK;
    m_begin(o, type, flags, seq, pid, &m, sizeof(m));
    m_str(o, IFLA_IFNAME, l->name);
    m_u32(o, IFLA_TXQLEN, 1000);
    m_u8(o, IFLA_OPERSTATE, (uint8_t)l->oper);
    m_u8(o, IFLA_LINKMODE, 0);
    m_u32(o, IFLA_MTU, (uint32_t)l->mtu);
    m_u32(o, IFLA_MIN_MTU, lo ? 0 : 68);
    m_u32(o, IFLA_MAX_MTU, lo ? 0 : 1500);
    m_u32(o, IFLA_GROUP, 0);
    m_u32(o, IFLA_PROMISCUITY, 0);
    m_u32(o, IFLA_NUM_TX_QUEUES, 1);
    m_u32(o, IFLA_GSO_MAX_SEGS, 65535);
    m_u32(o, IFLA_GSO_MAX_SIZE, 65536);
    m_u32(o, IFLA_NUM_RX_QUEUES, 1);
    m_u8(o, IFLA_CARRIER, (uint8_t)l->carrier);
    m_u32(o, IFLA_CARRIER_CHANGES, l->carrier_changes);
    m_u8(o, IFLA_PROTO_DOWN, 0);
    m_str(o, IFLA_QDISC, (l->flags & NETIF_IFF_UP) ? "noqueue" : "noop");
    uint8_t map[24] = {0};   /* struct rtnl_link_ifmap */
    m_attr(o, IFLA_MAP, map, sizeof(map));
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, zero[6] = {0};
    m_attr(o, IFLA_ADDRESS, l->mac, 6);
    m_attr(o, IFLA_BROADCAST, lo ? zero : bcast, 6);
    if (!lo)
        m_attr(o, IFLA_PERM_ADDRESS, l->mac, 6);
    /* struct rtnl_link_stats64 (25 counters) and rtnl_link_stats (24) */
    uint64_t st64[25] = {l->rx_packets, l->tx_packets, l->rx_bytes, l->tx_bytes};
    uint32_t st[24] = {(uint32_t)l->rx_packets, (uint32_t)l->tx_packets, (uint32_t)l->rx_bytes,
                       (uint32_t)l->tx_bytes};
    m_attr(o, IFLA_STATS64, st64, sizeof(st64));
    m_attr(o, IFLA_STATS, st, sizeof(st));
    m_end(o);
}

static void put_addr(out_t *o, const netif_state *s, const netif_addr *a, uint16_t type, uint16_t flags, uint32_t seq,
                     uint32_t pid)
{
    ifaddrmsg m = {(uint8_t)a->family, (uint8_t)a->prefix, IFA_F_PERMANENT, (uint8_t)a->scope, (uint32_t)a->index};
    m_begin(o, type, flags, seq, pid, &m, sizeof(m));
    m_attr(o, IFA_ADDRESS, a->addr, (size_t)alen(a->family));
    if (a->family == LX_AF_INET) {
        m_attr(o, IFA_LOCAL, a->addr, 4);
        if (a->has_brd)
            m_attr(o, IFA_BROADCAST, a->brd, 4);
        const netif_link *l = netif_link_by_index(s, a->index);
        m_str(o, IFA_LABEL, l ? l->name : "?");
    }
    m_u32(o, IFA_FLAGS, IFA_F_PERMANENT | (a->family == LX_AF_INET6 ? IFA_F_NOPREFIXROUTE : 0));
    uint32_t ci[4] = {0xffffffffu, 0xffffffffu, 100, 100};   /* preferred, valid (for ever), created, updated */
    m_attr(o, IFA_CACHEINFO, ci, sizeof(ci));
    m_end(o);
}

/* A route; for "ip route get", dst: the address asked about, which the
 * answer names as a host route (RTM_F_CLONED) unless the asker wants the
 * route itself (RTM_F_FIB_MATCH). */
static void put_route(out_t *o, const netif_route *r, uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid,
                      const uint8_t *dst, int uid)
{
    rtmsg m = {(uint8_t)r->family, (uint8_t)(dst ? alen(r->family) * 8 : r->dst_len), 0, 0,
               (uint8_t)(r->table > 255 ? RT_TABLE_COMPAT : r->table), (uint8_t)r->proto, (uint8_t)r->scope,
               (uint8_t)r->type, dst ? RTM_F_CLONED : 0};
    m_begin(o, type, flags, seq, pid, &m, sizeof(m));
    m_u32(o, RTA_TABLE, (uint32_t)r->table);
    if (dst)
        m_attr(o, RTA_DST, dst, (size_t)alen(r->family));
    else if (r->dst_len)
        m_attr(o, RTA_DST, r->dst, (size_t)alen(r->family));
    if (r->metric && !dst)
        m_u32(o, RTA_PRIORITY, (uint32_t)r->metric);
    if (r->has_src)
        m_attr(o, RTA_PREFSRC, r->src, (size_t)alen(r->family));
    if (r->has_gw)
        m_attr(o, RTA_GATEWAY, r->gw, (size_t)alen(r->family));
    m_u32(o, RTA_OIF, (uint32_t)r->index);
    if (r->family == LX_AF_INET6)
        m_u8(o, RTA_PREF, 0);
    if (dst && uid >= 0)
        m_u32(o, RTA_UID, (uint32_t)uid);
    m_end(o);
}

static void put_rule(out_t *o, int family, int prio, int table, uint32_t seq, uint32_t pid)
{
    fibrulehdr m = {(uint8_t)family, 0, 0, 0, (uint8_t)table, 0, 0, FR_ACT_TO_TBL, 0};
    m_begin(o, RTM_NEWRULE, NLM_F_MULTI, seq, pid, &m, sizeof(m));
    m_u32(o, FRA_TABLE, (uint32_t)table);
    if (prio)
        m_u32(o, FRA_PRIORITY, (uint32_t)prio);
    m_u8(o, FRA_PROTOCOL, NETIF_RTPROT_KERNEL);
    m_end(o);
}

static void put_done(out_t *o, uint32_t seq, uint32_t pid)
{
    int32_t zero = 0;
    m_begin(o, NLMSG_DONE, NLM_F_MULTI, seq, pid, &zero, 4);
    m_end(o);
}

/* NLMSG_ERROR: an error, or (err 0) the acknowledgement. It carries the
 * request's header, and for an error its payload too (as Linux without
 * NETLINK_CAP_ACK), cut to what one message holds. */
static void put_error(out_t *o, const nlhdr *req, const uint8_t *payload, size_t plen, int err, uint32_t pid)
{
    uint8_t tmp[4 + sizeof(nlhdr) + 512];
    size_t extra = err ? plen : 0;
    if (extra > 512)
        extra = 512;
    int32_t e = err;
    nlhdr h = *req;
    h.len = (uint32_t)(sizeof(nlhdr) + extra);
    memcpy(tmp, &e, 4);
    memcpy(tmp + 4, &h, sizeof(h));
    if (extra)
        memcpy(tmp + 4 + sizeof(h), payload, extra);
    m_begin(o, NLMSG_ERROR, err ? 0 : NLM_F_CAPPED, req->seq, pid, tmp, 4 + sizeof(h) + extra);
    m_end(o);
}

static int prefix_match(const uint8_t *a, const uint8_t *p, int bits)
{
    for (int i = 0; i < bits; i++) {
        int byte = i / 8, bit = 7 - i % 8;
        if (((a[byte] >> bit) & 1) != ((p[byte] >> bit) & 1))
            return 0;
    }
    return 1;
}

/* The attribute of type t in a request's attributes, or NULL. */
static const uint8_t *find_attr(const uint8_t *p, size_t off, size_t plen, int t, size_t *len)
{
    while (off + 4 <= plen) {
        rtattr a;
        memcpy(&a, p + off, 4);
        if (a.len < 4 || off + a.len > plen)
            break;
        if (a.type == t) {
            *len = a.len - 4u;
            return p + off + 4;
        }
        off += NL_ALIGN(a.len);
    }
    return NULL;
}

/* "ip route get": the local table first, then main, longest prefix first,
 * as Linux's lookup goes. */
static const netif_route *route_lookup(const netif_state *s, int family, const uint8_t *dst)
{
    static const int tables[2] = {NETIF_RT_TABLE_LOCAL, NETIF_RT_TABLE_MAIN};
    for (int t = 0; t < 2; t++) {
        const netif_route *best = NULL;
        for (int i = 0; i < s->nroute; i++) {
            const netif_route *r = &s->route[i];
            if (r->family != family || r->table != tables[t] || r->type == NETIF_RTN_BROADCAST)
                continue;
            if (prefix_match(dst, r->dst, r->dst_len) && (!best || r->dst_len > best->dst_len))
                best = r;
        }
        if (best)
            return best;
    }
    return NULL;
}

/* One request message. */
static void handle(out_t *o, const netif_state *s, const nlhdr *h, const uint8_t *p, size_t plen, uint32_t pid,
                   int strict)
{
    int dump = (h->flags & NLM_F_DUMP) != 0;
    int family = plen >= 1 ? p[0] : 0;
    int err = 0;
    switch (h->type) {
    case RTM_GETLINK: {
        ifinfomsg q = {0};
        memcpy(&q, p, plen < sizeof(q) ? plen : sizeof(q));
        if (dump) {
            for (int i = 0; i < NETIF_NLINKS; i++)
                if (!strict || !q.index || q.index == s->link[i].index)
                    put_link(o, &s->link[i], RTM_NEWLINK, NLM_F_MULTI, h->seq, pid);
            put_done(o, h->seq, pid);
            return;
        }
        const netif_link *l = q.index ? netif_link_by_index(s, q.index) : NULL;
        size_t nl;
        const uint8_t *name = find_attr(p, NL_ALIGN(sizeof(q)), plen, IFLA_IFNAME, &nl);
        if (!q.index && name) {
            char n[16] = {0};
            memcpy(n, name, nl < 15 ? nl : 15);
            l = netif_link_by_name(s, n);
        }
        if (!l) {
            err = -LX_ENODEV;
            break;
        }
        put_link(o, l, RTM_NEWLINK, 0, h->seq, pid);
        if (h->flags & NLM_F_ACK)
            put_error(o, h, p, plen, 0, pid);
        return;
    }
    case RTM_GETADDR: {
        if (!dump) {
            err = -LX_EOPNOTSUPP;
            break;
        }
        ifaddrmsg q = {0};
        memcpy(&q, p, plen < sizeof(q) ? plen : sizeof(q));
        for (int i = 0; i < s->naddr; i++) {
            const netif_addr *a = &s->addr[i];
            if ((family && family != a->family) || (strict && q.index && q.index != (uint32_t)a->index))
                continue;
            put_addr(o, s, a, RTM_NEWADDR, NLM_F_MULTI, h->seq, pid);
        }
        put_done(o, h->seq, pid);
        return;
    }
    case RTM_GETROUTE: {
        rtmsg q = {0};
        memcpy(&q, p, plen < sizeof(q) ? plen : sizeof(q));
        if (dump) {
            size_t tl;
            const uint8_t *ta = find_attr(p, NL_ALIGN(sizeof(q)), plen, RTA_TABLE, &tl);
            uint32_t table = q.table;
            if (ta && tl >= 4)
                memcpy(&table, ta, 4);
            for (int i = 0; i < s->nroute; i++) {
                const netif_route *r = &s->route[i];
                if (family && family != r->family)
                    continue;
                if (strict && table && table != RT_TABLE_UNSPEC && (uint32_t)r->table != table)
                    continue;
                put_route(o, r, RTM_NEWROUTE, NLM_F_MULTI, h->seq, pid, NULL, -1);
            }
            put_done(o, h->seq, pid);
            return;
        }
        uint8_t dst[16] = {0};
        size_t dl;
        const uint8_t *d = find_attr(p, NL_ALIGN(sizeof(q)), plen, RTA_DST, &dl);
        if (d && dl <= 16)
            memcpy(dst, d, dl);
        if (q.family != LX_AF_INET && q.family != LX_AF_INET6) {
            err = -LX_EAFNOSUPPORT;
            break;
        }
        const netif_route *best = route_lookup(s, q.family, dst);
        if (!best) {
            err = -LX_ENETUNREACH;
            break;
        }
        task *t = k_task();
        put_route(o, best, RTM_NEWROUTE, 0, h->seq, pid, (q.flags & RTM_F_FIB_MATCH) ? NULL : dst,
                  t ? (int)t->cred.uid : 0);
        if (h->flags & NLM_F_ACK)
            put_error(o, h, p, plen, 0, pid);
        return;
    }
    case RTM_GETRULE:
        if (!dump) {
            err = -LX_EOPNOTSUPP;
            break;
        }
        /* Linux's default rules: local, main, default. */
        for (int f = 0; f < 2; f++) {
            int fam = f ? LX_AF_INET6 : LX_AF_INET;
            if (family && family != fam)
                continue;
            put_rule(o, fam, 0, NETIF_RT_TABLE_LOCAL, h->seq, pid);
            put_rule(o, fam, 32766, NETIF_RT_TABLE_MAIN, h->seq, pid);
            if (fam == LX_AF_INET)
                put_rule(o, fam, 32767, RT_TABLE_DEFAULT, h->seq, pid);
        }
        put_done(o, h->seq, pid);
        return;
    case RTM_GETNEIGH: case RTM_GETQDISC: case RTM_GETTCLASS: case RTM_GETTFILTER: case RTM_GETACTION:
    case RTM_GETMULTICAST: case RTM_GETANYCAST: case RTM_GETNEIGHTBL: case RTM_GETADDRLABEL: case RTM_GETDCB:
    case RTM_GETNETCONF: case RTM_GETMDB: case RTM_GETNSID: case RTM_GETCHAIN: case RTM_GETNEXTHOP:
    case RTM_GETLINKPROP: case RTM_GETVLAN: case RTM_GETNEXTHOPBUCKET: case RTM_GETTUNNEL:
        if (dump) {
            put_done(o, h->seq, pid);   /* nothing to list: no neighbours, queues, filters... */
            return;
        }
        err = -LX_ENOENT;
        break;
    case RTM_GETSTATS:
        err = -LX_EOPNOTSUPP;
        break;
    case NLMSG_NOOP:
    case NLMSG_DONE:
    case NLMSG_ERROR:
        return;
    default:
        /* RTM_NEW*, RTM_DEL*, RTM_SET*: the console's network is not
         * Linux programs' to change. Unknown types: as Linux. */
        err = (h->type >= RTM_NEWLINK && h->type <= RTM_MAX_TYPE) ? -LX_EPERM : -LX_EOPNOTSUPP;
        break;
    }
    if (err || (h->flags & NLM_F_ACK))
        put_error(o, h, p, plen, err, pid);
}

int nl_route_request(uint32_t pid, int strict, const void *buf, size_t len, nl_emit_fn emit, void *ctx)
{
    out_t *o = malloc(sizeof(*o));
    if (!o)
        return -LX_ENOMEM;
    o->used = 0;
    o->emit = emit;
    o->ctx = ctx;
    const netif_state *s = netif_now();
    const uint8_t *p = buf;
    size_t off = 0;
    while (off + sizeof(nlhdr) <= len) {
        nlhdr h;
        memcpy(&h, p + off, sizeof(h));
        if (h.len < sizeof(h) || h.len > len - off)
            break;
        if (h.flags & NLM_F_REQUEST)
            handle(o, s, &h, p + off + sizeof(h), h.len - sizeof(h), pid, strict);
        off += NL_ALIGN(h.len);
        flush(o);   /* each request's answer in datagrams of its own */
    }
    free(o);
    return 0;
}

int nl_refuse_request(uint32_t pid, int err, const void *buf, size_t len, nl_emit_fn emit, void *ctx)
{
    out_t *o = malloc(sizeof(*o));
    if (!o)
        return -LX_ENOMEM;
    o->used = 0;
    o->emit = emit;
    o->ctx = ctx;
    const uint8_t *p = buf;
    size_t off = 0;
    while (off + sizeof(nlhdr) <= len) {
        nlhdr h;
        memcpy(&h, p + off, sizeof(h));
        if (h.len < sizeof(h) || h.len > len - off)
            break;
        if (h.flags & NLM_F_REQUEST)
            put_error(o, &h, p + off + sizeof(h), h.len - sizeof(h), err, pid);
        off += NL_ALIGN(h.len);
        flush(o);
    }
    free(o);
    return 0;
}

/* ---- events -------------------------------------------------------------- */

static void ev_emit(void *ctx, const void *dgram, size_t len)
{
    nl_broadcast((int)(intptr_t)ctx, dgram, len);
}

static int same_addr(const netif_addr *a, const netif_addr *b) { return !memcmp(a, b, sizeof(*a)); }
static int same_route(const netif_route *a, const netif_route *b) { return !memcmp(a, b, sizeof(*a)); }

void nl_route_changed(const netif_state *old, const netif_state *cur)
{
    out_t *o = malloc(sizeof(*o));
    if (!o)
        return;
    o->used = 0;
    o->emit = ev_emit;
    /* Routes and addresses that went, then those that came, then the links
     * whose state changed: the order Linux's own events come in when a
     * link loses its carrier. */
    for (int i = 0; i < old->nroute; i++) {
        const netif_route *r = &old->route[i];
        int kept = 0;
        for (int j = 0; j < cur->nroute && !kept; j++)
            kept = same_route(r, &cur->route[j]);
        if (!kept) {
            o->ctx = (void *)(intptr_t)(r->family == LX_AF_INET ? RTNLGRP_IPV4_ROUTE : RTNLGRP_IPV6_ROUTE);
            put_route(o, r, RTM_DELROUTE, 0, 0, 0, NULL, -1);
            flush(o);
        }
    }
    for (int i = 0; i < old->naddr; i++) {
        const netif_addr *a = &old->addr[i];
        int kept = 0;
        for (int j = 0; j < cur->naddr && !kept; j++)
            kept = same_addr(a, &cur->addr[j]);
        if (!kept) {
            o->ctx = (void *)(intptr_t)(a->family == LX_AF_INET ? RTNLGRP_IPV4_IFADDR : RTNLGRP_IPV6_IFADDR);
            put_addr(o, old, a, RTM_DELADDR, 0, 0, 0);
            flush(o);
        }
    }
    for (int i = 0; i < NETIF_NLINKS; i++) {
        const netif_link *a = &old->link[i], *b = &cur->link[i];
        if (a->flags != b->flags || a->mtu != b->mtu || a->carrier != b->carrier) {
            o->ctx = (void *)(intptr_t)RTNLGRP_LINK;
            put_link(o, b, RTM_NEWLINK, 0, 0, 0);
            flush(o);
        }
    }
    for (int i = 0; i < cur->naddr; i++) {
        const netif_addr *a = &cur->addr[i];
        int had = 0;
        for (int j = 0; j < old->naddr && !had; j++)
            had = same_addr(a, &old->addr[j]);
        if (!had) {
            o->ctx = (void *)(intptr_t)(a->family == LX_AF_INET ? RTNLGRP_IPV4_IFADDR : RTNLGRP_IPV6_IFADDR);
            put_addr(o, cur, a, RTM_NEWADDR, 0, 0, 0);
            flush(o);
        }
    }
    for (int i = 0; i < cur->nroute; i++) {
        const netif_route *r = &cur->route[i];
        int had = 0;
        for (int j = 0; j < old->nroute && !had; j++)
            had = same_route(r, &old->route[j]);
        if (!had) {
            o->ctx = (void *)(intptr_t)(r->family == LX_AF_INET ? RTNLGRP_IPV4_ROUTE : RTNLGRP_IPV6_ROUTE);
            put_route(o, r, RTM_NEWROUTE, 0, 0, 0, NULL, -1);
            flush(o);
        }
    }
    free(o);
}
