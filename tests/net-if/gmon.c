/* SPDX-License-Identifier: MIT
 *
 * gmon: GLib's network monitor (without NetworkManager or networkd), as GTK
 * programs use it: which monitor GLib picks, whether the network is there,
 * and whether an address can be reached (a route lookup over netlink). */
#include <gio/gio.h>
#include <stdio.h>
static void changed(GNetworkMonitor *m, gboolean avail, gpointer u) { printf("signal network-changed available=%d\n", avail); }
static gboolean quit(gpointer l) { g_main_loop_quit(l); return G_SOURCE_REMOVE; }
int main(int argc, char **argv)
{
    GNetworkMonitor *m = g_network_monitor_get_default();
    printf("monitor %s\n", G_OBJECT_TYPE_NAME(m));
    g_signal_connect(m, "network-changed", G_CALLBACK(changed), NULL);
    printf("at once: available %d connectivity %d\n", g_network_monitor_get_network_available(m),
           (int)g_network_monitor_get_connectivity(m));
    GMainLoop *l = g_main_loop_new(NULL, FALSE);
    g_timeout_add(1500, quit, l);
    g_main_loop_run(l);
    printf("after 1.5 s: available %d metered %d connectivity %d\n", g_network_monitor_get_network_available(m),
           g_network_monitor_get_network_metered(m), (int)g_network_monitor_get_connectivity(m));
    for (int i = 1; i < argc; i++) {
        GError *e = NULL;
        GSocketConnectable *c = g_network_address_parse(argv[i], 80, &e);
        if (!c) { printf("parse %s: %s\n", argv[i], e->message); continue; }
        gboolean r = g_network_monitor_can_reach(m, c, NULL, &e);
        printf("can_reach %s: %d%s%s\n", argv[i], r, e ? " " : "", e ? e->message : "");
        g_clear_error(&e);
        g_object_unref(c);
    }
    return 0;
}
