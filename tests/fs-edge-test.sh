#!/bin/sh
# Edge cases of the file system calls (fs-edge.c), on the PC:
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/fs-edge-test.sh [image]
#
# fs-edge.c (no libc, a static PIE) is built with the NDK's clang into a
# temporary directory that the loader mounts at /mnt/sd (-d). It runs under
# plain qemu-aarch64 first, in that directory: Linux's own answers, which
# the loader must give too. Then under the loader, in the guest's /tmp
# (/mnt/sd has no symlinks). Then systemd-tmpfiles, which tripped on one of
# these cases, must create everything in a full image (when one is there).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/fs-edge.c
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/fs-edge.XXXXXX") || exit 1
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
if ! $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector -mno-outline-atomics -fPIE -nostdlib \
    -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack -Wl,-z,max-page-size=65536 \
    -Wl,-z,separate-loadable-segments -o "$T/fs-edge" "$SRC" 2>"$T/cc"; then
    bad "build fs-edge" "$T/cc"
    exit 1
fi
chmod 755 "$T/fs-edge"

mkdir -p "$T/linux"
if timeout 60 qemu-aarch64 "$T/fs-edge" "$T/linux" >"$T/out" 2>&1 && grep -q '^fs-edge: all ok$' "$T/out"; then
    ok "fs-edge under plain qemu-aarch64 (Linux)"
else
    bad "fs-edge under plain qemu-aarch64 (Linux)" "$T/out"
fi

timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/fs-edge /tmp >"$T/out" 2>"$T/err"
rc=$?
if [ "$rc" = 0 ] && grep -q '^fs-edge: all ok$' "$T/out"; then
    ok "fs-edge under the loader"
else
    bad "fs-edge under the loader (status $rc)" "$T/out" "$T/err"
fi

FULL=build/rootfs-m2.lximg
if [ -f "$FULL" ]; then
    timeout 300 qemu-aarch64 "$BIN" -s "$T/state" "$FULL" /usr/bin/bash -c \
        'systemd-tmpfiles --create; echo "rc=$?"; readlink /etc/mtab /var/run' >"$T/out" 2>"$T/err"
    if grep -q '^rc=0$' "$T/out" && grep -q '^\.\./proc/self/mounts$' "$T/out"; then
        ok "systemd-tmpfiles --create in $FULL"
    else
        bad "systemd-tmpfiles --create in $FULL" "$T/out" "$T/err"
    fi
else
    echo "skip  (systemd-tmpfiles: no $FULL)"
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
