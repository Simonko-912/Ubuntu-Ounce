/* SPDX-License-Identifier: MIT
 *
 * The network model (netif.h says what it is): built from kplat_net_read,
 * read again by a service thread of its own, and shown as the interface
 * ioctls, /proc/net, /proc/sys/net, /sys/class/net and /etc/resolv.conf.
 * netlink.c answers NETLINK_ROUTE from it.
 *
 * System calls never wait for the platform: they read the snapshot. When
 * it is older than NETIF_STALE_NS, the service thread is asked to read the
 * platform again (nifm's IPC on the console, never under k_lock), so a
 * reader sees a change on its next look. While a netlink socket listens for
 * changes, the thread reads every NETIF_WATCH_NS and the changes become
 * RTM_NEW* and RTM_DEL* messages.
 */
#include "netif.h"
#include "hooks.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NETIF_STALE_NS (10LL * 1000000000LL)  /* a snapshot this old is read again (for its next reader) */
#define NETIF_WATCH_NS (10LL * 1000000000LL)  /* how often, while a netlink socket listens for changes */

static netif_state g_st;        /* the snapshot (k_lock) */
static uint64_t g_read_ns;      /* when the platform was last read */
static kcond_t g_cv;            /* the service thread's wake-up */
static int g_thread_on, g_kicked, g_watchers;

/* Invented, stable MAC addresses: locally administered (02:...), "OUN"
 * after it. The console's real ones are not the guest's business. */
static const uint8_t g_mac[NETIF_NLINKS][6] = {
    {0, 0, 0, 0, 0, 0},
    {0x02, 0x4f, 0x55, 0x4e, 0x00, 0x02},
    {0x02, 0x4f, 0x55, 0x4e, 0x00, 0x03},
};

/* ---- building the model ------------------------------------------------------ */

static int prefix_of(uint32_t mask_be)
{
    uint32_t m = __builtin_bswap32(mask_be);
    int n = 0;
    while (n < 32 && (m & (0x80000000u >> n)))
        n++;
    return n;
}

static netif_addr *add_addr(netif_state *st, int family, int index, int prefix, int scope, const void *a)
{
    if (st->naddr == NETIF_MAX_ADDRS)
        return NULL;
    netif_addr *x = &st->addr[st->naddr++];
    memset(x, 0, sizeof(*x));
    x->family = family;
    x->index = index;
    x->prefix = prefix;
    x->scope = scope;
    memcpy(x->addr, a, family == LX_AF_INET ? 4 : 16);
    return x;
}

static netif_route *add_route(netif_state *st, int family, int table, int type, int proto, int scope, int index,
                              const void *dst, int dst_len)
{
    if (st->nroute == NETIF_MAX_ROUTES)
        return NULL;
    netif_route *r = &st->route[st->nroute++];
    memset(r, 0, sizeof(*r));
    r->family = family;
    r->table = table;
    r->type = type;
    r->proto = proto;
    r->scope = scope;
    r->index = index;
    r->dst_len = dst_len;
    if (dst)
        memcpy(r->dst, dst, family == LX_AF_INET ? 4 : 16);
    return r;
}

static void set_link(netif_link *l, const char *name, int index, int type, int up, int carrier, int mtu)
{
    snprintf(l->name, sizeof(l->name), "%s", name);
    l->index = index;
    l->type = type;
    l->mtu = mtu;
    l->carrier = up && carrier;
    l->flags = up ? NETIF_IFF_UP : 0;
    if (type == NETIF_ARPHRD_LOOPBACK)
        l->flags |= NETIF_IFF_LOOPBACK;
    else
        l->flags |= NETIF_IFF_BROADCAST | NETIF_IFF_MULTICAST;
    if (l->carrier)
        l->flags |= NETIF_IFF_RUNNING | NETIF_IFF_LOWER_UP;
    l->oper = type == NETIF_ARPHRD_LOOPBACK ? NETIF_OPER_UNKNOWN : l->carrier ? NETIF_OPER_UP : NETIF_OPER_DOWN;
    memcpy(l->mac, g_mac[index - 1], 6);
}

/* The model for what the platform said: the routes and the loopback's
 * addresses are derived here, as Linux's kernel and a DHCP client would
 * make them. old: the counters and carrier changes carry over. */
