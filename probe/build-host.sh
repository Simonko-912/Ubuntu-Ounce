#!/bin/sh
# Builds and runs the probe's tests on the PC (qemu-aarch64 runs them):
#
#   probe/build-host.sh [--no-run]
#
# The payload library is built with the NDK; the Ubuntu files come
# from the package cache (tools/apt_fetch.py fetches them).
set -eu
cd "$(dirname "$0")"
. ../tools/ndk-env.sh
OUT=../build/probe-host
mkdir -p "$OUT/files"
OUT=$(cd "$OUT" && pwd)

# The payload: a libc-free shared library, laid out like GNU ld's output
# (64 KiB maximum page size), with no packed relocations.
$NDK_CC -O2 -fPIC -shared -nostdlib -Wl,-z,max-page-size=65536 -Wl,-z,nopack-relative-relocs \
    -Wl,--hash-style=both -o "$OUT/files/payload.so" payload/payload.c payload/payload_asm.S

# Ubuntu's zlib and glibc, from verified packages.
python3 -I ../tools/apt_fetch.py zlib1g libc6 >/dev/null
CACHE=${AO_PKG_CACHE:-${AO_CACHE:-$HOME/.cache/ubuntu-ounce}}
tmp=$(mktemp -d)
for p in "$CACHE"/pkg/zlib1g_*_arm64.deb "$CACHE"/pkg/libc6_*_arm64.deb; do
    bsdtar -xf "$p" -C "$tmp" data.tar.zst
    bsdtar -xf "$tmp/data.tar.zst" -C "$tmp"
    rm -f "$tmp/data.tar.zst"
done
find "$tmp" \( -name 'libz.so.1*' -o -name 'ld-linux-aarch64.so.1*' -o -name 'libc.so.6*' \) \
    -exec cp -L {} "$OUT/files/" \;
rm -rf "$tmp"

SRC=../loader/src
$NDK_CC -static -O2 -g -Wall -Wextra -Wno-unused-parameter -DAO_HOST -I$SRC \
    -o "$OUT/probe-host" host/main_host.c source/ptests.c \
    $SRC/image.c $SRC/minireloc.c $SRC/arena.c $SRC/backend_host.c $SRC/entry.S
echo "built $OUT/probe-host"
[ "${1:-}" = --no-run ] && exit 0
qemu-aarch64 "$OUT/probe-host" "$OUT/files"
