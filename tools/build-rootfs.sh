#!/bin/sh
# Builds a root file system image from a package list:
#
#   tools/build-rootfs.sh rootfs/packages-m1.txt build/rootfs-m1.lximg
#
# The packages (with their dependencies) come verified from Arch Linux ARM
# (tools/alarm_fetch.py); rootfs/overlay/ is laid over them, then
# rootfs/overlay-NAME/ when the list is rootfs/packages-NAME.txt and that
# directory exists (packages-x11.txt: overlay-x11/, X's configuration), and
# rootfs/overlay-OTHER/ for each "#overlay OTHER" line in the list. After
# each of these comes build/overlay-NAME/ or build/overlay-OTHER/ when it
# exists: files the build makes rather than the source tree holds
# (gpu/build.sh: build/overlay-gpu, the guest Vulkan driver). An "#overlay
# OTHER" that is in neither place fails the build (for gpu: run
# gpu/build.sh first).
#
# Then pacman's install hooks run in the image under the PC loader, and what
# they make (the MIME database, GLib's, GTK's and fontconfig's caches...) is
# laid over it: tools/run-hooks.py, a line per hook. AO_BIN names the loader
# (default build/host/arch-ounce-host), AO_HOOK_LIMIT each hook's time limit
# in seconds (300). A hook that fails is reported and the build goes on, but
# hooks that cannot run at all (no qemu-aarch64, no loader, or an image
# without bash, coreutils, findutils, tar and util-linux) or whose work
# cannot be kept fail the build. AO_HOOKS=0 leaves the hooks out on purpose.
#
# The image and its manifest are made as OUT.nohooks and
# OUT.nohooks.manifest.json, and the image with the hooks' work as
# OUT.nohooks.done. Image and manifest take their names together, and only
# when everything has worked: a build that fails or is stopped half-way
# leaves OUT and its manifest as they were, never an image that looks
# finished without being so, nor an image beside another one's manifest.
set -eu
cd "$(dirname "$0")/.."
list=$1
out=$2
tmp="$out.nohooks"
pkgs=$(grep -v '^#' "$list" | tr '\n' ' ')
mkdir -p "$(dirname "$out")"
# A signal ends the script through exit, so that the EXIT trap still runs.
# That removes all a step stopped half-way leaves: mklximg's OUT.nohooks.part
# (as big as the image), and the names run-hooks.py writes through, which
# its own cleanup removes but a SIGKILL (the OOM killer's) skips.
trap 'rm -f "$tmp" "$tmp.part" "$tmp.manifest.json" "$tmp.done" "$tmp.done.hooks" "$tmp.done.hooks.part"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
name=$(basename "$list" .txt)
name=${name#packages-}
named=$(sed -n 's/^#overlay[[:space:]]\{1,\}\([A-Za-z0-9_-]\{1,\}\).*/\1/p' "$list")
for o in $named; do
    if [ ! -d "rootfs/overlay-$o" ] && [ ! -d "build/overlay-$o" ]; then
        hint=""
        [ -f "$o/build.sh" ] && hint=" ($o/build.sh makes build/overlay-$o)"
        echo "$list wants the overlay $o: neither rootfs/overlay-$o nor build/overlay-$o is there$hint" >&2
        exit 1
    fi
done
python3 -I tools/alarm_fetch.py --manifest "$tmp.manifest.json" $pkgs >/dev/null
extra=""
for o in "$name" $named; do
    for d in "rootfs/overlay-$o" "build/overlay-$o"; do
        if [ -d "$d" ]; then
            case " $extra " in *" $d "*) ;; *) extra="$extra --add $d" ;; esac
        fi
    done
done
python3 -I tools/mklximg.py --manifest "$tmp.manifest.json" --add rootfs/overlay $extra -o "$tmp"
if [ "${AO_HOOKS:-1}" != 0 ]; then
    python3 -I tools/run-hooks.py "$tmp" -o "$tmp.done"
else
    echo "hooks: not run (AO_HOOKS=0)" >&2
    mv "$tmp" "$tmp.done"
fi
# A signal that came while a step ran has ended the script by now: sh runs
# the trap once the step is over. From here on, none can come between the
# two renames, nor stop either (the mv commands ignore them too), so the
# image never takes its name beside the last image's manifest.
trap '' HUP INT TERM
mv "$tmp.manifest.json" "$out.manifest.json"
mv "$tmp.done" "$out"
