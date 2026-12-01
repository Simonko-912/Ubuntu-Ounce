#!/bin/sh
# The quit (+ on the console) is not held up by storage: a save that a
# program's sync() runs, or a program's big read or write on /mnt/sd, stops
# between two pieces once the program is killed or the quit gave up on the
# programs; the state saved before stays whole, with no torn manifest left
# beside it (the final save writes the rest). When the loader leaves,
# a file still in use by a program that will not end is left open after a
# few seconds instead of waited for. A big mapping of a /mnt/sd file being
# read in, or written back by msync, stops between two pieces too. On the
# PC (host/main.c):
#   AO_QUIT_AFTER=s       what the console does on +: SIGKILL to every
#                          program, 3 s for them to end (exit 3 if not);
#   AO_QUIT_FREEZE=1      its last resort instead: k_frozen, every wait
#                          woken, 2 s for the threads to end (exit 4 if not);
#   AO_PERSIST_TEST_DELAY a pause after each piece a save writes (ms);
#   AO_HOSTFS_TEST_DELAY  /mnt/sd moves data at ms per MiB (a slow card).
#
#   tests/storage-quit-test.sh [image]     (default build/rootfs-m1.lximg)
#
# Scratch files: build/storage-quit-test/ (made again each time). About a
# minute.
set -u
cd "$(dirname "$0")/.."
# (A copy of this file kept outside tests/ finds the project through
# AO_ROOT.)
[ -f build/rootfs-m1.lximg ] || cd "${AO_ROOT:-/home/desktop/Documents/ubuntu-ounce}" || exit 2
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
W=build/storage-quit-test
pass=0
fail=0

rm -rf "$W"
mkdir -p "$W"

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/      /'
    sed 's/\x1b\[[0-9;]*m//g; s/^/      stderr: /' "$W/err" | tail -6
}
check() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "wanted: $2
got:    $3"; fi; }
has() { if grep -q "$2" "$W/err"; then ok "$1"; else bad "$1" "the log has no \"$2\""; fi; }
# qrun [NAME=VALUE...] ARGS...: the loader with ARGS, and those variables in
# its environment (passed on with env: some shells keep an assignment made
# in front of a function call); output in $W/out, the log in $W/err, the
# exit status in $rc and the time it took in $ms.
qrun() {
    vars=
    while [ $# -gt 0 ]; do
        case $1 in
        *=*) vars="$vars $1"; shift ;;
        *) break ;;
        esac
    done
    t0=$(date +%s%N)
    timeout 300 env $vars qemu-aarch64 "$BIN" "$@" >"$W/out" 2>"$W/err"
    rc=$?
    ms=$((($(date +%s%N) - t0) / 1000000))
}
# The blob files in the state directory are exactly those its newest
# complete manifest names (as in persist-test.sh).
refs_match() {
    python3 -I - "$1" <<'EOF'
import os, struct, sys
d = sys.argv[1]
best = None
for s in (0, 1):
    try:
        b = open(os.path.join(d, "manifest.%d" % s), "rb").read()
    except OSError:
        continue
    if len(b) < 80 or b[:8] != b"NX2STAT1" or b[-8:] != b"NX2END\0\0":
        continue
    gen, nxt, fp, blen, nn, nd = struct.unpack_from("<QQQQII", b, 16)
    if blen == len(b) - 80 and (best is None or gen > best[0]):
        best = (gen, b[64:64 + blen], nn)
refs = set()
if best:
    body, pos = best[1], 0
    for _ in range(best[2]):
        _tag, _id, origin, ck, _ino = struct.unpack_from("<BIBBQ", body, pos)
        pos += 15
        if origin:
            _lx, plen = struct.unpack_from("<IH", body, pos)
            pos += 6 + (0 if plen == 0xffff else plen)
        pos += 16 + 40
        if ck == 1:
            refs.add(struct.unpack_from("<Q", body, pos)[0])
            pos += 16
        elif ck == 2:
            pos += 2 + struct.unpack_from("<H", body, pos)[0]
files = set()
for root, _, names in os.walk(os.path.join(d, "data")):
    files |= {int(n, 16) for n in names}
print("same" if refs == files else "named %d, on the card %d: %d missing, %d extra" %
      (len(refs), len(files), len(refs - files), len(files - refs)))
EOF
}

