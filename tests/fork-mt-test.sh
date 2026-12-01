#!/bin/sh
# fork from a multithreaded program under the loader (proc.c holds the
# parent's other threads while the child runs in its memory), on the PC:
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests-new/fork-mt-test.sh [image]
#
# fork-mt.c (no libc, a static PIE) is built with the NDK's clang into a
# temporary directory that the loader mounts at /mnt/sd (-d). It runs under
# plain qemu-aarch64 first: Linux's own answers, which the loader must give
# too. Then, under the loader:
#   - fork-mt check: a sibling that spins in its own code, one that makes
#     calls, one blocked in read() on a pipe the child writes, one that maps
#     memory if it ever runs while the child does; a grandchild; two threads
#     that fork at once. The loader must not die either.
#   - fork-mt stdin: a thread waits in read() on the terminal (stdin) while
#     another forks; the input comes while the child runs;
#   - fork-mt exec: a sibling calls execve while the main thread forks;
#   - fork-mt mapshared: a fork child's write to a MAP_SHARED page, before
#     its execve, stays for the parent and the siblings it held;
#   - the quit (AO_QUIT_AFTER) while the child sleeps and the siblings are
#     held: every program must end on SIGKILL;
#   - the same while the child keeps making calls (SIGKILL as it enters one);
#   - the same with AO_QUIT_FREEZE: every thread must end on k_frozen;
#   - fork-mt bigfork: a fork whose copy of the writable memory cannot be
#     had fails with ENOMEM and leaves nothing behind.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/fork-mt.c
# The project (its build/ has the images): the parent of this directory,
# or AO_ROOT (a work copy's tests-new/ has none next to it).
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/fork-mt.XXXXXX")
trap 'rm -rf "$T"' EXIT
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | head -20; done
}

NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
# 64 KiB segments, as the distribution's programs have: image.c puts its
# stubs in the unmapped gap after the code.
if ! $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector -mno-outline-atomics -fPIE -nostdlib \
    -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack -Wl,-z,max-page-size=65536 \
    -Wl,-z,separate-loadable-segments -o "$T/fork-mt" "$SRC" 2>"$T/cc"; then
    bad "build fork-mt" "$T/cc"
    exit 1
fi
chmod 755 "$T/fork-mt"

# Linux's answers (qemu-aarch64 runs it as the PC's kernel would).
if timeout 60 qemu-aarch64 "$T/fork-mt" check >"$T/linux" 2>&1; then
    ok "fork-mt check under plain qemu-aarch64 (Linux)"
else
    bad "fork-mt check under plain qemu-aarch64 (Linux)" "$T/linux"
fi

# The loader: same answers, and it must end by itself (no crash, no hang).
timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt check >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q '^fork-mt: all ok$' "$T/out"; then
    ok "fork-mt check under the loader"
else
    [ "$rc" = 124 ] && echo "the loader did not finish (a hang)" >>"$T/out"
    [ "$rc" -ge 128 ] && echo "the loader ended with status $rc (a crash)" >>"$T/out"
    bad "fork-mt check under the loader (status $rc)" "$T/out" "$T/err"
fi

# A thread waits for the terminal (the PC's console: stdin) while another
# forks; the input comes while the child runs.
(sleep 1; echo hello) | timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt stdin >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q '^fork-mt: all ok$' "$T/out"; then
    ok "a thread reading the terminal while another forks"
else
    bad "a thread reading the terminal while another forks (status $rc)" "$T/out" "$T/err"
fi

# A shared page (MAP_SHARED|MAP_ANONYMOUS): the child's write before execve
# stays for the parent and the siblings, held or not (Linux's answer first).
if timeout 60 qemu-aarch64 "$T/fork-mt" mapshared >"$T/linux" 2>&1 && grep -q '^fork-mt: all ok$' "$T/linux"; then
    timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt mapshared >"$T/out" 2>"$T/err"
    rc=$?
    if [ "$rc" = 0 ] && grep -q '^fork-mt: all ok$' "$T/out"; then
        ok "a fork child's write to a shared page stays for the parent and its held siblings"
    else
        bad "a fork child's write to a shared page stays for the parent and its held siblings (status $rc)" "$T/out" "$T/err"
    fi
else
    bad "fork-mt mapshared under plain qemu-aarch64 (Linux)" "$T/linux"
fi

# A sibling calls execve while the main thread forks without end: the exec
# must not give up the memory a fork child runs in (it waits, held).
timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt exec >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q "^fork-mt: exec'd$" "$T/out"; then
    ok "a sibling's execve while another thread forks"
else
    bad "a sibling's execve while another thread forks (status $rc)" "$T/out" "$T/err"
fi

# The quit with SIGKILL, while the child sleeps and both siblings are held.
AO_QUIT_AFTER=3 timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt quit >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q 'quit: 0 program(s) left' "$T/err"; then
    ok "the quit (SIGKILL) ends a process whose fork child sleeps"
else
    bad "the quit (SIGKILL) ends a process whose fork child sleeps (status $rc)" "$T/out" "$T/err"
fi

# The same with a child that makes calls without end: SIGKILL finds it as it
# enters one (ao_dispatch's start), and its thread goes back to the parent,
# which ends at its next call.
AO_QUIT_AFTER=3 timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt quit-calls >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q 'quit: 0 program(s) left' "$T/err"; then
    ok "the quit (SIGKILL) ends a process whose fork child keeps making calls"
else
    bad "the quit (SIGKILL) ends a process whose fork child keeps making calls (status $rc)" "$T/out" "$T/err"
fi

# The quit's last resort: k_frozen, without SIGKILL first.
AO_QUIT_AFTER=3 AO_QUIT_FREEZE=1 timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt quit \
    >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q 'freeze: 0 thread(s) left' "$T/err"; then
    ok "the quit (k_frozen) ends every thread, the held ones too"
else
    bad "the quit (k_frozen) ends every thread, the held ones too (status $rc)" "$T/out" "$T/err"
fi

# A fork whose copy of the writable memory cannot be had (M1): the address
# space is limited to 256 MiB above the loader's size once the program has
# mapped 512 MiB (measured in a first run, which is then killed). The fork
# must fail with ENOMEM, a smaller one work afterwards, and the quit find no
# process left behind.
mkfifo "$T/fifo"
qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fork-mt bigfork <"$T/fifo" >"$T/out" 2>"$T/err" &
q=$!
exec 9>"$T/fifo"
i=0
while [ $i -lt 300 ] && ! grep -q 'fork-mt: ready' "$T/out"; do
    sleep 0.1
    i=$((i + 1))
done
vm=$(awk '/^VmSize/ { print $2 }' /proc/$q/status 2>/dev/null)
kill -9 $q 2>/dev/null
wait $q 2>/dev/null
exec 9>&-
if [ -z "$vm" ]; then
    bad "a fork whose copy does not fit fails with ENOMEM (no size measured)" "$T/out" "$T/err"
else
    (ulimit -v $((vm + 262144)) && echo go | AO_QUIT_AFTER=6 timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" \
        /mnt/sd/fork-mt bigfork) >"$T/out" 2>"$T/err"
    rc=$?
    if [ "$rc" = 0 ] && grep -q 'failed with ENOMEM' "$T/out" && grep -q 'a small fork after it works' "$T/out" &&
        grep -q 'quit: 0 program(s) left' "$T/err"; then
        ok "a fork whose copy does not fit fails with ENOMEM, leaving nothing behind"
    else
        bad "a fork whose copy does not fit fails with ENOMEM, leaving nothing behind (status $rc)" "$T/out" "$T/err"
    fi
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
