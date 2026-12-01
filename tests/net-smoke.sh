#!/bin/sh
# The network's smoke test on the PC: sockets under the loader (qemu-aarch64
# runs it), then DNS, HTTP(S) and apt against the internet. Each case is
# a shell command run by Ubuntu's bash, and the output it must print.
#
#   tests/net-smoke.sh [image]     (default build/rootfs-m2.lximg)
#
#   AO_BIN=path        the loader (default build/host/ubuntu-ounce-host)
#   AO_LOCAL=1         only the cases that need no internet
#   AO_MIRROR=URL      the Ubuntu mirror apt uses, for example
#                       http://fr.archive.ubuntu.com (default: the
#                       image's sources.list, ports.ubuntu.com)
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-m2.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
RUN="qemu-aarch64 $BIN $IMG"
ERR=${TMPDIR:-/tmp}/ao-net-err.$$
pass=0
fail=0

check() {
    name=$1
    want=$2
    limit=$3
    shift 3
    got=$(timeout "$limit" $RUN /usr/bin/bash -c "$*" 2>"$ERR")
    if [ "$got" = "$want" ]; then
        pass=$((pass + 1))
        printf 'ok    %s\n' "$name"
    else
        fail=$((fail + 1))
        printf 'FAIL  %s\n      wanted: %s\n      got:    %s\n' "$name" "$want" "$got"
        sed 's/^/      stderr: /' "$ERR" | tail -8
    fi
}

# A certificate for the loopback TLS servers (a P-256 key: quick to make).
CERT='cd /tmp && openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -keyout k.pem \
    -out c.pem -subj /CN=localhost -addext subjectAltName=DNS:localhost -days 1 2>/dev/null'

echo "== on this machine"
check "resolv.conf from the platform" "yes" 60 \
    'head -1 /etc/resolv.conf | grep -q "^# Written by ubuntu-ounce" && grep -q "^nameserver " /etc/resolv.conf && echo yes'
check "TLS over TCP on 127.0.0.1 (openssl s_server -rev)" "olleh" 120 "$CERT"'
    openssl s_server -quiet -accept 127.0.0.1:5555 -cert c.pem -key k.pem -rev -naccept 1 2>/dev/null &
    sleep 2
    printf "hello\nCLOSE\n" | timeout 30 openssl s_client -quiet -connect 127.0.0.1:5555 2>/dev/null; wait'
check "TLS over an AF_UNIX socket file" "xinu" 120 "$CERT"'
    openssl s_server -quiet -unix /tmp/tls.sock -cert c.pem -key k.pem -rev -naccept 1 2>/dev/null &
    sleep 2
    [ -S /tmp/tls.sock ] || echo "no socket file"
    printf "unix\nCLOSE\n" | timeout 30 openssl s_client -quiet -unix /tmp/tls.sock 2>/dev/null; wait'
check "curl: unknown CA refused, then accepted with --cacert" "60 200" 120 "$CERT"'
    openssl s_server -quiet -accept 127.0.0.1:5557 -cert c.pem -key k.pem -www -naccept 2 >/dev/null 2>&1 &
    sleep 2
    curl -s -o /dev/null https://localhost:5557/; a=$?
    b=$(curl -s -o /dev/null -w "%{http_code}" --cacert c.pem https://localhost:5557/)
    echo "$a $b"; wait'
check "AF_UNIX datagrams (logger to a socket)" "hello datagram" 60 '
    systemd-socket-activate --datagram -l /tmp/dg.sock -- /usr/bin/bash -c "dd bs=1000 count=1 <&3 2>/dev/null >/tmp/dg.out" 2>/dev/null &
    sleep 1
    logger -u /tmp/dg.sock "hello datagram"; wait
    sed "s/.*root: //" /tmp/dg.out'
check "UDP on 127.0.0.1" "hello udp" 60 '
    systemd-socket-activate --datagram -l 127.0.0.1:5556 -- /usr/bin/bash -c "dd bs=1000 count=1 <&3 2>/dev/null >/tmp/udp.out" 2>/dev/null &
    sleep 1
    echo "hello udp" >/dev/udp/127.0.0.1/5556; wait
    cat /tmp/udp.out'
check "connect to a missing socket file fails (curl's 7)" "7" 60 \
    'curl -s --unix-socket /tmp/none.sock http://x/; echo $?'
# -naccept 2: when the client is killed, the server goes on waiting in
# select for a second one (with 1 it could end by itself first: a race).
check "SIGKILL ends tasks waiting in recv and in select" "137 137" 120 "$CERT"'
    openssl s_server -quiet -accept 127.0.0.1:5558 -cert c.pem -key k.pem -naccept 2 >/dev/null 2>&1 & srv=$!
    sleep 2
    bash -c "exec 3<>/dev/tcp/127.0.0.1/5558; read -r x <&3" 2>/dev/null & cli=$!
    sleep 2
    kill -9 $cli; wait $cli 2>/dev/null; a=$?
    kill -9 $srv; wait $srv 2>/dev/null; b=$?
    echo "$a $b"'

if [ "${AO_LOCAL:-0}" = 1 ]; then
    echo "== $pass passed, $fail failed (local cases only)"
    rm -f "$ERR"
    [ "$fail" = 0 ]
    exit
fi

echo "== over the internet"
MIRROR=""
if [ -n "${AO_MIRROR:-}" ]; then
    MIRROR="printf 'deb [arch=arm64] %s resolute main universe\n' '${AO_MIRROR%/}' > /etc/apt/sources.list; apt-get update -qq >/dev/null 2>&1;"
fi
check "DNS (getent through glibc's resolver)" "ok" 60 \
    'getent ahostsv4 ports.ubuntu.com | grep -q STREAM && echo ok'
check "HTTP with bash's /dev/tcp" "HTTP/1.1" 60 '
    exec 3<>/dev/tcp/ports.ubuntu.com/80
    printf "HEAD /ubuntu-ports/ HTTP/1.0\r\nHost: ports.ubuntu.com\r\n\r\n" >&3
    head -1 <&3 | cut -c1-8'
check "HTTPS with curl, the CA bundle verifying" "200 0" 120 \
    'curl -s -o /dev/null -w "%{http_code} %{ssl_verify_result}" https://ports.ubuntu.com/ubuntu-ports/'
check "apt-get update, then apt-get install tree" "tree 0" 900 "$MIRROR"'
    apt-get update -qq >/dev/null &&
    apt-get install -y -qq tree >/dev/null
    r=$?
    echo "$(apt-mark showmanual tree) $r"'
check "apt keeps the hash its index names" "match" 900 "$MIRROR"'
    apt-get update -qq >/dev/null || exit
    cd /tmp
    apt-get download -qq tree >/dev/null 2>&1 || apt-get download tree >/dev/null 2>&1 || exit
    h1=$(sha256sum tree_*.deb | cut -d" " -f1)
    h2=$(apt-cache show tree | sed -n "s/^SHA256: //p" | head -1)
    [ "$h1" = "$h2" ] && echo match || echo differ'

echo "== $pass passed, $fail failed"
rm -f "$ERR"
[ "$fail" = 0 ]
