#!/bin/sh
# What shared memory brings the graphical image, on the PC: GTK 3's icons
# (glycin), MIT-SHM between cairo and Xorg, and SQLite's WAL mode.
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/gtk-glycin-test.sh [image]
#
# The image is build/rootfs-x11.lximg (tests/x11-test.sh says how to build
# it); each part is skipped when the image lacks what it needs.
#   - bubblewrap: the loader has no namespaces, and bwrap must say so in the
#     words glycin knows ("Creating new namespace failed"), exit status 1;
#   - glycin-thumbnailer (memfd, seals, MAP_SHARED, SCM_RIGHTS between its
#     loader process and itself): a 16x16 PNG's pixels come back the same;
#   - SQLite with journal_mode=wal: 20000 rows of 4 KiB in one transaction
#     (its WAL index grows a page at a time while mapped);
#   - the profile scripts export GLYCIN_DISABLE_SANDBOX (an image made
#     before rootfs/overlay* had it: skipped);
#   - Xorg on /dev/fb0 as x11-test.sh starts it, with MIT-SHM listed, and
#     gtk3-widget-factory WITHOUT GLYCIN_DISABLE_SANDBOX: glycin finds bwrap
#     unusable by itself and loads the icons (no "Loader process exited
#     early", which aborts GTK), cairo hands Xorg its images through a SysV
#     segment (/proc/sysvipc/shm: nattch 2), and the framebuffer shows the
#     window (Adwaita's background the most common colour, more than 1000
#     colours: the icons).
# Scratch files and the screen as build/gtk-glycin-test/desktop.png. About
# two minutes under qemu.
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-x11.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
OUT=build/gtk-glycin-test
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | tail -15; done
}
skip() { printf 'skip  %s\n' "$1"; }

if [ ! -f "$IMG" ]; then
    skip "no $IMG"
    echo "== $pass passed, $fail failed"
    exit 0
fi
rm -rf "$OUT"
mkdir -p "$OUT/sd"