static void build(netif_state *st, const kplat_netinfo *in, const netif_state *old)
{
    memset(st, 0, sizeof(*st));
    st->info = *in;
    int wired = in->connected && in->wired;
    int mtu = in->mtu > 0 ? in->mtu : 1500;
    set_link(&st->link[0], "lo", NETIF_LO, NETIF_ARPHRD_LOOPBACK, 1, 1, 65536);
    /* wlan0 is up whenever the console is not wired: with no network it
     * has no carrier, as a Wi-Fi interface that is not associated. */
    set_link(&st->link[1], "wlan0", NETIF_WLAN, NETIF_ARPHRD_ETHER, !wired, in->connected && !wired,
             wired ? 1500 : mtu);
    st->link[1].wireless = 1;
    set_link(&st->link[2], "eth0", NETIF_ETH, NETIF_ARPHRD_ETHER, wired, wired, wired ? mtu : 1500);
    for (int i = 0; i < NETIF_NLINKS; i++) {
        netif_link *l = &st->link[i];
        const netif_link *o = &old->link[i];
        l->rx_bytes = o->rx_bytes;
        l->rx_packets = o->rx_packets;
        l->tx_bytes = o->tx_bytes;
        l->tx_packets = o->tx_packets;
        l->carrier_changes = o->carrier_changes + (o->index && o->carrier != l->carrier);
    }

    static const uint8_t lo4[4] = {127, 0, 0, 1}, lonet[4] = {127, 0, 0, 0}, lobrd[4] = {127, 255, 255, 255};
    static const uint8_t lo6[16] = {[15] = 1};
    add_addr(st, LX_AF_INET, NETIF_LO, 8, NETIF_SCOPE_HOST, lo4);
    int dev = wired ? NETIF_ETH : NETIF_WLAN;
    int metric = wired ? 100 : 600;   /* NetworkManager's: wired before Wi-Fi */
    uint8_t a[4] = {0}, net[4] = {0}, brd[4] = {0}, gw[4] = {0};   /* (set when connected; gcc cannot tell) */
    int prefix = prefix_of(in->mask);
    if (in->connected && in->addr) {
        uint32_t n = in->addr & in->mask, b = in->addr | ~in->mask;
        memcpy(a, &in->addr, 4);
        memcpy(net, &n, 4);
        memcpy(brd, &b, 4);
        memcpy(gw, &in->gw, 4);
        netif_addr *x = add_addr(st, LX_AF_INET, dev, prefix, NETIF_SCOPE_UNIVERSE, a);
        if (x && prefix < 31) {
            memcpy(x->brd, brd, 4);
            x->has_brd = 1;
        }
    }
    add_addr(st, LX_AF_INET6, NETIF_LO, 128, NETIF_SCOPE_HOST, lo6);

    /* Table main: the default route and the subnet's. */
    netif_route *r;
    if (in->connected && in->addr) {
        if (in->gw && (r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_MAIN, NETIF_RTN_UNICAST, NETIF_RTPROT_DHCP,
                                     NETIF_SCOPE_UNIVERSE, dev, NULL, 0))) {
            memcpy(r->gw, gw, 4);
            r->has_gw = 1;
            memcpy(r->src, a, 4);
            r->has_src = 1;
            r->metric = metric;
        }
        if ((r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_MAIN, NETIF_RTN_UNICAST, NETIF_RTPROT_KERNEL,
                           NETIF_SCOPE_LINK, dev, net, prefix))) {
            memcpy(r->src, a, 4);
            r->has_src = 1;
            r->metric = metric;
        }
    }
    if ((r = add_route(st, LX_AF_INET6, NETIF_RT_TABLE_MAIN, NETIF_RTN_UNICAST, NETIF_RTPROT_KERNEL,
                       NETIF_SCOPE_UNIVERSE, NETIF_LO, lo6, 128)))
        r->metric = 256;
    /* Table local: the addresses themselves and the broadcast ones. */
    if ((r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_LOCAL, NETIF_RTN_LOCAL, NETIF_RTPROT_KERNEL, NETIF_SCOPE_HOST,
                       NETIF_LO, lonet, 8))) {
        memcpy(r->src, lo4, 4);
        r->has_src = 1;
    }
    if ((r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_LOCAL, NETIF_RTN_LOCAL, NETIF_RTPROT_KERNEL, NETIF_SCOPE_HOST,
                       NETIF_LO, lo4, 32))) {
        memcpy(r->src, lo4, 4);
        r->has_src = 1;
    }
    if ((r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_LOCAL, NETIF_RTN_BROADCAST, NETIF_RTPROT_KERNEL,
                       NETIF_SCOPE_LINK, NETIF_LO, lobrd, 32))) {
        memcpy(r->src, lo4, 4);
        r->has_src = 1;
    }
    if (in->connected && in->addr) {
        if ((r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_LOCAL, NETIF_RTN_LOCAL, NETIF_RTPROT_KERNEL,
                           NETIF_SCOPE_HOST, dev, a, 32))) {
            memcpy(r->src, a, 4);
            r->has_src = 1;
        }
        if (prefix < 31 && (r = add_route(st, LX_AF_INET, NETIF_RT_TABLE_LOCAL, NETIF_RTN_BROADCAST,
                                          NETIF_RTPROT_KERNEL, NETIF_SCOPE_LINK, dev, brd, 32))) {
            memcpy(r->src, a, 4);
            r->has_src = 1;
        }
    }
    add_route(st, LX_AF_INET6, NETIF_RT_TABLE_LOCAL, NETIF_RTN_LOCAL, NETIF_RTPROT_KERNEL, NETIF_SCOPE_UNIVERSE,
              NETIF_LO, lo6, 128);
}

/* Do two snapshots show the same network (the counters aside)? */
static int same_model(const netif_state *a, const netif_state *b)
{
    if (a->naddr != b->naddr || a->nroute != b->nroute ||
        memcmp(a->addr, b->addr, sizeof(a->addr[0]) * (size_t)a->naddr) ||
        memcmp(a->route, b->route, sizeof(a->route[0]) * (size_t)a->nroute))
        return 0;
    for (int i = 0; i < NETIF_NLINKS; i++) {
        const netif_link *x = &a->link[i], *y = &b->link[i];
        if (x->flags != y->flags || x->mtu != y->mtu || x->carrier != y->carrier || x->oper != y->oper ||
            strcmp(x->name, y->name))
            return 0;
    }
    return 1;
}

/* ---- /etc/resolv.conf --------------------------------------------------------- */

/* Writes /etc/resolv.conf from the platform's name servers: the network
 * the loader runs on decides, not the image. The file is left alone when
 * the platform knows of none, and when it already says the same (a write
 * would be a change for persist.c to save, every boot). k_lock held. */
