#!/bin/sh
# The network as Linux programs see it, on the PC: the interfaces, addresses
# and routes of the network model (loader/src/netif.c), NETLINK_ROUTE
# (netlink.c), the interface ioctls, /proc/net and /sys/class/net, IPv6
# sockets with no IPv6 route, and ICMP echo for ping (sock.c). The loader
# runs with the fixture net-if/console.net in place of the PC's network
# (AO_NETFIX): a console on Wi-Fi (at 192.0.2.191/24, TEST-NET-1's).
#
#   tests/net-if-test.sh [image]     (default build/rootfs-full.lximg)
#
#   AO_BIN=path    the loader (default build/host/ubuntu-ounce-host)
#
# The test programs (net-if/*.c) are glibc programs, built here against
# Ubuntu's own glibc and GLib from the package cache
# (~/.cache/ubuntu-ounce/pkg, which every image build fills) with the PC's
# clang and the NDK's ld.lld; they run from /mnt/sd (-d). Ubuntu's own tools
# follow when the image has them (iproute2, iputils and net-tools are in
# packages-m2.txt and packages-full.txt): ip, ss, ping, ifconfig, route.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-full.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-full.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
CACHE=${AO_PKG_CACHE:-$HOME/.cache/ubuntu-ounce/pkg}
T=$(mktemp -d "${TMPDIR:-/tmp}/net-if.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
export AO_NETFIX=$HERE/net-if/console.net
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | tail -25; done
}

# run NAME LIMIT CMD...: CMD under the loader, its output in $T/out.
run() {
    limit=$1
    shift
    timeout "$limit" qemu-aarch64 "$BIN" -d "$T/sd" "$IMG" "$@" >"$T/out" 2>"$T/err"
}

# want NAME LINE...: each LINE is a whole line of $T/out.
want() {
    name=$1
    shift
    for l in "$@"; do
        if ! grep -qxF -- "$l" "$T/out"; then
            printf '      missing: %s\n' "$l" >"$T/why"
            bad "$name" "$T/why" "$T/out" "$T/err"
            return
        fi
    done
    ok "$name"
}

# ---- the test programs, against Ubuntu's glibc ---------------------------------
pick() { ls "$CACHE"/"$1"_*.deb 2>/dev/null | sort -V | tail -1; }
S=$T/sysroot
mkdir -p "$S" "$T/sd"
for p in libc6 libc6-dev linux-libc-dev libglib2.0-0t64 libglib2.0-dev; do
    f=$(pick "$p")
    if [ -z "$f" ]; then
        echo "FAIL  no $p package in $CACHE (build an image first: tools/build-rootfs.sh)"
        exit 1
    fi
    bsdtar -xOf "$f" data.tar.zst | zstd -dc | tar -xf - -C "$S" ./usr 2>/dev/null
done
ln -sfn usr/lib "$S/lib"   # (base-files' link: libc.so names /lib/ld-linux-aarch64.so.1)
L=$S/usr/lib/aarch64-linux-gnu
NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
if ! command -v clang >/dev/null; then
    echo "FAIL  needs the PC's clang (for --target=aarch64-linux-gnu)"
    exit 1
fi
# (--gcc-toolchain: never a cross GCC the PC may have, whose libraries are not Ubuntu's)
CC="clang --target=aarch64-linux-gnu --sysroot=$S --gcc-toolchain=$S -fuse-ld=lld -B$NDK_BIN -nostartfiles -nodefaultlibs -fPIE -pie
    -mno-outline-atomics -O1 -Wall -Wno-unused-result -Wl,-z,max-page-size=65536 -Wl,-z,separate-loadable-segments
    -Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1"
GLIB="-I$S/usr/include/glib-2.0 -I$S/usr/include/aarch64-linux-gnu/glib-2.0 -L$L -lgio-2.0 -lgobject-2.0 -lglib-2.0
    -Wl,--allow-shlib-undefined"
for t in gnet gv6 nettest icmptest gmon; do
    extra=""
    [ "$t" = gmon ] && extra=$GLIB
    # shellcheck disable=SC2086
    if ! $CC -o "$T/sd/$t" "$L/Scrt1.o" "$L/crti.o" "$HERE/net-if/$t.c" $extra -lc \
        "$L/crtn.o" 2>"$T/cc"; then
        bad "build $t" "$T/cc"
        exit 1
    fi
done

echo "== glibc, GLib and raw calls ($IMG)"
run 120 /mnt/sd/nettest
if grep -q '^nettest: all ok' "$T/out"; then ok "netlink, getifaddrs and the interface ioctls (nettest)"; else bad "nettest" "$T/out" "$T/err"; fi