# Saves in a program's sync() that the quit comes in the middle of (each
# piece written is followed by a pause of 1 s):
#   BLOBS     32 MiB of contents: 8 s of blobs, from about 2.5 s in;
#   MANIFEST  1000 small files: a pack, then about 25 s of manifest (4 KiB
#             pieces), from about 3.5 s in.
BLOBS='dd if=/dev/zero of=/root/big bs=1M count=32 status=none; echo v2 > /root/gen; sleep 2; sync; echo not-reached'
MANIFEST='mkdir /root/m; for i in $(seq 1000); do echo $i > /root/m/f$i; done; echo v2 > /root/gen; sleep 2; sync; echo not-reached'

# sync_quit NAME FREEZE AFTER SCRIPT: the quit (FREEZE: its last resort)
# AFTER seconds into SCRIPT; then the next start must have the state from
# before it, and no torn manifest.
sync_quit() {
    S=$W/state-$1
    qrun -s "$S" "$IMG" /usr/bin/bash -c 'echo v1 > /root/gen; sync'
    if [ -n "$2" ]; then
        qrun AO_PERSIST_TEST_DELAY=1000 AO_QUIT_AFTER=$3 AO_QUIT_FREEZE=1 -s "$S" "$IMG" /usr/bin/bash -c "$4"
        check "$1: every thread ended within the freeze's 2 s (exit status)" "0" "$rc"
        has "$1: the freeze left no thread" "freeze: 0 thread(s) left"
    else
        qrun AO_PERSIST_TEST_DELAY=1000 AO_QUIT_AFTER=$3 -s "$S" "$IMG" /usr/bin/bash -c "$4"
        check "$1: every program ended within the quit's 3 s (exit status)" "0" "$rc"
        has "$1: the quit left no program" "quit: 0 program(s) left"
    fi
    if grep -q "persist: saving generation 2" "$W/err" && ! grep -q "persist: saved generation 2" "$W/err"; then
        ok "$1: the quit came while sync() was saving"
    else
        bad "$1: the quit came while sync() was saving"
    fi
    if [ "$4" = "$MANIFEST" ]; then
        has "$1: ... and writing its manifest" "persist: writing manifest"
    fi
    has "$1: the save stopped part-way" "generation 2 was not finished: the program that asked for it is ending"
    qrun -s "$S" "$IMG" /usr/bin/bash -c 'cat /root/gen; [ ! -e /root/big ] && [ ! -e /root/m ] && echo none-of-it'
    check "$1: the next start has the state saved before" "v1
none-of-it" "$(cat "$W/out")"
    if grep -q "incomplete or damaged" "$W/err"; then
        bad "$1: no torn manifest is left"
    else
        ok "$1: no torn manifest is left"
    fi
    has "$1: the stopped save's blobs are deleted at that start" "persist: removed [0-9]* blob(s) the saved state does not need"
    check "$1: the blobs in the state directory are the ones the manifest names" "same" "$(refs_match "$S")"
}

echo "== sync() writing blobs when the quit kills the programs"
sync_quit blobs-kill "" 6 "$BLOBS"
echo "== sync() writing blobs when the quit gives up on the programs (k_frozen)"
sync_quit blobs-freeze 1 6 "$BLOBS"
echo "== sync() writing its manifest when the quit kills the programs"
sync_quit manifest-kill "" 7 "$MANIFEST"

echo "== a big write to /mnt/sd when the quit kills the programs"
mkdir -p "$W/sd"
qrun AO_HOSTFS_TEST_DELAY=300 AO_QUIT_AFTER=3 -d "$W/sd" "$IMG" /usr/bin/bash -c \
    'dd if=/dev/zero of=/mnt/sd/big bs=32M count=1 iflag=fullblock status=none; echo not-reached'
