#!/bin/sh
# Job control on the TCP terminal, as a telnet user has it, on the PC: bash
# -l under the loader (qemu-aarch64) with its terminal on a TCP port, and
# tests/jobctl_client.py typing into it: Ctrl-Z, jobs, bg, fg, Ctrl-C (also
# of a busy loop that makes no system call), kill %1, timeout(1), a trap,
# a background reader (SIGTTIN) and writer (TOSTOP, SIGTTOU), SIGWINCH,
# Ctrl-C at the prompt; lua5.4's busy loop when the image has it; Ctrl-Z
# typed on the screen's terminal (VT 1, through the display's input FIFO);
# then the same in a pty (script(1) running an interactive bash): Ctrl-Z,
# jobs, kill %1, SIGWINCH. Last, the loader on the PC's own terminal (no
# -p; tests/hostterm_client.py holds a pty for it): the terminal's Ctrl-Z,
# Ctrl-C and new size reach the guest's foreground job, not qemu, a reader
# stopped by Ctrl-Z reads nothing (the next line is the shell's), and with
# AO_HOST_SIGNALS=0 they end qemu as before.
#
#   tests/jobctl-test.sh [image]     (default build/rootfs-m1.lximg)
#
#   AO_BIN=path    the loader (default build/host/ubuntu-ounce-host)
#   PORT=n         the terminal's port (default 23993; never the console's 2323)
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
PORT=${PORT:-23993}
T=$(mktemp -d "${TMPDIR:-/tmp}/jobctl.XXXXXX") || exit 1
mkfifo "$T/vt-input"
AO_DISPLAY_INPUT=$T/vt-input timeout 400 qemu-aarch64 "$BIN" -p "$PORT" "$IMG" /usr/bin/bash -l \
    >"$T/loader.out" 2>"$T/loader.err" &
loader=$!
trap 'kill $loader 2>/dev/null; rm -rf "$T"' EXIT
timeout 300 python3 -I "$HERE/jobctl_client.py" "$PORT" "$T/vt-input" | tee "$T/client"
rc=$?
wait $loader 2>/dev/null
lrc=$?
pass=$(grep -c '^ok' "$T/client")
fail=$(grep -c '^FAIL' "$T/client")
# The loader must end by itself once bash exits (no crash, no hang).
if [ "$lrc" -ge 124 ]; then
    fail=$((fail + 1))
    echo "FAIL  the loader ended with status $lrc"
    sed 's/^/      /' "$T/loader.err" | grep -v 'is not implemented' | tail -20
fi
[ "$rc" != 0 ] && [ "$fail" = 0 ] && fail=1
# The PC's own terminal.
timeout 300 python3 -I "$HERE/hostterm_client.py" "$BIN" "$IMG" | tee "$T/host"
hrc=$?
pass=$((pass + $(grep -c '^ok' "$T/host")))
hfail=$(grep -c '^FAIL' "$T/host")
[ "$hrc" != 0 ] && [ "$hfail" = 0 ] && hfail=1
fail=$((fail + hfail))
echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
