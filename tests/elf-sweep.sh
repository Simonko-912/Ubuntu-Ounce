#!/bin/sh
# The image sweep: every ELF program and shared library of an image mapped
# under the PC loader, as Linux programs would have them mapped, several
# loaders at once (tools/elf_sweep.py run says how). A library is preloaded
# into /usr/bin/true, so ld.so maps, relocates and starts it and what it
# needs; a program is started as ldd starts it, so execve maps it and ld.so
# its libraries, and none of its own code runs. A mapping the loader
# refuses ("no unmapped gap after the code", stubs out of a branch's reach,
# islands that do not fit), a loader that faults and a file that hangs
# fail the sweep; a library missing from the image, or a symbol a plugin
# wants from its program, is what ld.so says on Linux too, and does not.
# A fault in the guest's own code is run again on plain Linux (qemu-aarch64
# with the image's files as its root): one that Linux has too is listed as
# LINUX and does not fail (iptables' target plugins, preloaded).
# Fixed-address programs (ET_EXEC: gcc's, go's) are listed: no loader that
# places images can run them.
#
#   tests/elf-sweep.sh [image]     (default build/rootfs-full.lximg)
#
#   AO_BIN=path    the loader (default build/host/ubuntu-ounce-host)
#   AO_JOBS=N      loaders at once (default 8)
#
# First trapfarm.S, built with the NDK twice (with a gap after its code,
# and with none): its 120 002 traps get shared stubs (in the gaps, in
# islands), its svc stubs of their own. Its svc must come back, and its
# traps end it as on Linux (SIGTRAP, SIGILL), the log saying which kind.
# Then the image's files through elf_sweep.py's model of image.c, offline
# (check): it must agree that every one maps.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-full.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-full.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/elf-sweep.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
rc=0
echo "== traps that share stubs (trapfarm)"
NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
for v in gap nogap; do
    if [ "$v" = gap ]; then
        L="-Wl,-z,max-page-size=65536 -Wl,-z,separate-loadable-segments"
    else
        L="-Wl,-z,max-page-size=4096 -Wl,-z,noseparate-code"
    fi
    # shellcheck disable=SC2086
    if ! $NDK_CC -nostdlib -static-pie -fPIE -Wl,--no-dynamic-linker -Wl,-z,noexecstack $L \
        -o "$T/trapfarm-$v" "$HERE/trapfarm.S" 2>"$T/cc"; then
        echo "FAIL  build trapfarm ($v)"; sed 's/^/      /' "$T/cc"; rc=1; continue
    fi
    for a in "" t h; do
        out=$(timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" "/mnt/sd/trapfarm-$v" $a 2>"$T/err")
        st=$?
        case $a in
        "") want="0 svc ok"; why="" ;;
        t) want="133 "; why="a trap instruction (brk) in /mnt/sd/trapfarm-$v, one of its 120002 that share a stub" ;;
        h) want="132 "; why="a trap instruction (hlt, hvc or smc) in /mnt/sd/trapfarm-$v, one of its 120002" ;;
        esac
        if [ "$st $out" = "$want" ] && { [ -z "$why" ] || grep -qF "$why" "$T/err"; }; then
            echo "ok    trapfarm ($v) ${a:-svc}: status $st"
        else
            echo "FAIL  trapfarm ($v) ${a:-svc}: status $st, output '$out'"
            sed 's/\x1b\[[0-9;]*m//g; s/^/      /' "$T/err" | tail -5
            rc=1
        fi
    done
done
echo "== the model of image.c, offline"
python3 -I -B tools/elf_sweep.py check "$IMG" >"$T/check" 2>&1 || rc=1
grep -v 'ET_EXEC' "$T/check" | tail -20
echo "== under the loader"
python3 -I -B tools/elf_sweep.py run --bin "$BIN" --jobs "${AO_JOBS:-8}" --linux-root "$T/linux" "$IMG" || rc=1
exit $rc
