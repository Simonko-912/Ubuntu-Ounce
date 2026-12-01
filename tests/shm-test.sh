#!/bin/sh
# Shared memory under the loader, on the PC (shm.c, ipc.c, mm.c's
# VMA_SHARED):
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/shm-test.sh [image]
#
# shmtest.c (no libc, a static PIE) is built with the NDK's clang into a
# temporary directory that the loader mounts at /mnt/sd (-d). It runs under
# plain qemu-aarch64 first (Linux's answers), then under the loader: every
# line must be Linux's, except where the loader differs on purpose, which
# the line's name says as "(Linux X; loader Y)":
#   - one address per object page: the same pages mapped twice, in one
#     process or in two, are at one address; SysV attaches too;
#   - no executable shared memory (heap memory never becomes executable);
#   - a second view at another address (MAP_FIXED while mapped) is EINVAL;
#   - files in /dev/shm take no seals (tmpfs's do);
# and lines only the loader answers as Linux does, "(loader only)" (qemu-user
# ignores or refuses madvise, fails clone's namespace flags with EINVAL, and
# cannot execve an aarch64 program on this PC), with Shmem in kB. The
# checks: memfd_create and its seals, fallocate, MAP_SHARED of anonymous
# memory, memfds, /dev/zero and files (one page cache: read() and write()
# see the mappings), fork children's stores, msync, mincore, madvise,
# mremap, MAP_FIXED, SysV shmget/shmat/shmdt/shmctl and /proc/sysvipc/shm,
# POSIX shm in /dev/shm, /proc/self/fd/N reopening a memfd or a deleted file
# and running a memfd (execve: fexecve's fallback), no namespaces
# (bubblewrap's question), and a memfd passed over SCM_RIGHTS to an exec'd
# process that wakes a futex in it.
# msync and mincore call memory the program may not read unmapped (ENOMEM:
# libunwind asks them before it reads, and a fault ends the game).
#
# Every name the Linux run makes where other runs could see it (the host's
# /dev/shm, SysV keys) has the pid in it: runs at once do not meet.
#
# Then the page caches of files nothing maps (rootfs.c's retention): three
# files of the image, mapped, read and unmapped in turn, with AO_PC_KEEP_MB
# 64 (the console's 64 MiB: all stay), 1 (room for two: the least recently
# used goes) and 0 (none stays); /proc/meminfo's Cached must say so, and
# read() must still give the bytes the mappings showed.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/shmtest.c
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/shm-test.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | head -30; done
}

NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
if ! $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector -mno-outline-atomics -fPIE -nostdlib \
    -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack -Wl,-z,max-page-size=65536 \
    -Wl,-z,separate-loadable-segments -o "$T/shmtest" "$SRC" 2>"$T/cc"; then
    bad "build shmtest" "$T/cc"
    exit 1
fi
chmod 755 "$T/shmtest"

if timeout 60 qemu-aarch64 "$T/shmtest" >"$T/linux" 2>&1 && grep -q '^shmtest: done$' "$T/linux"; then
    ok "shmtest under plain qemu-aarch64 (Linux)"
else
    bad "shmtest under plain qemu-aarch64 (Linux)" "$T/linux"
fi

timeout 180 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/shmtest /mnt/sd/shmtest >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q '^shmtest: done$' "$T/out"; then
    ok "shmtest ends under the loader"
else
    [ "$rc" = 124 ] && echo "the loader did not finish (a hang)" >>"$T/out"
    [ "$rc" -ge 128 ] && echo "the loader ended with status $rc (a crash)" >>"$T/out"
    bad "shmtest under the loader (status $rc)" "$T/out" "$T/err"
fi

# Line by line: Linux's value, or the loader's where the name gives one.
python3 -I - "$T/linux" "$T/out" >"$T/cmp" <<'EOF'
import re, sys
lin = dict(l.rstrip("\n").rsplit(": ", 1) for l in open(sys.argv[1]) if ": " in l)
out = dict(l.rstrip("\n").rsplit(": ", 1) for l in open(sys.argv[2]) if ": " in l)
loader_only = {
    "under the loader": "1",
    "fork: what a child mapped goes when it exits (Shmem kB same)": "1",
    "file: MADV_REMOVE on a shared file mapping (loader only)": "0",
    "file: MADV_REMOVE punches the file (loader only)": "1",
    "MADV_FREE on shared memory (loader only)": "-22",
    "MADV_REMOVE on private memory (loader only)": "-22",
    "clone CLONE_NEWUSER (loader only)": "-1",
    "unshare CLONE_NEWNS (loader only)": "-1",
    "exec of a memfd through /proc/self/fd (loader only)": "1",
    "past the end: Shmem kB freed by the shrink and the unmap (loader only)": "252",
}
bad = 0
for k, v in lin.items():
    m = re.search(r"\(Linux (-?\d+); loader (-?\d+)", k)
    if k.endswith("(loader only)") and k not in loader_only:
        print(f"{k}: no expected value for the loader")
        bad += 1
        continue
    want = loader_only.get(k, m.group(2) if m else v)
    got = out.get(k)
    if got != want:
        bad += 1
        print(f"{k}: want {want}, got {got}")