run 120 /mnt/sd/gnet
want "getifaddrs, if_nameindex and getaddrinfo's AI_ADDRCONFIG (gnet)" \
    "ifaddr lo packet 00:00:00:00:00:00 mask - dst 00:00:00:00:00:00 flags 0x10049" \
    "ifaddr wlan0 packet 02:4f:55:4e:00:02 mask - brd ff:ff:ff:ff:ff:ff flags 0x11043" \
    "ifaddr eth0 packet 02:4f:55:4e:00:03 mask - brd ff:ff:ff:ff:ff:ff flags 0x1002" \
    "ifaddr lo inet 127.0.0.1 mask 255.0.0.0 dst 127.0.0.1 flags 0x10049" \
    "ifaddr wlan0 inet 192.0.2.191 mask 255.255.255.0 brd 192.0.2.255 flags 0x11043" \
    "ifaddr lo inet6 ::1 mask ffff:ffff:ffff:ffff:ffff:ffff:ffff:ffff dst - flags 0x10049" \
    "nameindex 1 lo" "nameindex 2 wlan0" "nameindex 3 eth0" "nametoindex lo 1 wlan0 2 nope0 0" \
    "indextoname 2 wlan0" "gai(ADDRCONFIG) ::1: Address family for hostname not supported" \
    "socket(AF_INET6, DGRAM): ok" "bind([::]:0): ok"

run 120 /mnt/sd/gv6
if grep -q '^gv6: all ok' "$T/out"; then ok "AF_INET6 with no IPv6 route: dual-stack, ::1, V6ONLY (gv6)"; else bad "gv6" "$T/out" "$T/err"; fi

# The loader's CPU time (bash's time: user, system) while a program waits
# 3 s on a V6ONLY [::] listener, which tier 1 binds nowhere: a loader that
# watched its idle host socket (POLLHUP at once, on Linux) spun all along.
cpu=$(bash -c 'TIMEFORMAT="%U %S"; { time timeout 60 qemu-aarch64 "$0" -d "$1" "$2" /mnt/sd/gv6 idle >"$3" 2>"$4"; } 2>&1' \
    "$BIN" "$T/sd" "$IMG" "$T/out" "$T/err")
if grep -q '^gv6: all ok' "$T/out" && awk -v t="$cpu" 'BEGIN { split(t, a, " "); exit !(a[1] + a[2] < 1.0) }'; then
    ok "a 3 s wait on a V6ONLY [::] listener costs the loader nothing (CPU: ${cpu% *} s user, ${cpu#* } s system)"
else
    printf '      CPU in the 3 s wait: %s s (user, system)\n' "$cpu" >"$T/why"
    bad "an idle V6ONLY [::] listener" "$T/why" "$T/out" "$T/err"
fi

run 120 /mnt/sd/icmptest
if grep -q '^icmptest: all ok' "$T/out"; then ok "ICMP echo: ping sockets, raw for root, ICMPv6 to ::1 (icmptest)"; else bad "icmptest" "$T/out" "$T/err"; fi

AO_NET_RAW=0 run 120 /mnt/sd/icmptest refused
if grep -q '^icmptest: all ok' "$T/out" && grep -q 'refuses raw ICMP sockets' "$T/err"; then
    ok "a platform without raw ICMP: EPROTONOSUPPORT, said once in the log"
else
    bad "ICMP refused" "$T/out" "$T/err"
fi

if run 120 /usr/bin/bash -c '[ -e /usr/lib/libgio-2.0.so.0 ]'; then
    run 120 /mnt/sd/gmon 1.1.1.1 2001:db8::1
    want "GLib's network monitor: available, full connectivity, can_reach (gmon)" \
        "after 1.5 s: available 1 metered 0 connectivity 4" "can_reach 1.1.1.1: 1"
else
    echo "skip  GLib's network monitor (no GLib in $IMG)"
fi

echo "== /proc/net, /sys/class/net, /etc/resolv.conf"
run 120 /usr/bin/bash -c '
    sed -n 2p /proc/net/route | tr -s "\t " " "
    grep -c "^ *wlan0:" /proc/net/dev
    cat /proc/net/if_inet6
    readlink /sys/class/net/lo /sys/class/net/wlan0
    cd /sys/class/net/wlan0 && echo "$(cat operstate) $(cat address) $(cat mtu) $(cat carrier) $(cat type) $(cat ifindex)"
    cat /sys/class/net/eth0/operstate
    readlink /proc/self/net
    grep nameserver /etc/resolv.conf
    cat /proc/sys/net/core/somaxconn /proc/sys/net/ipv6/bindv6only'
want "the model's files" \
    "wlan0 00000000 010200C0 0003 0 0 600 00000000 0 0 0 " "1" \
    "00000000000000000000000000000001 01 80 10 80       lo" \
    "../../devices/virtual/net/lo" "../../devices/platform/ounce-net/net/wlan0" \
    "up 02:4f:55:4e:00:02 1400 1 1 2" "down" "/proc/net" "nameserver 207.246.121.77" "4096" "0"