static void write_resolv(const kplat_netinfo *in)
{
    if (in->ndns <= 0)
        return;
    char text[700];
    int len = snprintf(text, sizeof(text), "# Written by ubuntu-ounce: the DNS servers of the network it runs on.\n");
    for (int i = 0; i < in->ndns && i < 3 && len > 0 && (size_t)len < sizeof(text); i++)
        len += snprintf(text + len, sizeof(text) - (size_t)len, "nameserver %s\n", in->dns[i]);
    if (len <= 0 || (size_t)len >= sizeof(text))
        return;
    vnode *dir, *file = NULL;
    char name[256];
    int rc = vfs_lookup_parent(NULL, LX_AT_FDCWD, "/etc/resolv.conf", &dir, name);
    if (rc == 0) {
        vnode *cur = NULL;
        int same = 0;
        if (dir->ops->lookup && dir->ops->lookup(dir, name, &cur) == 0 && cur) {
            char old[sizeof(text)];
            same = LX_S_ISREG(cur->mode) && cur->ops->pread &&
                   cur->ops->pread(cur, old, sizeof(old), 0) == len && !memcmp(old, text, (size_t)len);
            vn_put(cur);
        }
        if (same) {
            vn_put(dir);
            return;
        }
        if (dir->ops->unlink)
            dir->ops->unlink(dir, name, 0);   /* a symbolic link (systemd-resolved's) or the image's file */
        rc = dir->ops->create ? dir->ops->create(dir, name, LX_S_IFREG | 0644, NULL, &file) : -LX_EROFS;
        vn_put(dir);
    }
    if (rc == 0 && file->ops->pwrite)
        rc = file->ops->pwrite(file, text, (size_t)len, 0) == len ? 0 : -LX_EIO;
    vn_put(file);
    if (rc)
        klog("net: cannot write /etc/resolv.conf (%d)", rc);
}

static int same_dns(const kplat_netinfo *a, const kplat_netinfo *b)
{
    if (a->ndns != b->ndns)
        return 0;
    for (int i = 0; i < a->ndns && i < 3; i++)
        if (strcmp(a->dns[i], b->dns[i]))
            return 0;
    return 1;
}

/* ---- reading the platform ----------------------------------------------------- */

/* A new reading becomes the snapshot (k_lock held). */
static void apply(const kplat_netinfo *in)
{
    netif_state *ns = malloc(sizeof(*ns));
    if (!ns)
        return;
    build(ns, in, &g_st);
    int dns_changed = !same_dns(in, &g_st.info);
    if (!g_st.gen || !same_model(ns, &g_st)) {
        netif_state *old = malloc(sizeof(*old));
        ns->gen = g_st.gen + 1;
        if (old)
            *old = g_st;
        g_st = *ns;
        /* The log says what the platform reports, at start and at each
         * change: on the console, what nifm gave. */
        const uint8_t *a = (const uint8_t *)&in->addr, *g = (const uint8_t *)&in->gw;
        if (in->connected)
            klog("net: %s up, %u.%u.%u.%u/%d via %u.%u.%u.%u, %d name server(s)", in->wired ? "eth0" : "wlan0", a[0],
                 a[1], a[2], a[3], prefix_of(in->mask), g[0], g[1], g[2], g[3], in->ndns);
        else
            klog("net: no network");
        if (old && old->gen)
            nl_route_changed(old, &g_st);
        free(old);
    } else {
        g_st.info = *in;
    }
    free(ns);
    if (dns_changed)
        write_resolv(in);
}

static void read_platform(kplat_netinfo *in, int *rc)
{
    memset(in, 0, sizeof(*in));
    in->signal = -1;
    *rc = kplat_net_read(in);
}

static void poller(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    while (!k_stopping) {
        if (!g_kicked) {
            /* At most a second at a time: the quit must find it soon. */
            kcond_wait(&g_cv, 1000000000LL);
            if (k_stopping)
                break;
            if (!g_kicked && !(g_watchers > 0 && k_now_ns() - g_read_ns >= (uint64_t)NETIF_WATCH_NS))
                continue;
        }
        g_kicked = 0;
        ao_unlock(&k_lock);
        kplat_netinfo in;
        int rc;
        read_platform(&in, &rc);
        ao_lock(&k_lock);
        g_read_ns = k_now_ns();
        if (!rc && !k_stopping)
            apply(&in);
    }
    ao_unlock(&k_lock);
}

static void poller_stop(void *arg)
{
    (void)arg;
    ao_lock(&k_lock);
    kcond_broadcast(&g_cv);
    ao_unlock(&k_lock);
}

/* Asks the service thread for a new reading (k_lock held). */
static void kick(void)
{
    if (k_stopping)
        return;
    if (!g_thread_on) {
        g_thread_on = 1;
        kcond_init(&g_cv);
        k_on_shutdown(poller_stop, NULL);
        kplat_service_thread(poller, NULL);
    }
    g_kicked = 1;
    kcond_broadcast(&g_cv);
}

const netif_state *netif_now(void)
{
    if (k_now_ns() - g_read_ns >= (uint64_t)NETIF_STALE_NS)
        kick();
    return &g_st;
}

void netif_watch(int delta)
{
    g_watchers += delta;
    if (delta > 0)
        kick();
}

const netif_link *netif_link_by_index(const netif_state *st, int index)
{
    return index >= 1 && index <= NETIF_NLINKS ? &st->link[index - 1] : NULL;
}

const netif_link *netif_link_by_name(const netif_state *st, const char *name)
{
    for (int i = 0; i < NETIF_NLINKS; i++)
        if (!strncmp(st->link[i].name, name, 16))
            return &st->link[i];
    return NULL;
}

const netif_addr *netif_v4_of(const netif_state *st, int index)
{
    for (int i = 0; i < st->naddr; i++)
        if (st->addr[i].family == LX_AF_INET && st->addr[i].index == index)
            return &st->addr[i];
    return NULL;
}

void netif_count(int loopback, int tx, size_t bytes)
{
    netif_link *l = &g_st.link[loopback ? 0 : g_st.link[2].carrier ? 2 : 1];
    if (tx) {
        l->tx_bytes += bytes;
        l->tx_packets++;
    } else {
        l->rx_bytes += bytes;
        l->rx_packets++;
    }
    if (loopback) {   /* the loopback receives what it sends */
        if (tx) {
            l->rx_bytes += bytes;
            l->rx_packets++;
        }
    }
}

/* ---- the interface ioctls ------------------------------------------------------ */

