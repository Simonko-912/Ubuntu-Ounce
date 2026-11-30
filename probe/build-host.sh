#!/bin/sh
# Builds and runs the probe's tests on the PC (qemu-aarch64 runs them):
#
#   probe/build-host.sh [--no-run]
#
# The payload library is built with the NDK; the Arch Linux ARM files come
# from the package cache (tools/alarm_fetch.py fetches them).
set -eu
cd "$(dirname "$0")"
. ../tools/ndk-env.sh
OUT=../build/probe-host
mkdir -p "$OUT/files"

# The payload: a libc-free shared library, laid out like GNU ld's output
# (64 KiB maximum page size), with no packed relocations.
$NDK_CC -O2 -fPIC -shared -nostdlib -Wl,-z,max-page-size=65536 -Wl,-z,nopack-relative-relocs \
    -Wl,--hash-style=both -o "$OUT/files/payload.so" payload/payload.c payload/payload_asm.S

# Arch Linux ARM's zlib and glibc, from verified packages.
python3 -I ../tools/alarm_fetch.py zlib glibc >/dev/null
CACHE=${ARCHOUNCE_CACHE:-$HOME/.cache/arch-ounce}
tmp=$(mktemp -d)
for p in "$CACHE"/pkg/zlib-*-aarch64.pkg.tar.* "$CACHE"/pkg/glibc-[0-9]*-aarch64.pkg.tar.*; do
    case "$p" in *.sig) continue ;; esac
    bsdtar -xf "$p" -C "$tmp" usr/lib 2>/dev/null || true
done
cp -L "$tmp/usr/lib/libz.so.1" "$tmp/usr/lib/ld-linux-aarch64.so.1" "$tmp/usr/lib/libc.so.6" "$OUT/files/"
rm -rf "$tmp"

SRC=../loader/src
$NDK_CC -static -O2 -g -Wall -Wextra -Wno-unused-parameter -DAO_HOST -I$SRC \
    -o "$OUT/probe-host" host/main_host.c source/ptests.c \
    $SRC/image.c $SRC/minireloc.c $SRC/arena.c $SRC/backend_host.c $SRC/entry.S
echo "built $OUT/probe-host"
[ "${1:-}" = --no-run ] && exit 0
qemu-aarch64 "$OUT/probe-host" "$OUT/files"
