#!/bin/sh
# Sourced by the build scripts: finds an Android NDK (r27 or newer) for the
# PC-side aarch64 builds (static programs run under qemu-aarch64, and the
# probe's payload library), and sets NDK_CC.
#
#   ANDROID_NDK=/path/to/ndk   overrides the search.
ndk_prebuilt() { echo "$1/toolchains/llvm/prebuilt/linux-x86_64"; }
if [ -z "${ANDROID_NDK:-}" ]; then
    for d in "$HOME"/Android/Sdk/ndk/* "$HOME"/Unity/Hub/Editor/*/Editor/Data/PlaybackEngines/AndroidPlayer/NDK; do
        [ -d "$(ndk_prebuilt "$d")/sysroot" ] && ANDROID_NDK=$d
    done
fi
if [ -z "${ANDROID_NDK:-}" ]; then
    # No NDK here: fall back to a cross gcc on the PATH when one is there,
    # which makes the same static aarch64 programs for qemu-aarch64.
    for c in aarch64-linux-gnu-gcc clang;
    do
        if command -v "$c" >/dev/null 2>&1; then
            NDK_CC="$c"
            export NDK_CC
            return 0
        fi
    done
    echo "Set ANDROID_NDK to an Android NDK (r27 or newer)." >&2
    exit 1
fi
_P=$(ndk_prebuilt "$ANDROID_NDK")
# Unity's NDK copy has dangling clang/ld.lld symlinks: use the real files.
_clang=$_P/bin/clang
[ -x "$_clang" ] || _clang=$(ls "$_P"/bin/clang-[0-9]* 2>/dev/null | sort -V | tail -1)
_lld=$_P/bin/ld.lld
[ -x "$_lld" ] || _lld=$_P/bin/lld
NDK_BIN=${NDK_BIN:-$(dirname "$0")/../build/ndk-bin}
mkdir -p "$NDK_BIN"
ln -sf "$_clang" "$NDK_BIN/clang"
ln -sf "$_lld" "$NDK_BIN/ld.lld"
NDK_CC="$NDK_BIN/clang --target=aarch64-linux-android29 --sysroot=$_P/sysroot -fuse-ld=lld"
export NDK_CC