enum {
    SIOCGIFNAME = 0x8910, SIOCGIFCONF = 0x8912, SIOCGIFFLAGS = 0x8913, SIOCGIFADDR = 0x8915,
    SIOCGIFDSTADDR = 0x8917, SIOCGIFBRDADDR = 0x8919, SIOCGIFNETMASK = 0x891b, SIOCGIFMETRIC = 0x891d,
    SIOCGIFMEM = 0x891f, SIOCGIFMTU = 0x8921, SIOCGIFHWADDR = 0x8927, SIOCGIFINDEX = 0x8933,
    SIOCGIFPFLAGS = 0x8935, SIOCGIFCOUNT = 0x8938, SIOCGIFTXQLEN = 0x8942, SIOCETHTOOL = 0x8946,
    SIOCGMIIPHY = 0x8947, SIOCGIFMAP = 0x8970, SIOCGARP = 0x8954,
    SIOCGIWNAME = 0x8b01, SIOCGIWMODE = 0x8b07,
    ETHTOOL_GDRVINFO = 3, ETHTOOL_GLINK = 10,
};

/* The requests that change the network (routes, addresses, flags, ARP):
 * the console's network is not the guest's to change. */
static int is_set(unsigned long req)
{
    switch (req) {
    case 0x890b: case 0x890c:                           /* SIOCADDRT, SIOCDELRT */
    case 0x8914: case 0x8916: case 0x8918: case 0x891a: /* SIOCSIFFLAGS, ADDR, DSTADDR, BRDADDR */
    case 0x891c: case 0x891e: case 0x8922: case 0x8923: /* SIOCSIFNETMASK, METRIC, MTU, NAME */
    case 0x8924: case 0x8931: case 0x8932: case 0x8934: /* SIOCSIFHWADDR, ADDMULTI, DELMULTI, SIFPFLAGS */
    case 0x8936: case 0x8937: case 0x8943: case 0x8971: /* SIOCDIFADDR, SIFHWBROADCAST, SIFTXQLEN, SIFMAP */
    case 0x8953: case 0x8955:                           /* SIOCDARP, SIOCSARP */
        return 1;
    }
    return req >= 0x8b00 && req <= 0x8bff && !(req & 1);   /* wireless "set"s are the even numbers */
}

static void put_sin(lx_ifreq *r, const uint8_t *a4)
{
    lx_sockaddr_in s;
    memset(&s, 0, sizeof(s));
    s.sin_family = LX_AF_INET;
    memcpy(&s.sin_addr, a4, 4);
    memset(&r->u, 0, sizeof(r->u));
    memcpy(&r->u.addr, &s, sizeof(s));
}

static long gifconf(const netif_state *st, uint64_t arg)
{
    lx_ifconf c;
    if (copy_from_user(&c, arg, sizeof(c)))
        return -LX_EFAULT;
    int n = 0;
    for (int i = 0; i < st->naddr; i++)
        if (st->addr[i].family == LX_AF_INET)
            n++;
    if (!c.ifc_buf) {
        c.ifc_len = n * (int32_t)sizeof(lx_ifreq);   /* the size it would need */
        return copy_to_user(arg, &c, sizeof(c)) ? -LX_EFAULT : 0;
    }
    int done = 0;
    for (int i = 0; i < st->naddr && (done + 1) * (int)sizeof(lx_ifreq) <= c.ifc_len; i++) {
        const netif_addr *a = &st->addr[i];
        if (a->family != LX_AF_INET)
            continue;
        lx_ifreq r;
        memset(&r, 0, sizeof(r));
        const netif_link *l = netif_link_by_index(st, a->index);
        snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", l ? l->name : "?");
        put_sin(&r, a->addr);
        if (copy_to_user(c.ifc_buf + (uint64_t)done * sizeof(r), &r, sizeof(r)))
            return -LX_EFAULT;
        done++;
    }
    c.ifc_len = done * (int32_t)sizeof(lx_ifreq);
    return copy_to_user(arg, &c, sizeof(c)) ? -LX_EFAULT : 0;
}

static long ethtool(const netif_link *l, uint64_t data)
{
    uint32_t cmd;
    if (!data || copy_from_user(&cmd, data, 4))
        return -LX_EFAULT;
    if (cmd == ETHTOOL_GLINK) {
        uint32_t v[2] = {cmd, (uint32_t)l->carrier};
        return copy_to_user(data, v, sizeof(v)) ? -LX_EFAULT : 0;
    }
    if (cmd == ETHTOOL_GDRVINFO && l->type != NETIF_ARPHRD_LOOPBACK) {
        uint8_t d[196];   /* struct ethtool_drvinfo */
        memset(d, 0, sizeof(d));
        memcpy(d, &cmd, 4);
        snprintf((char *)d + 4, 32, "%s", l->wireless ? "ounce-wlan" : "ounce-eth");
        snprintf((char *)d + 36, 32, "ubuntu-ounce");
        snprintf((char *)d + 100, 32, "platform");
        return copy_to_user(data, d, sizeof(d)) ? -LX_EFAULT : 0;
    }
    return -LX_EOPNOTSUPP;
}

