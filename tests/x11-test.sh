#!/bin/sh
# Graphics on the PC: Xorg on /dev/fb0 with evdev input (/dev/input/event*),
# under the loader (qemu-aarch64), with rootfs/overlay-x11's configuration.
#
#   tests/x11-test.sh [image]      (default build/rootfs-x11.lximg)
#
# The image (tools/build-rootfs.sh lays rootfs/overlay only):
#   python3 -I tools/apt_fetch.py --manifest build/rootfs-x11.lximg.manifest.json \
#       $(grep -v '^#' rootfs/packages-x11.txt)
#   python3 -I tools/mklximg.py --manifest build/rootfs-x11.lximg.manifest.json \
#       --add rootfs/overlay --add rootfs/overlay-x11 -o build/rootfs-x11.lximg
#
# It starts Xorg with /etc/X11/xorg.conf (as startx does), asks it about
# itself (xdpyinfo), taps, moves and types into an xev window through the
# loader's test input path (AO_INPUT, loader/src/gfx_host.c), starts a
# window manager and xterm, types a command into xterm's shell (a
# pseudo-terminal), and keeps what the framebuffer shows (AO_FB_DUMP) as
# build/x11-test/desktop.png. About a minute under qemu.
#
# Environment: AO_BIN (default build/host/ubuntu-ounce-host), AO_X11_WM
# (twm or fluxbox; default twm), AO_X11_GTK=1 (also starts
# gtk3-widget-factory, icons included: GdkPixbuf's image loader, glycin,
# uses memfd_create and shared memory, loader/src/shm.c; an image built
# before the shm merge also needs GLYCIN_DISABLE_SANDBOX=i-know-the-risks,
# which the images' profile now sets).
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-x11.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
WM=${AO_X11_WM:-twm}
GTK=${AO_X11_GTK:-0}
OUT=build/x11-test
mkdir -p "$OUT"
rm -f "$OUT"/*
: > "$OUT/input"
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf 'FAIL  %s\n' "$1"; }

# Waits up to $2 seconds for the pattern $1 in the guest's output.
wait_for() {
    i=0
    while ! grep -q "$1" "$OUT/log" 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt $(($2 * 2)) ] && return 1
        kill -0 "$pid" 2>/dev/null || return 1
        sleep 0.5
    done
    return 0
}

# The guest's side. The touchscreen's range is the display's size
# (1920x1080 on the PC), X's screen the framebuffer's mode (1280x720): a
# tap at (1350, 675) lands at (900, 450), inside xev.
cat > "$OUT/guest.sh" <<'EOF'
export DISPLAY=:0
. /etc/profile.d/x11-ubuntu-ounce.sh
/usr/lib/Xorg :0 vt7 -nolisten tcp -dumbSched -noreset -logfile /tmp/Xorg.0.log > /tmp/xorg.out 2>&1 &
i=0
while [ ! -S /tmp/.X11-unix/X0 ] && [ $i -lt 600 ]; do sleep 0.5; i=$((i + 1)); done
[ -S /tmp/.X11-unix/X0 ] && echo "X-SOCKET" || { echo "X-NO-SOCKET"; cat /tmp/xorg.out /tmp/Xorg.0.log; exit 1; }
grep -E "\(EE\)|\(WW\)" /tmp/Xorg.0.log | sed 's/^/Xorg: /'
xdpyinfo | grep -E "dimensions:|depth of root window:|number of extensions:" | sed 's/^ */xdpyinfo: /'
xsetroot -solid '#2b4155' -cursor_name left_ptr
xev -geometry 400x300+700+300 -name xev-test > /tmp/xev.txt 2>&1 &
i=0
while ! grep -q "^Expose" /tmp/xev.txt && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
echo "READY-INPUT"
i=0
while ! grep -q "keysym 0x48, H" /tmp/xev.txt && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
grep -q "ButtonPress" /tmp/xev.txt && echo "XEV-BUTTON"
grep -q "keysym 0x68, h" /tmp/xev.txt && echo "XEV-KEY-h"
grep -q "keysym 0x69, i" /tmp/xev.txt && echo "XEV-KEY-i"
grep -q "keysym 0x48, H" /tmp/xev.txt && echo "XEV-KEY-H"
grep -q "MotionNotify" /tmp/xev.txt && echo "XEV-MOTION"
grep -E "KeyPress|ButtonPress" -A2 /tmp/xev.txt | grep -oE "keysym [^)]*|button [0-9]+" | tr '\n' ' ' | sed 's/^/xev: /'
echo
pkill -x xev
$WM &
xterm -geometry 80x20+40+40 -e sh -c 'echo ubuntu-ounce X11 on the framebuffer; uname -a; ls /dev/input; touch /tmp/xterm-up; exec bash' &
i=0
while [ ! -e /tmp/xterm-up ] && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
sleep 2
echo "READY-XTERM"
i=0
while [ ! -s /tmp/typed ] && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
echo "XTERM-TYPED: $(cat /tmp/typed 2>/dev/null)"
[ "$GTK" = 1 ] && { /usr/local/bin/ubuntu-ounce-x11-setup; gtk3-widget-factory > /tmp/gtk.out 2>&1 & }
echo "READY-DESKTOP"
sleep 1000
EOF
sed -i "1i WM=$WM GTK=$GTK" "$OUT/guest.sh"

