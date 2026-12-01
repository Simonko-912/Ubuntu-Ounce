#!/bin/sh
# Processes, signals and terminals as Qt and KDE programs use them
# (proc-edge.c), on the PC:
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/proc-edge-test.sh [image]
#
# proc-edge.c (no libc, a static PIE) is built with the NDK's clang into a
# temporary directory that the loader mounts at /mnt/sd (-d). Its cases run
# under plain qemu-aarch64 first: Linux's own answers, which the loader must
# give too (plain qemu skips the ones it cannot run: an aarch64 execve,
# RLIMIT_STACK). Then, under the loader:
#   - proc-edge check: Qt's fork handshake on an eventfd, signals that no
#     handler runs for (an ignored SIGPIPE, a caught SIGUSR1), a fork child
#     with threads of its own (Kate's daemon()), /dev/tty and TIOCNOTTY,
#     RLIMIT_STACK and RLIMIT_NOFILE, per-thread names;
#   - proc-edge churn: 4200 short threads while 16 others check their
#     thread ids (the PC's contexts are found by host thread id: two
#     threads given one context ran each other's calls, and the loader
#     crashed);
#   - proc-edge fault: a fault in guest code, with the guest's thread
#     pointer, must print the crash report (it hung without a word);
#   - proc-edge nosys: an unimplemented call made 600 times is logged once.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/proc-edge.c
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/proc-edge.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | tail -20; done
}

NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
if ! $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector -mno-outline-atomics -fPIE -nostdlib \
    -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack -Wl,-z,max-page-size=65536 \
    -Wl,-z,separate-loadable-segments -o "$T/proc-edge" "$SRC" 2>"$T/cc"; then
    bad "build proc-edge" "$T/cc"
    exit 1
fi
chmod 755 "$T/proc-edge"

if (cd "$T" && timeout 60 qemu-aarch64 "$T/proc-edge" check) >"$T/out" 2>&1 && grep -q '^proc-edge: all ok$' "$T/out"; then
    ok "proc-edge check under plain qemu-aarch64 (Linux)"
else
    bad "proc-edge check under plain qemu-aarch64 (Linux)" "$T/out"
fi

run() {   # run NAME TIMEOUT MODE: the loader, with proc-edge at /mnt/sd
    timeout "$2" qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/proc-edge "$3" >"$T/out" 2>"$T/err"
}

run check 120 check
rc=$?
if [ "$rc" = 0 ] && grep -q '^proc-edge: all ok$' "$T/out"; then
    ok "proc-edge check under the loader"
else
    [ "$rc" = 124 ] && echo "the loader did not finish (a hang: a fork child waits for its parent?)" >>"$T/out"
    [ "$rc" -ge 128 ] && [ "$rc" != 124 ] && echo "the loader ended with status $rc (a crash)" >>"$T/out"
    bad "proc-edge check under the loader (status $rc)" "$T/out" "$T/err"
fi

run churn 120 churn
rc=$?
if [ "$rc" = 0 ] && grep -q '^proc-edge: churn: 0 wrong' "$T/out"; then
    ok "4200 short threads: every thread keeps its own context"
else
    [ "$rc" = 124 ] && echo "the loader did not finish (it crashed, and its crash report hung?)" >>"$T/out"
    bad "4200 short threads: every thread keeps its own context (status $rc)" "$T/out" "$T/err"
fi

(run fault 60 fault) 2>/dev/null   # (the shell's "Segmentation fault" line is expected)
rc=$?
if [ "$rc" != 124 ] && grep -q 'the loader died: signal 11 .*proc-edge, in its own code' "$T/err" &&
    grep -q 'the pc is in /mnt/sd/proc-edge at ' "$T/err"; then
    ok "a fault in guest code prints the crash report"
else
    [ "$rc" = 124 ] && echo "the loader did not end (its crash report hung)" >>"$T/err"
    bad "a fault in guest code prints the crash report (status $rc)" "$T/err"
fi

run nosys 60 nosys
rc=$?
n=$(grep -c 'system call 280 (bpf) is not implemented' "$T/err")
if [ "$rc" = 0 ] && [ "$n" = 1 ]; then
    ok "an unimplemented call made 600 times is logged once"
else
    echo "logged $n time(s)" >>"$T/out"
    bad "an unimplemented call made 600 times is logged once (status $rc)" "$T/out"
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