long netif_ioctl(unsigned long req, uint64_t arg)
{
    switch (req) {
    case SIOCGIFNAME: case SIOCGIFCONF: case SIOCGIFFLAGS: case SIOCGIFADDR: case SIOCGIFDSTADDR:
    case SIOCGIFBRDADDR: case SIOCGIFNETMASK: case SIOCGIFMETRIC: case SIOCGIFMEM: case SIOCGIFMTU:
    case SIOCGIFHWADDR: case SIOCGIFINDEX: case SIOCGIFPFLAGS: case SIOCGIFCOUNT: case SIOCGIFTXQLEN:
    case SIOCETHTOOL: case SIOCGMIIPHY: case SIOCGIFMAP: case SIOCGARP: case SIOCGIWNAME: case SIOCGIWMODE:
        break;
    default:
        if (is_set(req))
            return -LX_EPERM;
        if (req >= 0x8b00 && req <= 0x8bff)
            return -LX_EOPNOTSUPP;   /* the other wireless extensions */
        return -LX_ENOTTY;
    }
    const netif_state *st = netif_now();
    if (req == SIOCGIFCONF)
        return gifconf(st, arg);
    if (req == SIOCGIFCOUNT)
        return -LX_EINVAL;   /* as Linux: nobody implements it */
    lx_ifreq r;
    if (copy_from_user(&r, arg, sizeof(r)))
        return -LX_EFAULT;
    const netif_link *l;
    if (req == SIOCGIFNAME) {
        l = netif_link_by_index(st, r.u.ivalue);
        if (!l)
            return -LX_ENODEV;
        memset(r.ifr_name, 0, sizeof(r.ifr_name));
        snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", l->name);
        return copy_to_user(arg, &r, sizeof(r)) ? -LX_EFAULT : 0;
    }
    r.ifr_name[15] = 0;
    l = netif_link_by_name(st, r.ifr_name);
    if (!l)
        return req == SIOCGARP ? -LX_ENXIO : -LX_ENODEV;
    const netif_addr *a = netif_v4_of(st, l->index);
    switch (req) {
    case SIOCGIFINDEX: r.u.ivalue = l->index; break;
    case SIOCGIFFLAGS: r.u.flags = (int16_t)(l->flags & 0xffff); break;
    case SIOCGIFMTU: r.u.ivalue = l->mtu; break;
    case SIOCGIFMETRIC: r.u.ivalue = 0; break;
    case SIOCGIFTXQLEN: r.u.ivalue = 1000; break;
    case SIOCGIFPFLAGS: r.u.ivalue = 0; break;
    case SIOCGIFMAP: memset(&r.u, 0, sizeof(r.u)); break;
    case SIOCGIFHWADDR: {
        uint16_t fam = (uint16_t)l->type;
        memset(&r.u, 0, sizeof(r.u));
        memcpy(&r.u.addr, &fam, 2);
        memcpy((uint8_t *)&r.u.addr + 2, l->mac, 6);
        break;
    }
    case SIOCGIFADDR:
    case SIOCGIFDSTADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR: {
        if (!a || (req == SIOCGIFBRDADDR && !a->has_brd))
            return -LX_EADDRNOTAVAIL;
        uint8_t v[4];
        if (req == SIOCGIFNETMASK) {
            uint32_t m = a->prefix ? 0xffffffffu << (32 - a->prefix) : 0;
            v[0] = (uint8_t)(m >> 24), v[1] = (uint8_t)(m >> 16), v[2] = (uint8_t)(m >> 8), v[3] = (uint8_t)m;
        } else {
            memcpy(v, req == SIOCGIFBRDADDR ? a->brd : a->addr, 4);
        }
        put_sin(&r, v);
        break;
    }
    case SIOCETHTOOL: {
        uint64_t data;
        memcpy(&data, &r.u, 8);
        return ethtool(l, data);
    }
    case SIOCGIWNAME:
        if (!l->wireless)
            return -LX_EOPNOTSUPP;
        memset(&r.u, 0, sizeof(r.u));
        memcpy(&r.u, "IEEE 802.11", 11);
        break;
    case SIOCGIWMODE:
        if (!l->wireless)
            return -LX_EOPNOTSUPP;
        memset(&r.u, 0, sizeof(r.u));
        r.u.ivalue = 2;   /* IW_MODE_INFRA */
        break;
    case SIOCGARP:
        return -LX_ENXIO;   /* no neighbour table */
    default:
        return -LX_EOPNOTSUPP;   /* SIOCGIFMEM, SIOCGMIIPHY */
    }
    return copy_to_user(arg, &r, sizeof(r)) ? -LX_EFAULT : 0;
}

/* ---- text for /proc and /sys -------------------------------------------------- */

typedef struct {
    char *p;
    size_t len, cap;
} tbuf;