print(f"{len(lin) - bad} of {len(lin)} lines as expected")
sys.exit(1 if bad else 0)
EOF
if [ $? = 0 ]; then ok "every answer is Linux's or the designed one ($(tail -1 "$T/cmp"))"; else bad "answers" "$T/cmp"; fi
grep -q "loader died\|flight recorder\|below zero" "$T/err" && bad "the loader reported a crash or a count below zero" "$T/err"

# Page-cache retention: three image files of 340-500 KiB, 16 KiB apart in
# size at least (any two fit in 1 MiB, the three do not).
pick='set -- $(find /usr/bin /usr/lib -maxdepth 1 -type f -size +340k -size -500k -printf "%s %p\n" | sort -n |
    awk "\$1 - last >= 16384 { print \$2; last = \$1 }" | head -3)
[ $# = 3 ] || { echo "cache: no files"; exit 0; }
exec /mnt/sd/shmtest cache "$@"'
for keep in 64 1 0; do
    AO_PC_KEEP_MB=$keep timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /usr/bin/bash -c "$pick" \
        >"$T/cache$keep" 2>"$T/cache$keep.err"
done
if grep -q "cache: no files" "$T/cache64"; then
    echo "skip  page-cache retention: no three files of 340-500 KiB in $IMG"
else
    for keep in 64 1 0; do
        f=$T/cache$keep
        p1=$(sed -n 's/^cache: pages of file 1: //p' "$f")
        p2=$(sed -n 's/^cache: pages of file 2: //p' "$f")
        p3=$(sed -n 's/^cache: pages of file 3: //p' "$f")
        got=$(sed -n 's/^cache: Cached kB: //p' "$f")
        case $keep in
            64) want=$(((p1 + p2 + p3) * 4)) what="all three files' pages stay" ;;
            1) want=$(((p2 + p3) * 4)) what="the least recently used file's pages go, the two others' stay" ;;
            0) want=0 what="no file's pages stay" ;;
        esac
        if [ -n "$p3" ] && [ "$got" = "$want" ] && grep -q "^cache: read() gives what the mappings showed: 1$" "$f"; then
            ok "page caches nothing maps, AO_PC_KEEP_MB=$keep: $what (Cached $got kB), read() as before"
        else
            echo "want Cached $want kB" >>"$f"
            bad "page caches nothing maps, AO_PC_KEEP_MB=$keep: $what" "$f" "$f.err"
        fi
    done
fi
# A page cache holds what mappings need: a read-only page of a big image
# file costs a page (and shows the file); a writable mapping of a rootfs
# file makes its cache whole (as its first write() would read it all in).
big=$(timeout 60 qemu-aarch64 "$BIN" "$IMG" /usr/bin/bash -c \
    'find /usr/lib -maxdepth 1 -type f -size +2M -size -64M | head -1' 2>/dev/null)
if [ -z "$big" ]; then
    echo "skip  a page cache holds what mappings need: no file of 2-64 MiB in $IMG"
else
    timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/shmtest rwindow "$big" >"$T/rw" 2>"$T/rw.err"
    if grep -q "^rwindow: Cached kB grew by: 4$" "$T/rw" && grep -q "^rwindow: the mapping shows the file: 1$" "$T/rw"; then
        ok "a read-only page of $big costs a page of page cache, and shows the file"
    else
        bad "a read-only page of $big costs a page of page cache, and shows the file" "$T/rw" "$T/rw.err"
    fi
    timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/shmtest window /tmp/w.bin 8 >"$T/ww" 2>"$T/ww.err"
    if grep -q "^window: Cached kB grew by: 8192$" "$T/ww" && grep -q "^window: the store is the file's: 1$" "$T/ww"; then
        ok "a writable page of an 8 MiB rootfs file makes its page cache whole, and the store is the file's"
    else
        bad "a writable page of an 8 MiB rootfs file makes its page cache whole" "$T/ww" "$T/ww.err"
    fi
fi
echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