AO_FB_DUMP="$OUT/fb.ppm" AO_FB_DUMP_MS=1000 AO_INPUT="$OUT/input" \
    qemu-aarch64 "$BIN" "$IMG" /usr/bin/bash -c "$(cat "$OUT/guest.sh")" > "$OUT/log" 2>&1 &
pid=$!

if wait_for X-SOCKET 400; then ok "Xorg started (its socket is there)"; else bad "Xorg started"; fi
if wait_for "xdpyinfo: dimensions" 120; then
    grep -q "dimensions: *1280x720 pixels" "$OUT/log" && ok "xdpyinfo: 1280x720" || bad "xdpyinfo: 1280x720"
    grep -q "depth of root window: *24 planes" "$OUT/log" && ok "xdpyinfo: depth 24" || bad "xdpyinfo: depth 24"
else
    bad "xdpyinfo answers"
fi
if wait_for READY-INPUT 120; then
    {
        echo "tap 1350 675"
        echo "sleep 500"
        echo "move 20 10"
        echo "sleep 300"
        echo "text hi"
        echo "sleep 300"
        echo "text H"
    } >> "$OUT/input"
fi
wait_for "xev:" 180
grep -q XEV-BUTTON "$OUT/log" && ok "touchscreen tap reaches X (ButtonPress)" || bad "touchscreen tap reaches X"
grep -q XEV-MOTION "$OUT/log" && ok "pointer motion reaches X (MotionNotify)" || bad "pointer motion reaches X"
grep -q XEV-KEY-h "$OUT/log" && grep -q XEV-KEY-i "$OUT/log" && ok "keys reach X (h, i)" || bad "keys reach X (h, i)"
grep -q XEV-KEY-H "$OUT/log" && ok "Shift from the software keyboard's text (H)" || bad "Shift + key (H)"
# Typing into xterm (a shell on a pseudo-terminal): the pointer over it
# gives it the focus (twm), then a command. The xterm is at (40, 40) in X,
# 80x20 characters: (200, 150) is inside it, (300, 225) on the touchscreen.
if wait_for READY-XTERM 240; then
    {
        echo "tap 300 225"
        echo "sleep 500"
        printf '%s\n' 'text echo typed into xterm on $(tty) > /tmp/typed; cat /tmp/typed\n'
    } >> "$OUT/input"
fi
if wait_for "XTERM-TYPED: typed into xterm on /dev/pts/" 120; then
    ok "typing into xterm reaches its shell ($(grep -o 'on /dev/pts/[0-9]*' "$OUT/log" | head -1))"
else
    bad "typing into xterm reaches its shell"
fi
if wait_for READY-DESKTOP 120; then
    sleep "${AO_X11_SETTLE:-40}"
    cp "$OUT/fb.ppm" "$OUT/desktop.ppm" 2>/dev/null
fi
kill "$pid" 2>/dev/null
wait "$pid" 2>/dev/null

# The framebuffer: as a PNG, and does it show more than one colour?
python3 -I - "$OUT/desktop.ppm" "$OUT/desktop.png" <<'EOF' > "$OUT/colors" 2>&1
import struct, sys, zlib
src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()
parts = data.split(b"\n", 3)
w, h = map(int, parts[1].split())
px = parts[3]
rows = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
def chunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
png += chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b"")
open(dst, "wb").write(png)
# A background around the windows (one colour: xsetroot's, or the window
# manager's), xterm's white inside them.
from collections import Counter
n = w * h
counts = Counter(px[i:i + 3] for i in range(0, len(px), 3))
root = counts.most_common(1)[0][1]
white = counts.get(b"\xff\xff\xff", 0)
print(f"{w}x{h} {100 * root // n} {100 * white // n}")
EOF
if read -r size root white < "$OUT/colors" 2>/dev/null && [ "${root:-0}" -ge 30 ] && [ "${root:-0}" -lt 99 ] &&
    [ "${white:-0}" -ge 2 ] 2>/dev/null; then
    ok "the framebuffer shows the desktop ($size: $root% background, $white% white): $OUT/desktop.png"
else
    bad "the framebuffer shows the desktop ($(cat "$OUT/colors" 2>/dev/null))"
fi
echo "== $pass passed, $fail failed (guest output: $OUT/log)"
[ "$fail" = 0 ]