# Socket inodes: /proc/net/tcp's, the fd link's and fstat's are one (ss, lsof).
run 120 /usr/bin/bash -c '
    systemd-socket-activate -l 127.0.0.1:5561 /usr/bin/true >/dev/null 2>&1 & pid=$!
    for i in 1 2 3 4 5 6 7 8 9 10; do grep -q ":15B9 00000000:0000 0A" /proc/net/tcp && break; sleep 0.3; done
    ino=$(grep ":15B9 00000000:0000 0A" /proc/net/tcp | tr -s " " | cut -d" " -f11)
    link=$(readlink /proc/$pid/fd/3)
    st=$(stat -L -c %i /proc/$pid/fd/3)
    [ -n "$ino" ] && [ "$link" = "socket:[$ino]" ] && [ "$st" = "$ino" ] && echo "same inode"
    echo "$ino $link $st"
    kill $pid'
want "a listener in /proc/net/tcp, with the inode of its fd" "same inode"

# ---- Ubuntu's own tools -----------------------------------------------------------
if ! run 60 /usr/bin/bash -c 'command -v ip && command -v ping && command -v ss && command -v ifconfig' >/dev/null; then
    echo "skip  ip, ss, ping, ifconfig: not in $IMG (iproute2, iputils and net-tools; rebuild it)"
else
    echo "== Ubuntu's network tools"
    run 120 /usr/bin/bash -c 'ip -br addr; ip -br link; ip route; ip -6 route; ip route get 1.1.1.1 | head -1'
    want "ip addr, link, route, route get" \
        "lo               UNKNOWN        127.0.0.1/8 ::1/128 " \
        "wlan0            UP             192.0.2.191/24 " \
        "eth0             DOWN           " \
        "wlan0            UP             02:4f:55:4e:00:02 <BROADCAST,MULTICAST,UP,LOWER_UP> " \
        "default via 192.0.2.1 dev wlan0 proto dhcp src 192.0.2.191 metric 600 " \
        "192.0.2.0/24 dev wlan0 proto kernel scope link src 192.0.2.191 metric 600 " \
        "::1 dev lo proto kernel metric 256 pref medium" \
        "1.1.1.1 via 192.0.2.1 dev wlan0 src 192.0.2.191 uid 0 "
    run 120 /usr/bin/bash -c 'ip rule; ip addr add 10.9.9.9/24 dev wlan0; echo "status $?"'
    want "ip rule; ip addr add is refused" "0:	from all lookup local" "32766:	from all lookup main" \
        "32767:	from all lookup default" "status 2"
    if ! grep -q 'RTNETLINK answers: Operation not permitted' "$T/err"; then bad "ip addr add's message" "$T/err"; fi
    run 120 /usr/bin/bash -c '
        systemd-socket-activate -l 127.0.0.1:5562 -l /tmp/ss.sock /usr/bin/true >/dev/null 2>&1 & pid=$!
        for i in 1 2 3 4 5 6 7 8 9 10; do [ -S /tmp/ss.sock ] && break; sleep 0.3; done
        ss -Htln | tr -s " " " "
        ss -Hxl | grep -q "/tmp/ss.sock" && echo "ss -xl: /tmp/ss.sock"
        kill $pid'
    want "ss -tln and ss -xl (through /proc/net)" "LISTEN 0 0 127.0.0.1:5562 0.0.0.0:*" "ss -xl: /tmp/ss.sock"
    run 120 /usr/bin/bash -c 'ping -c 2 -i 0.2 127.0.0.1 | grep -o "2 packets transmitted, 2 received"
        ping -c 1 ::1 | grep -o "1 packets transmitted, 1 received"
        ping -c 1 -W 1 2001:db8::1; echo "status $?"'
    want "ping 127.0.0.1 and ::1; ping to IPv6 with no route" "2 packets transmitted, 2 received" \
        "1 packets transmitted, 1 received" "status 2"
    AO_NET_RAW=0 run 120 /usr/bin/bash -c 'ping -c 1 127.0.0.1; echo "status $?"'
    if grep -qx 'status 2' "$T/out" && grep -q 'ping: socket: Protocol not supported' "$T/err"; then
        ok "ping where the platform refuses raw ICMP: 'Protocol not supported', no fault"
    else
        bad "ping, ICMP refused" "$T/out" "$T/err"
    fi
    run 120 /usr/bin/bash -c 'ifconfig wlan0 | sed -n 2p | tr -s " "; route -n | grep "^0.0.0.0" | tr -s " "
        netstat -rn | grep -c "^0.0.0.0"'
    want "ifconfig, route, netstat (net-tools)" " inet 192.0.2.191 netmask 255.255.255.0 broadcast 192.0.2.255" \
        "0.0.0.0 192.0.2.1 0.0.0.0 UG 600 0 0 wlan0" "1"
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