check "every program ended within the quit's 3 s (exit status)" "0" "$rc"
has "the quit left no program" "quit: 0 program(s) left"
size=$(stat -c %s "$W/sd/big" 2>/dev/null || echo 0)
if [ "$size" -gt 0 ] && [ "$size" -lt 33554432 ]; then
    ok "the write stopped part-way ($size bytes of 33554432)"
else
    bad "the write stopped part-way" "$size bytes"
fi

echo "== a big read from /mnt/sd when the quit gives up on the programs"
head -c 33554432 /dev/zero > "$W/sd/in"
qrun AO_HOSTFS_TEST_DELAY=300 AO_QUIT_AFTER=3 AO_QUIT_FREEZE=1 -d "$W/sd" "$IMG" /usr/bin/bash -c \
    'dd if=/mnt/sd/in of=/dev/null bs=32M count=1 iflag=fullblock status=none; echo not-reached'
check "every thread ended within the freeze's 2 s (exit status)" "0" "$rc"
has "the freeze left no thread" "freeze: 0 thread(s) left"

# A file mapped MAP_SHARED on /mnt/sd: its pages are read in when it is
# mapped, and msync writes the stores back, both a piece at a time without
# k_lock, as a read or write is (tests/shmtest.c's bigmap and dirty modes,
# 64 MiB at 100 ms per MiB: 6.4 s each). The quit stops them between two
# pieces.
if (NDK_BIN=$W/ndk-bin . tools/ndk-env.sh && $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector \
    -mno-outline-atomics -fPIE -nostdlib -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack \
    -Wl,-z,max-page-size=65536 -Wl,-z,separate-loadable-segments -o "$W/sd/shmtest" tests/shmtest.c) 2>"$W/err"; then
    head -c 67108864 /dev/zero > "$W/sd/map.bin"
    for what in "bigmap /mnt/sd/map.bin:mmap reading a 64 MiB file in" "dirty /mnt/sd/dirty.bin 64:msync writing 64 MiB back"; do
        args=${what%%:*}
        what=${what#*:}
        echo "== $what when the quit kills the programs"
        qrun AO_HOSTFS_TEST_DELAY=100 AO_QUIT_AFTER=3 -d "$W/sd" "$IMG" /mnt/sd/shmtest $args
        check "every program ended within the quit's 3 s (exit status)" "0" "$rc"
        has "the quit left no program" "quit: 0 program(s) left"
        check "the quit came in the middle" "yes" "$(grep -q "starts" "$W/out" && echo yes)"
        echo "== $what when the quit gives up on the programs"
        qrun AO_HOSTFS_TEST_DELAY=100 AO_QUIT_AFTER=3 AO_QUIT_FREEZE=1 -d "$W/sd" "$IMG" /mnt/sd/shmtest $args
        check "every thread ended within the freeze's 2 s (exit status)" "0" "$rc"
        has "the freeze left no thread" "freeze: 0 thread(s) left"
    done
    rm -f "$W/sd/map.bin" "$W/sd/dirty.bin"
else
    bad "build shmtest"
fi

echo "== the loader leaves while a program still writes to /mnt/sd"
# pid 1 ends after 1 s; the writer it left behind would take 9.6 s more.
qrun AO_HOSTFS_TEST_DELAY=300 -d "$W/sd" "$IMG" /usr/bin/bash -c \
    '(dd if=/dev/zero of=/mnt/sd/bg bs=32M count=1 iflag=fullblock status=none &); sleep 1; echo pid1-done'
check "pid 1 ended" "pid1-done" "$(cat "$W/out")"
if [ "$rc" = 0 ] && [ "$ms" -lt 7500 ]; then
    ok "the loader left without waiting for the write ($ms ms)"
else
    bad "the loader left without waiting for the write" "exit status $rc after $ms ms"
fi
has "the file still in use is reported" "1 file(s) on /mnt/sd still in use by a program that did not end: left open"

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