static void tb_printf(tbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tb_printf(tbuf *b, const char *fmt, ...)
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

static int tb_done(tbuf *b, char **out, size_t *len)
{
    if (!b->p)
        b->p = calloc(1, 1);
    if (!b->p)
        return -LX_ENOMEM;
    *out = b->p;
    *len = b->len;
    return 0;
}

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static int gen_dev(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    const netif_state *st = netif_now();
    tbuf b = {0};
    tb_printf(&b, "Inter-|   Receive                                                |  Transmit\n"
                  " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo "
                  "colls carrier compressed\n");
    for (int i = 0; i < NETIF_NLINKS; i++) {
        const netif_link *l = &st->link[i];
        tb_printf(&b, "%6s: %7llu %7llu %4u %4u %4u %5u %10u %9u %8llu %7llu %4u %4u %4u %5u %7u %10u\n", l->name,
                  (unsigned long long)l->rx_bytes, (unsigned long long)l->rx_packets, 0, 0, 0, 0, 0, 0,
                  (unsigned long long)l->tx_bytes, (unsigned long long)l->tx_packets, 0, 0, 0, 0, 0, 0);
    }
    return tb_done(&b, out, len);
}

/* Linux pads each line of /proc/net/route to 127 characters. */
static int gen_route(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    const netif_state *st = netif_now();
    tbuf b = {0};
    tb_printf(&b, "%-127s\n", "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT");
    for (int i = 0; i < st->nroute; i++) {
        const netif_route *r = &st->route[i];
        if (r->family != LX_AF_INET || r->table != NETIF_RT_TABLE_MAIN)
            continue;
        const netif_link *l = netif_link_by_index(st, r->index);
        uint32_t mask = r->dst_len ? __builtin_bswap32(0xffffffffu << (32 - r->dst_len)) : 0;
        char line[160];
        snprintf(line, sizeof(line), "%s\t%08X\t%08X\t%04X\t%d\t%u\t%d\t%08X\t%d\t%u\t%u", l ? l->name : "*",
                 rd32(r->dst), r->has_gw ? rd32(r->gw) : 0, r->has_gw ? 0x3 : 0x1, 0, 0, r->metric, mask, 0, 0, 0);
        tb_printf(&b, "%-127s\n", line);
    }
    return tb_done(&b, out, len);
}

static void hex16(tbuf *b, const uint8_t *a)
{
    for (int i = 0; i < 16; i++)
        tb_printf(b, "%02x", a[i]);
}

static int gen_ipv6_route(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    const netif_state *st = netif_now();
    static const uint8_t zero[16];
    tbuf b = {0};
    for (int i = 0; i < st->nroute; i++) {
        const netif_route *r = &st->route[i];
        if (r->family != LX_AF_INET6)
            continue;
        const netif_link *l = netif_link_by_index(st, r->index);
        hex16(&b, r->dst);
        tb_printf(&b, " %02x ", r->dst_len);
        hex16(&b, zero);
        tb_printf(&b, " 00 ");
        hex16(&b, r->has_gw ? r->gw : zero);
        tb_printf(&b, " %08x %08x %08x %08x %8s\n", r->metric, 1, 0,
                  r->type == NETIF_RTN_LOCAL ? 0x80200001u : 0x00000001u, l ? l->name : "lo");
    }
    return tb_done(&b, out, len);
}

static int gen_if_inet6(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    const netif_state *st = netif_now();
    tbuf b = {0};
    for (int i = 0; i < st->naddr; i++) {
        const netif_addr *a = &st->addr[i];
        if (a->family != LX_AF_INET6)
            continue;
        const netif_link *l = netif_link_by_index(st, a->index);
        hex16(&b, a->addr);
        tb_printf(&b, " %02x %02x %02x %02x %8s\n", a->index, a->prefix, a->scope == NETIF_SCOPE_HOST ? 0x10 : 0,
                  0x80, l ? l->name : "lo");
    }
    return tb_done(&b, out, len);
}

static int gen_wireless(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    const netif_state *st = netif_now();
    const netif_link *w = &st->link[NETIF_WLAN - 1];
    tbuf b = {0};
    tb_printf(&b, "Inter-| sta-|   Quality        |   Discarded packets               | Missed | WE\n"
                  " face | tus | link level noise |  nwid  crypt   frag  retry   misc | beacon | 22\n");
    if (w->carrier) {
        int bars = st->info.signal < 0 ? 3 : st->info.signal > 3 ? 3 : st->info.signal;
        tb_printf(&b, "%6s: 0000   %3d.  %4d.  -256        0      0      0      0      0        0\n", w->name,
                  bars * 70 / 3, -90 + bars * 15);
    }
    return tb_done(&b, out, len);
}

static int gen_sock_table(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    return sock_table((int)(intptr_t)arg, out, len);
}

static int gen_sockstat(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    (void)arg;
    tbuf b = {0};
    tb_printf(&b, "sockets: used 0\nTCP: inuse 0 orphan 0 tw 0 alloc 0 mem 0\nUDP: inuse 0 mem 0\n"
                  "UDPLITE: inuse 0\nRAW: inuse 0\nFRAG: inuse 0 memory 0\n");
    return tb_done(&b, out, len);
}

/* ---- /sys/class/net ------------------------------------------------------------- */

enum {
    A_ADDRESS, A_ADDR_ASSIGN_TYPE, A_ADDR_LEN, A_BROADCAST, A_CARRIER, A_CARRIER_CHANGES, A_DEV_ID, A_DEV_PORT,
    A_DORMANT, A_DUPLEX, A_FLAGS, A_IFALIAS, A_IFINDEX, A_IFLINK, A_LINK_MODE, A_MTU, A_NAME_ASSIGN_TYPE,
    A_NETDEV_GROUP, A_OPERSTATE, A_PROTO_DOWN, A_SPEED, A_TX_QUEUE_LEN, A_TYPE, A_UEVENT,
    A_RX_BYTES, A_RX_PACKETS, A_TX_BYTES, A_TX_PACKETS, A_ZERO, A_WLINK, A_WLEVEL, A_COUNT
};

static const char *const g_attr[A_COUNT] = {
    "address", "addr_assign_type", "addr_len", "broadcast", "carrier", "carrier_changes", "dev_id", "dev_port",
    "dormant", "duplex", "flags", "ifalias", "ifindex", "iflink", "link_mode", "mtu", "name_assign_type",
    "netdev_group", "operstate", "proto_down", "speed", "tx_queue_len", "type", "uevent",
    "statistics/rx_bytes", "statistics/rx_packets", "statistics/tx_bytes", "statistics/tx_packets", NULL,
    "wireless/link", "wireless/level",
};

/* The statistics a link has that the loader does not count: zero. */
static const char *const g_zero_stats[] = {
    "rx_errors", "tx_errors", "rx_dropped", "tx_dropped", "multicast", "collisions", "rx_length_errors",
    "rx_over_errors", "rx_crc_errors", "rx_frame_errors", "rx_fifo_errors", "rx_missed_errors",
    "tx_aborted_errors", "tx_carrier_errors", "tx_fifo_errors", "tx_heartbeat_errors", "tx_window_errors",
    "rx_compressed", "tx_compressed", "rx_nohandler",
};

#define SYS_ARG(index, attr) ((void *)(uintptr_t)(((index) << 8) | (attr)))

static int gen_sys(task *t, void *arg, char **out, size_t *len)
{
    (void)t;
    int index = (int)((uintptr_t)arg >> 8), attr = (int)((uintptr_t)arg & 0xff);
    const netif_state *st = netif_now();
    const netif_link *l = netif_link_by_index(st, index);
    if (!l)
        return -LX_ENODEV;
    int up = (l->flags & NETIF_IFF_UP) != 0;
    const uint8_t *m = l->mac;
    tbuf b = {0};
    switch (attr) {
    case A_ADDRESS: tb_printf(&b, "%02x:%02x:%02x:%02x:%02x:%02x\n", m[0], m[1], m[2], m[3], m[4], m[5]); break;
    case A_ADDR_ASSIGN_TYPE: tb_printf(&b, "%d\n", l->type == NETIF_ARPHRD_LOOPBACK ? 0 : 3); break;
    case A_ADDR_LEN: tb_printf(&b, "6\n"); break;
    case A_BROADCAST:
        tb_printf(&b, "%s\n", l->type == NETIF_ARPHRD_LOOPBACK ? "00:00:00:00:00:00" : "ff:ff:ff:ff:ff:ff");
        break;
    case A_CARRIER:
        if (!up)
            return -LX_EINVAL;   /* as Linux, for a link that is down */
        tb_printf(&b, "%d\n", l->carrier);
        break;
    case A_CARRIER_CHANGES: tb_printf(&b, "%u\n", l->carrier_changes); break;
    case A_DEV_ID: tb_printf(&b, "0x0\n"); break;
    case A_DEV_PORT: case A_DORMANT: case A_LINK_MODE: case A_NETDEV_GROUP: case A_PROTO_DOWN: case A_ZERO:
        tb_printf(&b, "0\n");
        break;
    case A_DUPLEX:
        if (l->type == NETIF_ARPHRD_LOOPBACK || l->wireless || !l->carrier)
            return -LX_EINVAL;
        tb_printf(&b, "full\n");
        break;
    case A_SPEED:
        if (l->type == NETIF_ARPHRD_LOOPBACK || l->wireless || !up)
            return -LX_EINVAL;
        tb_printf(&b, "%d\n", l->carrier ? 1000 : -1);
        break;
    case A_FLAGS: tb_printf(&b, "0x%x\n", l->flags & 0xffff); break;
    case A_IFALIAS: tb_printf(&b, "\n"); break;
    case A_IFINDEX: case A_IFLINK: tb_printf(&b, "%d\n", l->index); break;
    case A_MTU: tb_printf(&b, "%d\n", l->mtu); break;
    case A_NAME_ASSIGN_TYPE:
        if (l->type == NETIF_ARPHRD_LOOPBACK)
            return -LX_EINVAL;
        tb_printf(&b, "4\n");
        break;
    case A_OPERSTATE:
        tb_printf(&b, "%s\n", l->oper == NETIF_OPER_UP ? "up" : l->oper == NETIF_OPER_DOWN ? "down" : "unknown");
        break;
    case A_TX_QUEUE_LEN: tb_printf(&b, "1000\n"); break;
    case A_TYPE: tb_printf(&b, "%d\n", l->type); break;
    case A_UEVENT:
        tb_printf(&b, "%sINTERFACE=%s\nIFINDEX=%d\n", l->wireless ? "DEVTYPE=wlan\n" : "", l->name, l->index);
        break;
    case A_RX_BYTES: tb_printf(&b, "%llu\n", (unsigned long long)l->rx_bytes); break;
    case A_RX_PACKETS: tb_printf(&b, "%llu\n", (unsigned long long)l->rx_packets); break;
    case A_TX_BYTES: tb_printf(&b, "%llu\n", (unsigned long long)l->tx_bytes); break;
    case A_TX_PACKETS: tb_printf(&b, "%llu\n", (unsigned long long)l->tx_packets); break;
    case A_WLINK: {
        int bars = st->info.signal < 0 ? 3 : st->info.signal > 3 ? 3 : st->info.signal;
        tb_printf(&b, "%d\n", l->carrier ? bars * 70 / 3 : 0);
        break;
    }
    case A_WLEVEL: {
        int bars = st->info.signal < 0 ? 3 : st->info.signal > 3 ? 3 : st->info.signal;
        tb_printf(&b, "%d\n", l->carrier ? -90 + bars * 15 : -256);
        break;
    }
    }
    return tb_done(&b, out, len);
}

/* /sys/devices/.../net/<name>: its attributes, and /sys/class/net/<name>
 * pointing at it. lo is a virtual device; wlan0 and eth0 hang off one
 * platform device, so that programs looking for hardware ("device") find
 * some. */
static void sys_link(const netif_link *l)
{
    char dir[96], path[160], target[96];
    int lo = l->type == NETIF_ARPHRD_LOOPBACK;
    snprintf(dir, sizeof(dir), "/sys/devices/%s/net/%s", lo ? "virtual" : "platform/ounce-net", l->name);
    for (int a = 0; a < A_COUNT; a++) {
        if (!g_attr[a] || ((a == A_WLINK || a == A_WLEVEL) && !l->wireless))
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, g_attr[a]);
        synth_register_gen(path, gen_sys, SYS_ARG(l->index, a));
    }
    for (size_t i = 0; i < sizeof(g_zero_stats) / sizeof(g_zero_stats[0]); i++) {
        snprintf(path, sizeof(path), "%s/statistics/%s", dir, g_zero_stats[i]);
        synth_register_gen(path, gen_sys, SYS_ARG(l->index, A_ZERO));
    }
    snprintf(path, sizeof(path), "%s/subsystem", dir);
    synth_register_link(path, lo ? "../../../../class/net" : "../../../../../class/net");
    if (!lo) {
        snprintf(path, sizeof(path), "%s/device", dir);
        synth_register_link(path, "../../../ounce-net");
    }
    snprintf(path, sizeof(path), "/sys/class/net/%s", l->name);
    snprintf(target, sizeof(target), "../../devices/%s/net/%s", lo ? "virtual" : "platform/ounce-net", l->name);
    synth_register_link(path, target);
}

