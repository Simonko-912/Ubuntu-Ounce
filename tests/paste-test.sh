#!/bin/sh
# A big paste into the TCP terminal, as a telnet user moves a file over
# without networking: a base64 heredoc of 200 KB of random bytes, sent in
# one go. The terminal must not drop input when its queue is full (it stops
# reading from the client instead, and TCP holds the sender back), so the
# file the shell writes must be the same bytes. Then tar -xJf of a
# multi-threaded xz archive in the same session (the console's crash).
#
#   tests/paste-test.sh [image]     (default build/rootfs-m1.lximg)
#
# AO_BIN picks the loader (default build/host/ubuntu-ounce-host); PORT the TCP
# port (default 23971).
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
PORT=${PORT:-23971}
exec python3 -I tests/paste_test.py "$BIN" "$IMG" "$PORT"
