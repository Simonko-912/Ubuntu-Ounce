#!/bin/sh
# Builds arch-ounce-probe.nro for the console:
#
#   probe/build.sh          (DEVKITPRO defaults to ~/devkitpro-20261117)
#   probe/build.sh clean
#
# Its romfs holds the files the tests map: payload.so (built here with the
# NDK) and, from verified Arch Linux ARM packages, libz.so.1,
# ld-linux-aarch64.so.1 and libc.so.6. build-host.sh runs the same tests
# on the PC first.
set -eu
cd "$(dirname "$0")"
export DEVKITPRO=${DEVKITPRO:-$HOME/devkitpro-20261117}
export PATH="$DEVKITPRO/tools/bin:$DEVKITPRO/devkitA64/bin:$PATH"
if [ "${1:-}" = clean ]; then
    make clean
    rm -rf romfs
    exit 0
fi
./build-host.sh --no-run
mkdir -p romfs
cp ../build/probe-host/files/* romfs/
make
ls -l arch-ounce-probe.nro