# A 16x16 RGB PNG, every pixel different.
python3 -I - "$OUT/sd/in.png" <<'EOF'
import struct, sys, zlib
w = h = 16
rows = b"".join(b"\0" + bytes(c for x in range(w) for c in (x * 16, y * 16, (x * y) & 255)) for y in range(h))
def chunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
open(sys.argv[1], "wb").write(png + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
EOF

# ---- the quick ones -------------------------------------------------------------
cat > "$OUT/quick.sh" <<'EOF'
have() { command -v "$1" >/dev/null 2>&1; }
if have bwrap; then
    bwrap --unshare-all --die-with-parent --chdir / --ro-bind /usr /usr --dev /dev /usr/bin/true 2>/tmp/bwrap.err
    echo "BWRAP-RC: $?"
    sed 's/^/BWRAP-ERR: /' /tmp/bwrap.err
else
    echo "BWRAP-NONE"
fi
if have glycin-thumbnailer; then
    glycin-thumbnailer -i file:///mnt/sd/in.png -o /mnt/sd/out.png -s 64 > /tmp/thumb.out 2>&1
    echo "THUMB-RC: $?"
    sed 's/^/THUMB: /' /tmp/thumb.out | head -5
else
    echo "THUMB-NONE"
fi
if have sqlite3; then
    sqlite3 /tmp/t.db "pragma journal_mode=wal; pragma wal_autocheckpoint=0; create table t(x blob); begin;
        insert into t select randomblob(4000) from (with recursive c(n) as (select 1 union all select n + 1 from c
        where n < 20000) select n from c); commit; select 'ROWS: ' || count(*) from t;" 2>&1 | sed 's/^wal$/WAL-MODE/'
else
    echo "SQLITE-NONE"
fi
for f in /etc/profile.d/ubuntu-ounce.sh /etc/profile.d/x11-ubuntu-ounce.sh; do
    ( GLYCIN_DISABLE_SANDBOX=; . "$f" >/dev/null 2>&1; echo "PROFILE $f: ${GLYCIN_DISABLE_SANDBOX:-unset}" )
done
EOF
timeout 600 qemu-aarch64 "$BIN" -d "$OUT/sd" "$IMG" /usr/bin/bash -c "$(cat "$OUT/quick.sh")" >"$OUT/quick.out" 2>"$OUT/quick.err"
if grep -q BWRAP-NONE "$OUT/quick.out"; then
    skip "bwrap: not in the image"
elif grep -q "^BWRAP-RC: 1$" "$OUT/quick.out" && grep -q "Creating new namespace failed" "$OUT/quick.out"; then
    ok "bwrap says it cannot make namespaces, as glycin knows ($(grep -m1 BWRAP-ERR "$OUT/quick.out" | sed 's/BWRAP-ERR: //'))"
else
    bad "bwrap says it cannot make namespaces" "$OUT/quick.out" "$OUT/quick.err"
fi
if grep -q THUMB-NONE "$OUT/quick.out"; then
    skip "glycin-thumbnailer: not in the image"
else
    same=$(python3 -I - "$OUT/sd/in.png" "$OUT/sd/out.png" <<'EOF' 2>&1
import struct, sys, zlib
def pixels(path):
    d = open(path, "rb").read()
    pos, idat = 8, b""
    while pos < len(d):
        n, t = struct.unpack(">I4s", d[pos:pos + 8])
        if t == b"IHDR":
            w, h, depth, ctype = struct.unpack(">IIBB", d[pos + 8:pos + 18])
        elif t == b"IDAT":
            idat += d[pos + 8:pos + 8 + n]
        pos += 12 + n
    raw, bpp = zlib.decompress(idat), {0: 1, 2: 3, 4: 2, 6: 4}[ctype]
    stride, prev, px, i = w * bpp, bytearray(w * bpp), [], 0
    for y in range(h):
        f, line = raw[i], bytearray(raw[i + 1:i + 1 + stride])
        i += 1 + stride
        for x in range(stride):
            a, b = line[x - bpp] if x >= bpp else 0, prev[x]
            c = prev[x - bpp] if x >= bpp else 0
            p = a + b - c
            pr = a if abs(p - a) <= abs(p - b) and abs(p - a) <= abs(p - c) else b if abs(p - b) <= abs(p - c) else c
            line[x] = (line[x] + (0, a, b, (a + b) // 2, pr)[f]) & 255
        px += [bytes(line[x * bpp:x * bpp + 3]) if bpp >= 3 else bytes(line[x * bpp:x * bpp + 1]) * 3
               for x in range(w)]
        prev = line
    return w, h, px
print("same" if pixels(sys.argv[1]) == pixels(sys.argv[2]) else "different")
EOF
)
    if grep -q "^THUMB-RC: 0$" "$OUT/quick.out" && [ "$same" = same ]; then
        ok "glycin-thumbnailer: the PNG's pixels come back the same"
    else
        echo "pixels: $same" >>"$OUT/quick.out"
        bad "glycin-thumbnailer: the PNG's pixels come back the same" "$OUT/quick.out" "$OUT/quick.err"
    fi
fi
if grep -q SQLITE-NONE "$OUT/quick.out"; then
    skip "SQLite: not in the image"
elif grep -q "^WAL-MODE$" "$OUT/quick.out" && grep -q "^ROWS: 20000$" "$OUT/quick.out"; then
    ok "SQLite in WAL mode: 20000 rows of 4 KiB in one transaction"
else
    bad "SQLite in WAL mode: 20000 rows of 4 KiB in one transaction" "$OUT/quick.out" "$OUT/quick.err"
fi
if grep -q "PROFILE.*: unset" "$OUT/quick.out"; then
    skip "the profile's GLYCIN_DISABLE_SANDBOX: $IMG was made before rootfs/overlay* set it"
elif [ "$(grep -c "PROFILE.*: i-know-the-risks$" "$OUT/quick.out")" = 2 ]; then
    ok "both profile scripts export GLYCIN_DISABLE_SANDBOX=i-know-the-risks"
else
    bad "both profile scripts export GLYCIN_DISABLE_SANDBOX" "$OUT/quick.out"
fi

# ---- X, MIT-SHM and GTK 3 ----------------------------------------------------------
cat > "$OUT/guest.sh" <<'EOF'
export DISPLAY=:0
. /etc/profile.d/x11-ubuntu-ounce.sh
unset GLYCIN_DISABLE_SANDBOX   # glycin is to find out about bwrap by itself
command -v gtk3-widget-factory >/dev/null || { echo "GTK-NONE"; exit 0; }
/usr/lib/Xorg :0 vt7 -nolisten tcp -dumbSched -noreset -logfile /tmp/Xorg.0.log > /tmp/xorg.out 2>&1 &
i=0
while [ ! -S /tmp/.X11-unix/X0 ] && [ $i -lt 600 ]; do sleep 0.5; i=$((i + 1)); done
[ -S /tmp/.X11-unix/X0 ] && echo "X-SOCKET" || { echo "X-NO-SOCKET"; cat /tmp/xorg.out /tmp/Xorg.0.log; exit 1; }
xdpyinfo | grep -c "MIT-SHM" | sed 's/^/MIT-SHM-LISTED: /'
/usr/local/bin/ubuntu-ounce-x11-setup
echo "SETUP-DONE"
gtk3-widget-factory > /tmp/gtk.out 2>&1 &
i=0
while [ $i -lt 480 ]; do
    awk 'NR > 1 && $7 == 2 { found = 1 } END { exit !found }' /proc/sysvipc/shm 2>/dev/null && break
    sleep 0.5
    i=$((i + 1))
done
sed 's/^/SYSVIPC: /' /proc/sysvipc/shm
echo "GTK-UP"
sleep 5
sed 's/^/GTK: /' /tmp/gtk.out
echo "GTK-LOGGED"
sleep 1000
EOF
AO_FB_DUMP="$OUT/fb.ppm" AO_FB_DUMP_MS=2000 \
    qemu-aarch64 "$BIN" "$IMG" /usr/bin/bash -c "$(cat "$OUT/guest.sh")" >"$OUT/log" 2>&1 &
pid=$!
wait_for() {
    i=0
    while ! grep -q "$1" "$OUT/log" 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt $(($2 * 2)) ] && return 1
        kill -0 "$pid" 2>/dev/null || return 1
        sleep 0.5
    done
}
if wait_for "GTK-NONE\|X-SOCKET\|X-NO-SOCKET" 400 && grep -q GTK-NONE "$OUT/log"; then
    skip "GTK 3: gtk3-widget-factory is not in the image"
    kill "$pid" 2>/dev/null
    wait "$pid" 2>/dev/null
    echo "== $pass passed, $fail failed"
    [ "$fail" = 0 ]
    exit
fi
if grep -q X-SOCKET "$OUT/log"; then ok "Xorg started"; else bad "Xorg started" "$OUT/log"; fi
if wait_for "MIT-SHM-LISTED" 120 && grep -q "MIT-SHM-LISTED: [1-9]" "$OUT/log"; then
    ok "xdpyinfo lists MIT-SHM"
else
    bad "xdpyinfo lists MIT-SHM" "$OUT/log"
fi
if wait_for GTK-UP 400 && wait_for GTK-LOGGED 60; then
    sleep "${AO_GTK_SETTLE:-20}"
    cp "$OUT/fb.ppm" "$OUT/desktop.ppm" 2>/dev/null
fi
kill "$pid" 2>/dev/null
wait "$pid" 2>/dev/null
if awk '$1 == "SYSVIPC:" && $2 != "key" && $8 == 2 { found = 1 } END { exit !found }' "$OUT/log"; then
    ok "cairo and Xorg share a SysV segment (MIT-SHM): $(grep 'SYSVIPC:' "$OUT/log" | awk '$2 != "key" && $8 == 2' | head -1 |
        awk '{ printf "%s bytes, mode %s, nattch %s", $5, $4, $8 }')"
else
    bad "cairo and Xorg share a SysV segment (MIT-SHM: nattch 2)" "$OUT/log"
fi
python3 -I - "$OUT/desktop.ppm" "$OUT/desktop.png" >"$OUT/colors" 2>&1 <<'EOF'
import struct, sys, zlib
from collections import Counter
data = open(sys.argv[1], "rb").read()
parts = data.split(b"\n", 3)
w, h = map(int, parts[1].split())
px = parts[3]
rows = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
def chunk(t, d):
    return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
open(sys.argv[2], "wb").write(png + chunk(b"IDAT", zlib.compress(rows, 6)) + chunk(b"IEND", b""))
c = Counter(px[i:i + 3] for i in range(0, len(px), 3))
print(c.most_common(1)[0][0].hex(), len(c))
EOF
if read -r top ncol <"$OUT/colors" 2>/dev/null && [ "$top" = f6f5f4 ] && [ "$ncol" -gt 1000 ] 2>/dev/null; then
    ok "the framebuffer shows gtk3-widget-factory with its icons ($ncol colours): $OUT/desktop.png"
else
    bad "the framebuffer shows gtk3-widget-factory with its icons ($(cat "$OUT/colors" 2>/dev/null))"
fi
if grep -q "Loader process exited early" "$OUT/log"; then
    bad "glycin loads GTK's icons (no 'Loader process exited early')" "$OUT/log"
elif grep -q "Bubblewrap (bwrap) doesn't work in the environment" "$OUT/log"; then
    ok "glycin finds bwrap unusable by itself and goes on without its sandbox"
else
    bad "glycin's warning about bwrap (Bubblewrap (bwrap) doesn't work in the environment)" "$OUT/log"
fi
echo "== $pass passed, $fail failed (guest output: $OUT/log)"
[ "$fail" = 0 ]
