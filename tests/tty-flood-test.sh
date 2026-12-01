#!/bin/sh
# Output flooding the TCP terminal while the client reads slowly (1 KB per
# 50 ms, a slow link or a slow terminal emulator). The client's output must
# never hold the kernel lock while the client is waited for: Ctrl-C from
# the client and the quit (AO_QUIT_AFTER, what + does on the console) must
# still work at once. The flood's bytes must arrive in order, and none may
# be lost while the client keeps reading.
#
#   tests/tty-flood-test.sh [image]     (default build/rootfs-m1.lximg)
#
# AO_BIN picks the loader (default build/host/ubuntu-ounce-host); PORT the TCP
# port (default 23982; the quit check uses PORT + 1).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
PORT=${PORT:-23982}
exec python3 -I "$HERE/tty_flood_test.py" "$BIN" "$IMG" "$PORT"
