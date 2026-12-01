#!/bin/sh
# Builds the loader for the PC (a static aarch64 program that qemu-aarch64
# runs):
#
#   loader/build-host.sh                     -> build/host/ubuntu-ounce-host
#
# Every src/*.c is compiled except the console-only ones (*_nx.c) and the
# probe's minireloc.c, so a new module needs no change here. Name a file
# *_host.c if it is for the PC only.
#
#   AO_OUT=path        another output (parallel work: build/host-<you>/...)
#   AO_SKIP="a.c b.c"  leave these out (their hooks' weak defaults apply)
#
# Then, for example:
#   qemu-aarch64 build/host/ubuntu-ounce-host build/rootfs-m1.lximg /usr/bin/bash
set -eu
cd "$(dirname "$0")"
. ../tools/ndk-env.sh
OUT=${AO_OUT:-../build/host/ubuntu-ounce-host}
mkdir -p "$(dirname "$OUT")"
S=src
files=""
for f in $S/*.c; do
    b=$(basename "$f")
    case "$b" in
        *_nx.c | minireloc.c) continue ;;
    esac
    case " ${AO_SKIP:-} " in
        *" $b "*) continue ;;
    esac
    files="$files $f"
done
# ../gpu: the guest Vulkan driver's ABI (ao_gpu_abi.h); sys.c knows its
# system call, which answers ENOSYS here (no GPU on the PC).
$NDK_CC -static -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -DAO_HOST -I$S -I../gpu \
    -o "$OUT" host/main.c $files $S/entry.S
echo "built $OUT"