/* ---- start-up --------------------------------------------------------------------- */

static const struct {
    const char *path;
    const char *text;
} g_sysctl[] = {
    {"/proc/sys/net/core/somaxconn", "4096\n"},
    {"/proc/sys/net/core/rmem_max", "212992\n"},
    {"/proc/sys/net/core/wmem_max", "212992\n"},
    {"/proc/sys/net/core/rmem_default", "212992\n"},
    {"/proc/sys/net/core/wmem_default", "212992\n"},
    {"/proc/sys/net/ipv4/ip_forward", "0\n"},
    {"/proc/sys/net/ipv4/ip_local_port_range", "32768\t60999\n"},
    {"/proc/sys/net/ipv4/ip_default_ttl", "64\n"},
    {"/proc/sys/net/ipv4/ping_group_range", "0\t2147483647\n"},
    {"/proc/sys/net/ipv4/tcp_fin_timeout", "60\n"},
    {"/proc/sys/net/ipv4/tcp_keepalive_time", "7200\n"},
    {"/proc/sys/net/ipv4/tcp_syncookies", "1\n"},
    {"/proc/sys/net/ipv4/tcp_rmem", "4096\t131072\t6291456\n"},
    {"/proc/sys/net/ipv4/tcp_wmem", "4096\t16384\t4194304\n"},
    {"/proc/sys/net/ipv6/bindv6only", "0\n"},
    {"/proc/sys/net/ipv6/conf/all/disable_ipv6", "0\n"},
    {"/proc/sys/net/ipv6/conf/default/disable_ipv6", "0\n"},
    {"/proc/sys/net/ipv6/conf/lo/disable_ipv6", "0\n"},
    {"/proc/sys/net/ipv6/conf/wlan0/disable_ipv6", "0\n"},
    {"/proc/sys/net/ipv6/conf/eth0/disable_ipv6", "0\n"},
    {"/proc/net/arp", "IP address       HW type     Flags       HW address            Mask     Device\n"},
    {"/proc/net/igmp", "Idx\tDevice    : Count Querier\tGroup    Users Timer\tReporter\n"},
    {"/proc/net/igmp6", ""},
    {"/proc/net/dev_mcast", ""},
    {"/proc/net/packet", "sk               RefCnt Type Proto  Iface R Rmem   User   Inode\n"},
    {"/proc/net/netlink", "sk               Eth Pid        Groups   Rmem     Wmem     Dump  Locks    Drops    Inode\n"},
    {"/proc/net/raw6", "  sl  local_address                         remote_address                        st tx_queue "
                       "rx_queue tr tm->when retrnsmt   uid  timeout inode ref pointer drops\n"},
    {"/proc/net/protocols", ""},
    {"/proc/net/snmp",
     "Ip: Forwarding DefaultTTL InReceives InHdrErrors InAddrErrors ForwDatagrams InUnknownProtos InDiscards "
     "InDelivers OutRequests OutDiscards OutNoRoutes ReasmTimeout ReasmReqds ReasmOKs ReasmFails FragOKs FragFails "
     "FragCreates OutTransmits\n"
     "Ip: 2 64 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n"
     "Icmp: InMsgs InErrors InCsumErrors InDestUnreachs InTimeExcds InEchos InEchoReps OutMsgs OutErrors "
     "OutDestUnreachs OutEchos OutEchoReps\n"
     "Icmp: 0 0 0 0 0 0 0 0 0 0 0 0\n"
     "Tcp: RtoAlgorithm RtoMin RtoMax MaxConn ActiveOpens PassiveOpens AttemptFails EstabResets CurrEstab InSegs "
     "OutSegs RetransSegs InErrs OutRsts InCsumErrors\n"
     "Tcp: 1 200 120000 -1 0 0 0 0 0 0 0 0 0 0 0\n"
     "Udp: InDatagrams NoPorts InErrors OutDatagrams RcvbufErrors SndbufErrors InCsumErrors IgnoredMulti MemErrors\n"
     "Udp: 0 0 0 0 0 0 0 0 0\n"},
    {"/proc/net/netstat", "TcpExt: SyncookiesSent SyncookiesRecv SyncookiesFailed\nTcpExt: 0 0 0\n"},
};

