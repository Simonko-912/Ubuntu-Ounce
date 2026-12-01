#!/bin/sh
# Builds the guest side of the GPU (milestone G1): programs for Ubuntu
# ARM's glibc, made with the Android NDK's clang (--target=aarch64-linux-gnu)
# against Ubuntu's own glibc package, which is what the images run.
#
#   gpu/build.sh
#
# makes
#   build/overlay-gpu/usr/lib/libvulkan_ounce.so               the guest Vulkan driver (gpu/icd/icd.c)
#   build/overlay-gpu/usr/share/vulkan/icd.d/ounce_icd.aarch64.json   its manifest
#   build/overlay-gpu/usr/local/bin/ounce-vktest               a GPU fill, read back (gpu/tests)
#   build/gpu-sd/                                              the same three for the SD card
#
# tools/build-rootfs.sh lays build/overlay-gpu over an image whose package
# list says "#overlay gpu" (rootfs/packages-full.txt). The SD card's route
# needs no new image: copy build/gpu-sd/* to sdmc:/switch/ubuntu-ounce/gpu/,
# install the Khronos loader once (sudo pacman -S vulkan-icd-loader
# vulkan-tools), and in each shell
#   export VK_DRIVER_FILES=/mnt/sd/switch/ubuntu-ounce/gpu/ounce_icd.json
# (that manifest names the driver beside it).
#
# Needs: an Android NDK (tools/ndk-env.sh), the devkit's Vulkan headers,
# which OunceVK was built with (DEVKITPRO, default ~/devkitpro-20261117),
# and bsdtar. Ubuntu's glibc comes once through tools/apt_fetch.py into
# build/guest-sysroot (AO_MIRROR=URL: the mirror it fetches from).
set -eu
cd "$(dirname "$0")/.."
NDK_BIN=$PWD/build/ndk-bin
. tools/ndk-env.sh
DEVKITPRO=${DEVKITPRO:-$HOME/devkitpro-20261117}
VKINC=$DEVKITPRO/portlibs/switch2/include
if [ ! -f "$VKINC/vulkan/vk_icd.h" ]; then
    echo "gpu/build.sh: no Vulkan headers in $VKINC (set DEVKITPRO to the Switch 2 devkit)" >&2
    exit 1
fi

# Ubuntu's glibc: its headers, the libraries a program links with, and the
# start files; and the kernel's headers, which glibc's errno.h includes.
# Made once; a new glibc package does not change the ABI the driver uses
# (GLIBC_2.17, aarch64's first).
SYSROOT=build/guest-sysroot
if [ ! -f "$SYSROOT/usr/lib/libc.so.6" ] || [ ! -f "$SYSROOT/usr/include/linux/errno.h" ]; then
    set -- --no-deps --manifest build/guest-sysroot.json glibc linux-api-headers
    [ -n "${AO_MIRROR:-}" ] && set -- --mirror "$AO_MIRROR" "$@"
    python3 -I tools/apt_fetch.py "$@" >/dev/null
    rm -rf "$SYSROOT.part"
    mkdir -p "$SYSROOT.part"
    python3 -I -c 'import json, sys
for p in json.load(open(sys.argv[1])):
    print(p["name"], p["path"])' build/guest-sysroot.json | while read -r name pkg; do
        case $name in
            glibc) bsdtar -xf "$pkg" -C "$SYSROOT.part" usr/include usr/lib/libc.so usr/lib/libc.so.6 \
                usr/lib/libc_nonshared.a usr/lib/ld-linux-aarch64.so.1 usr/lib/Scrt1.o usr/lib/crti.o usr/lib/crtn.o ;;
            linux-api-headers) bsdtar -xf "$pkg" -C "$SYSROOT.part" usr/include ;;
        esac
    done
    rm -rf "$SYSROOT"
    mv "$SYSROOT.part" "$SYSROOT"
fi
# The devkit's Vulkan headers (VK_HEADER_VERSION 354; vk_icd.h's interface
# version 7), on their own: the devkit's include folder has Horizon's too.
mkdir -p build/vk-include
ln -sfn "$VKINC/vulkan" build/vk-include/vulkan
ln -sfn "$VKINC/vk_video" build/vk-include/vk_video

CC="$NDK_BIN/clang --target=aarch64-linux-gnu --sysroot=$SYSROOT -isystem build/vk-include -Igpu -fuse-ld=lld"
# No outline atomics: their helpers live in a runtime library not linked here.
CFLAGS="-O2 -g -mno-outline-atomics -Wall -Wextra"
O=build/overlay-gpu
rm -rf "$O" build/gpu-sd
mkdir -p "$O/usr/lib" "$O/usr/share/vulkan/icd.d" "$O/usr/local/bin" build/gpu-sd

# The driver: libc.so.6 its only dependency; three exports, the loader
# interface's.
$CC $CFLAGS -fPIC -fvisibility=hidden -shared -nostdlib -Wl,-soname,libvulkan_ounce.so -Wl,-z,now -Wl,-z,relro \
    -Wl,--no-undefined -Wl,--hash-style=both -o "$O/usr/lib/libvulkan_ounce.so" gpu/icd/icd.c -lc
# The test: a position-independent program, as the loader runs only those.
$CC $CFLAGS -fPIE -pie -nostdlib -Wl,-dynamic-linker,/usr/lib/ld-linux-aarch64.so.1 -Wl,-z,now -Wl,-z,relro \
    "$SYSROOT/usr/lib/Scrt1.o" "$SYSROOT/usr/lib/crti.o" -o "$O/usr/local/bin/ounce-vktest" \
    gpu/tests/ounce-vktest.c -lc "$SYSROOT/usr/lib/crtn.o"
cp gpu/icd/ounce_icd.aarch64.json "$O/usr/share/vulkan/icd.d/"
chmod 0755 "$O" "$O/usr" "$O/usr/lib" "$O/usr/share" "$O/usr/share/vulkan" "$O/usr/share/vulkan/icd.d" \
    "$O/usr/local" "$O/usr/local/bin" "$O/usr/lib/libvulkan_ounce.so" "$O/usr/local/bin/ounce-vktest"
chmod 0644 "$O/usr/share/vulkan/icd.d/ounce_icd.aarch64.json"

# The SD card's route: the driver beside its manifest.
cp "$O/usr/lib/libvulkan_ounce.so" "$O/usr/local/bin/ounce-vktest" build/gpu-sd/
sed 's|"library_path": "/usr/lib/libvulkan_ounce.so"|"library_path": "./libvulkan_ounce.so"|' \
    gpu/icd/ounce_icd.aarch64.json > build/gpu-sd/ounce_icd.json
grep -q '"./libvulkan_ounce.so"' build/gpu-sd/ounce_icd.json

echo "built $O (libvulkan_ounce.so, ounce_icd.aarch64.json, ounce-vktest) and build/gpu-sd"
