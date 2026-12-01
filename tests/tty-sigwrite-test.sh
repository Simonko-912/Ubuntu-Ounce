#!/bin/sh
# A pending signal whose default action is to be ignored must not make
# writes to the TCP terminal fail (tty_tcp.c's ending() must match
# k_check_fatal).
#
#   tests/tty-sigwrite-test.sh [image]     (default build/rootfs-m1.lximg)
#
# AO_BIN picks the loader (default build/host/ubuntu-ounce-host); PORT the TCP
# port (default 23985).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
PORT=${PORT:-23985}
exec python3 -I "$HERE/tty_sigwrite_test.py" "$BIN" "$IMG" "$PORT"