void netif_init(void)
{
    kplat_netinfo in;
    int rc;
    read_platform(&in, &rc);   /* (no other thread runs yet: no k_lock to leave) */
    ao_lock(&k_lock);
    g_read_ns = k_now_ns();
    if (rc)
        memset(&in, 0, sizeof(in));
    apply(&in);
    static const struct {
        const char *name;
        int (*gen)(task *, void *, char **, size_t *);
        int arg;
    } files[] = {
        {"dev", gen_dev, 0}, {"route", gen_route, 0}, {"ipv6_route", gen_ipv6_route, 0},
        {"if_inet6", gen_if_inet6, 0}, {"wireless", gen_wireless, 0}, {"sockstat", gen_sockstat, 0},
        {"sockstat6", gen_sockstat, 0}, {"tcp", gen_sock_table, SOCK_TABLE_TCP},
        {"tcp6", gen_sock_table, SOCK_TABLE_TCP6}, {"udp", gen_sock_table, SOCK_TABLE_UDP},
        {"udp6", gen_sock_table, SOCK_TABLE_UDP6}, {"unix", gen_sock_table, SOCK_TABLE_UNIX},
        {"raw", gen_sock_table, SOCK_TABLE_RAW}, {"icmp", gen_sock_table, SOCK_TABLE_ICMP},
    };
    char path[64];
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(path, sizeof(path), "/proc/net/%s", files[i].name);
        synth_register_gen(path, files[i].gen, (void *)(intptr_t)files[i].arg);
    }
    for (size_t i = 0; i < sizeof(g_sysctl) / sizeof(g_sysctl[0]); i++)
        synth_register_text(g_sysctl[i].path, g_sysctl[i].text);
    for (int i = 0; i < NETIF_NLINKS; i++)
        sys_link(&g_st.link[i]);
    synth_register_text("/sys/devices/platform/ounce-net/uevent", "DRIVER=ounce-net\n");
    ao_unlock(&k_lock);
}
