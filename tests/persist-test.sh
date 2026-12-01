#!/bin/sh
# Saving changes across restarts, on the PC (-s DIR): what a session changes
# in the root file system is there in the next one; a kill in the middle of
# a save, or a torn manifest, leaves a consistent state; a big file's memory
# goes once it is saved; blobs nothing needs are deleted; fsync and the
# 30-second timer save without an exit; stores made through shared mappings
# are saved (msync, munmap, a mapping live at the quit), and a mapped file
# whose contents did not change makes no blob.
#
#   tests/persist-test.sh [image]     (default build/rootfs-m1.lximg)
#
# Scratch files: build/persist-test/ (made again each time). About 3-4
# minutes, 70 s of it waiting for timers.
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
W=build/persist-test
STATE=$W/state
pass=0
fail=0

rm -rf build/persist-test
mkdir -p "$W"

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/      /'
    sed 's/^/      stderr: /' "$W/err" | tail -6
}
# check NAME WANTED GOT
check() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "wanted: $2
got:    $3"; fi; }
# run SCRIPT [STATE]: the guest's bash runs it; its output in $W/out, the log in $W/err
run() {
    timeout 900 qemu-aarch64 "$BIN" -s "${2:-$STATE}" "$IMG" /usr/bin/bash -c "$1" >"$W/out" 2>"$W/err"
}
# start SCRIPT DELAY: in the background, each piece a save writes followed
# by a pause of DELAY ms (pid in $qpid)
start() {
    AO_PERSIST_TEST_DELAY=$2 qemu-aarch64 "$BIN" -s "$STATE" "$IMG" /usr/bin/bash -c "$1" >"$W/out" 2>"$W/err" &
    qpid=$!
}
# wait_log TEXT SECONDS: until the background run's log has TEXT
wait_log() {
    n=0
    while ! grep -q "$1" "$W/err" 2>/dev/null; do
        n=$((n + 1))
        [ $n -gt $(($2 * 10)) ] && return 1
        kill -0 "$qpid" 2>/dev/null || return 1
        sleep 0.1
    done
}
stop() {
    kill -9 "$qpid" 2>/dev/null
    wait "$qpid" 2>/dev/null
}
blob_list() { find "$STATE/data" -type f 2>/dev/null | sort; }
state_kib() { du -sk "$STATE" | cut -f1; }
# The blob files on the card are exactly those the newest manifest names.
refs_match() {
    python3 -I - "$STATE" <<'EOF'
import os, struct, sys
d = sys.argv[1]
best = None
for s in (0, 1):
    try:
        b = open(os.path.join(d, "manifest.%d" % s), "rb").read()
    except OSError:
        continue
    if len(b) < 80 or b[:8] != b"NX2STAT1" or b[-8:] != b"NX2END\0\0":
        continue
    gen, nxt, fp, blen, nn, nd = struct.unpack_from("<QQQQII", b, 16)
    if blen == len(b) - 80 and (best is None or gen > best[0]):
        best = (gen, b[64:64 + blen], nn)
refs = set()
if best:
    body, pos = best[1], 0
    for _ in range(best[2]):
        _tag, _id, origin, ck, _ino = struct.unpack_from("<BIBBQ", body, pos)
        pos += 15
        if origin:
            _lx, plen = struct.unpack_from("<IH", body, pos)
            pos += 6 + (0 if plen == 0xffff else plen)
        pos += 16 + 40
        if ck == 1:
            refs.add(struct.unpack_from("<Q", body, pos)[0])
            pos += 16
        elif ck == 2:
            pos += 2 + struct.unpack_from("<H", body, pos)[0]
files = set()
for root, _, names in os.walk(os.path.join(d, "data")):
    files |= {int(n, 16) for n in names}
print("same" if refs == files else "named %d, on the card %d: %d missing, %d extra" %
      (len(refs), len(files), len(refs - files), len(files - refs)))
EOF
}

echo "== session 1: changes"
run '
set -e
echo "hello persist" > /root/new.txt
printf "appended line\n" >> /etc/issue
echo "modified hostname" > /etc/hostname
echo "a new motd" > /etc/motd
unlink /etc/fstab
rm -r /usr/share/doc/bash
mv /etc/issue /etc/issue.renamed
mv /usr/share/licenses/zlib /usr/share/licenses/zlib-moved
chmod 640 /etc/hosts
chown 12:34 /etc/hosts
mkdir -p /root/tree/a/b/c
echo leaf > /root/tree/a/b/c/leaf
for i in $(seq 1 300); do echo "small file $i" > /root/tree/a/f$i; done
ln -s /root/new.txt /root/sym
ln -s ../etc/hostname /root/relsym
ln /root/new.txt /root/hard
ln /usr/bin/bash /root/bash-hardlink
mkfifo /root/fifo
touch -d "2001-02-03 04:05:06" /root/new.txt
chmod 4711 /root/tree/a/b/c/leaf
mkdir /root/emptydir
echo volatile > /tmp/should-vanish
mkdir -p /run/should-vanish-too
dd if=/dev/urandom of=/root/big bs=1M count=120 status=none
cd /root && sha256sum big new.txt tree/a/b/c/leaf tree/a/f17 /etc/hostname /etc/issue.renamed /etc/motd > /root/sums
sync
echo session1-done
'
check "session 1 ran" "session1-done" "$(tail -1 "$W/out")"
saved=$(grep "persist: saved generation" "$W/err" | head -1)
mem=$(printf '%s\n' "$saved" | sed -n 's/.*file contents in memory: \([0-9.]*\) MiB.*/\1/p')
if [ -n "$mem" ] && awk -v m="$mem" 'BEGIN { exit !(m < 8) }'; then
    ok "the big file's memory is released after the save ($mem MiB left)"
else
    bad "the big file's memory is released after the save" "the save said: $saved"
fi
if [ -f "$STATE/manifest.0" ] || [ -f "$STATE/manifest.1" ]; then ok "a manifest is on the card"; else bad "a manifest is on the card"; fi
nd=$(find "$STATE/data" -mindepth 1 -maxdepth 1 -type d | wc -l)
odd=$(find "$STATE/data" -mindepth 1 -maxdepth 1 ! -name '[0-9a-f][0-9a-f]' | wc -l)
if [ "$nd" -ge 1 ] && [ "$odd" = 0 ]; then ok "blobs are in hashed subdirectories ($nd of them)"; else bad "blobs are in hashed subdirectories" "$(ls "$STATE/data")"; fi
nb=$(blob_list | wc -l)
if [ "$nb" -le 4 ]; then ok "300 small files share a blob ($nb blob files in all)"; else bad "300 small files share a blob" "$nb blob files"; fi
check "the blobs on the card are the ones the manifest names" "same" "$(refs_match)"

echo "== session 2: everything is back"
run '
cd /root
sha256sum -c --quiet sums && echo sums-ok
cat /root/new.txt
stat -c "%a %u %g" /etc/hosts
readlink /root/sym /root/relsym
cat /root/relsym
[ "$(stat -c %i /root/new.txt)" = "$(stat -c %i /root/hard)" ] && echo hardlink-same-inode
stat -c %h /root/new.txt
[ "$(stat -c %i /usr/bin/bash)" = "$(stat -c %i /root/bash-hardlink)" ] && echo image-hardlink-same-inode
stat -c %h /usr/bin/bash
[ -p /root/fifo ] && echo fifo-ok
date -u -d @$(stat -c %Y /root/new.txt) +%Y-%m-%d
stat -c %a /root/tree/a/b/c/leaf
[ -d /root/emptydir ] && echo emptydir-ok
[ ! -e /etc/fstab ] && echo fstab-gone
[ ! -e /usr/share/doc/bash ] && echo docdir-gone
[ ! -e /etc/issue ] && echo issue-renamed
tail -1 /etc/issue.renamed
[ ! -e /usr/share/licenses/zlib ] && ls /usr/share/licenses/zlib-moved
cat /root/tree/a/f300
ls /root/tree/a | wc -l
[ ! -e /tmp/should-vanish ] && [ ! -e /run/should-vanish-too ] && echo tmp-and-run-clean
stat -c %s /root/big
cd /usr/share/licenses/zlib-moved && pwd
'
want='sums-ok
hello persist
640 12 34
/root/new.txt
../etc/hostname
modified hostname
hardlink-same-inode
2
image-hardlink-same-inode
2
fifo-ok
2001-02-03
4711
emptydir-ok
fstab-gone
docdir-gone
issue-renamed
appended line
LICENSE
small file 300
301
tmp-and-run-clean
125829120
/usr/share/licenses/zlib-moved'
check "session 2 sees session 1's changes" "$want" "$(cat "$W/out")"
if grep -q "persist: loaded generation" "$W/err"; then ok "the saved state is loaded"; else bad "the saved state is loaded"; fi

echo "== session 3: more changes; the big file's blob goes"
kib_before=$(state_kib)
run '
echo second >> /root/new.txt
unlink /root/big
echo again > /root/again
sed -i s/file/FILE/ /root/tree/a/f17
cd /root && sha256sum new.txt again tree/a/f17 > /root/sums3
sync
echo session3-done
'
check "session 3 ran" "session3-done" "$(tail -1 "$W/out")"
kib_after=$(state_kib)
if [ "$kib_before" -gt 100000 ] && [ "$kib_after" -lt 20000 ]; then
    ok "the deleted big file's blob is deleted ($kib_before KiB -> $kib_after KiB)"
else
    bad "the deleted big file's blob is deleted" "$kib_before KiB -> $kib_after KiB"
fi
check "the blobs on the card are the ones the manifest names" "same" "$(refs_match)"
run 'cd /root && sha256sum -c --quiet sums3 && echo sums3-ok; [ ! -e /root/big ] && echo big-gone; cat /root/hard; cat /root/tree/a/f17'
check "session 3's changes are back" "sums3-ok
big-gone
hello persist
second
small FILE 17" "$(cat "$W/out")"

echo "== a file changed while it is being saved"
start '
dd if=/dev/urandom of=/root/cow bs=1M count=24 status=none
sha256sum /root/cow > /root/cow.before
sync &
sleep 0.5
echo tail >> /root/cow
printf X | dd of=/root/cow bs=1 seek=100 conv=notrunc status=none
wait
sha256sum /root/cow > /root/cow.sum
cmp -s /root/cow.before /root/cow.sum || echo changed-ok
' 300
wait "$qpid"
check "changed during the save" "changed-ok" "$(cat "$W/out")"
run 'sha256sum -c --quiet /root/cow.sum && echo cow-ok; stat -c %s /root/cow'
check "the last contents are the ones kept" "cow-ok
25165829" "$(cat "$W/out")"

echo "== fsync saves soon; so does the timer"
start 'echo fsynced | dd of=/root/fsynced conv=fsync status=none; echo started; sleep 60' 0
sleep 4
stop
run 'cat /root/fsynced'
check "fsync saved within a second (then killed)" "fsynced" "$(cat "$W/out")"
start 'echo by-the-timer > /root/timer; echo started; sleep 60' 0
sleep 35
stop
run 'cat /root/timer'
check "the 30-second timer saved (then killed)" "by-the-timer" "$(cat "$W/out")"

echo "== killed while the blobs are written"
run 'echo before-kill > /root/generation; cd /root && sha256sum generation cow new.txt > sums-k; sync; echo ok'
blob_list > "$W/blobs-before"
start '
dd if=/dev/urandom of=/root/big2 bs=1M count=64 status=none
echo after-kill > /root/generation
echo marker > /root/marker
sync
echo not-reached
' 300
if wait_log "persist: saving generation" 120; then
    sleep 1
    stop
    ok "qemu killed in the middle of a save"
else
    stop
    bad "qemu killed in the middle of a save" "the save never started"
fi
blob_list | comm -13 "$W/blobs-before" - > "$W/orphans"
norph=$(wc -l < "$W/orphans")
if [ "$norph" -ge 1 ]; then ok "the killed save left $norph blob(s) behind"; else bad "the killed save left blobs behind"; fi
run 'cd /root && sha256sum -c --quiet sums-k && echo consistent; cat /root/generation; [ ! -e /root/marker ] && [ ! -e /root/big2 ] && echo none-of-the-killed-save'
check "the next start has the state before the kill" "consistent
before-kill
none-of-the-killed-save" "$(cat "$W/out")"
check "the killed save's blobs are deleted at boot" "persist: removed $norph blob(s) the saved state does not need" \
    "$(grep -o "persist: removed [0-9]* blob(s) the saved state does not need" "$W/err")"
# (Their ids are free again: the next save may use them.)
check "the blobs on the card are the ones the manifest names" "same" "$(refs_match)"

echo "== killed while the manifest is written"
start '
echo during-manifest > /root/generation
dd if=/dev/urandom of=/root/big3 bs=1M count=8 status=none
sync
echo not-reached
' 400
if wait_log "persist: writing manifest" 120; then
    sleep 0.2
    stop
    ok "qemu killed while it writes the manifest"
else
    stop
    bad "qemu killed while it writes the manifest" "it never wrote one"
fi
run 'cd /root && sha256sum -c --quiet sums-k && echo consistent; cat /root/generation; [ ! -e /root/big3 ] && echo no-big3'
check "the torn manifest is not loaded; the one before is" "consistent
before-kill
no-big3" "$(cat "$W/out")"
if grep -q "manifest.[01] is incomplete or damaged: ignored" "$W/err"; then ok "the torn manifest is reported"; else bad "the torn manifest is reported"; fi
check "the blobs on the card are the ones the manifest names" "same" "$(refs_match)"

echo "== a torn manifest (cut short)"
run 'echo v1 > /root/version; sync; echo ok'
run 'echo v2 > /root/version; echo ok'
gen_of() { od -An -t u8 -j 16 -N 8 "$1" 2>/dev/null | tr -d ' '; }
g0=$(gen_of "$STATE/manifest.0")
g1=$(gen_of "$STATE/manifest.1")
newest=0
[ "${g1:-0}" -gt "${g0:-0}" ] && newest=1
cp -r "$STATE" "$W/state-copy"
size=$(stat -c %s "$STATE/manifest.$newest")
truncate -s $((size - 20)) "$STATE/manifest.$newest"
run 'cat /root/version'
check "a torn newest manifest: the other one is loaded" "v1" "$(cat "$W/out")"
if grep -q "manifest.$newest is incomplete or damaged" "$W/err"; then ok "the cut manifest is reported"; else bad "the cut manifest is reported"; fi
run 'cat /root/version' "$W/state-copy"
check "the intact copy loads the newest" "v2" "$(cat "$W/out")"

echo "== another image: changes applied by path"
IMG2=$W/other.lximg
cp --reflink=auto "$IMG" "$IMG2"
# Another fingerprint: a different modification time for the root directory.
python3 -I - "$IMG2" <<'EOF'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    ino_off = struct.unpack_from("<Q", f.read(64), 16)[0]
    f.seek(ino_off + 24)
    mtime = struct.unpack("<q", f.read(8))[0]
    f.seek(ino_off + 24)
    f.write(struct.pack("<q", mtime + 1))
EOF
timeout 900 qemu-aarch64 "$BIN" -s "$W/state-copy" "$IMG2" /usr/bin/bash -c '
cat /root/version /root/hard /etc/hostname
[ ! -e /etc/fstab ] && [ ! -e /usr/share/doc/bash ] && ls /usr/share/licenses/zlib-moved
[ "$(stat -c %i /usr/bin/bash)" = "$(stat -c %i /root/bash-hardlink)" ] && echo image-hardlink-same-inode
stat -c "%a %u %g" /etc/hosts' >"$W/out" 2>"$W/err"
check "changes saved over another image" "v2
hello persist
second
modified hostname
LICENSE
image-hardlink-same-inode
640 12 34" "$(cat "$W/out")"
if grep -q "applied by path" "$W/err"; then ok "the other image is noticed"; else bad "the other image is noticed"; fi
rm -f "$IMG2"

echo "== pacman reinstalls packages; a restart keeps them whole"
M2=build/rootfs-m2.lximg
PKGS=$HOME/.cache/ubuntu-ounce/pkg
if [ -f "$M2" ] && [ -f "$PKGS/nano-9.3-1-aarch64.pkg.tar.xz" ] && [ -f "$PKGS/which-2.25-1-aarch64.pkg.tar.xz" ]; then
    mkdir -p "$W/pkgs"
    cp "$PKGS"/nano-9.3-1-aarch64.pkg.tar.xz* "$PKGS"/which-2.25-1-aarch64.pkg.tar.xz* "$W/pkgs/"
    pm() { timeout 900 qemu-aarch64 "$BIN" -s "$W/state-m2" -d "$W/pkgs" "$M2" /usr/bin/bash -c "$1" >"$W/out" 2>"$W/err"; }
    pm 'pacman -U --noconfirm /mnt/sd/nano-9.3-1-aarch64.pkg.tar.xz /mnt/sd/which-2.25-1-aarch64.pkg.tar.xz >/dev/null 2>&1; echo $?'
    check "pacman -U" "0" "$(cat "$W/out")"
    pm 'pacman -Qkk nano which 2>/dev/null; nano --version | head -1'
    check "after a restart: pacman finds them whole" "nano: 192 total files, 0 altered files
which: 9 total files, 0 altered files
 GNU nano, version 9.3" "$(cat "$W/out")"
else
    echo "skip  (needs $M2 and nano/which in $PKGS)"
fi

echo "== stores made through shared mappings"
# tests/shmtest.c's store mode maps a file MAP_SHARED and stores into it:
# nothing but msync, munmap, the 30-second scan or the quit tells the
# loader. A state directory of its own; the program from -d.
MS=$W/state-map
mkdir -p "$W/sd"
if (NDK_BIN=$W/ndk-bin . tools/ndk-env.sh && $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector \
    -mno-outline-atomics -fPIE -nostdlib -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack \
    -Wl,-z,max-page-size=65536 -Wl,-z,separate-loadable-segments -o "$W/sd/shmtest" tests/shmtest.c) 2>"$W/err"; then
    mrun() { timeout 300 qemu-aarch64 "$BIN" -s "$MS" -d "$W/sd" "$IMG" /usr/bin/bash -c "$1" >"$W/out" 2>"$W/err"; }
    mstart() {
        AO_PERSIST_TEST_DELAY=1 qemu-aarch64 "$BIN" -s "$MS" -d "$W/sd" "$IMG" /usr/bin/bash -c "$1" >"$W/out" 2>"$W/err" &
        qpid=$!
    }
    wait_out() {
        n=0
        while ! grep -q "$1" "$W/out" 2>/dev/null; do
            n=$((n + 1))
            [ $n -gt $(($2 * 10)) ] && return 1
            kill -0 "$qpid" 2>/dev/null || return 1
            sleep 0.1
        done
    }
    # msync(MS_SYNC) asks for a save within a second: there before the loader
    # is killed, the mapping still live.
    mstart '/mnt/sd/shmtest store /root/mapped.bin 4096 msync-bytes msync-hold'
    if wait_out synced 120; then
        wait_log "persist: saved generation" 30
        sleep 1
    fi
    stop
    mrun 'dd if=/root/mapped.bin bs=1 skip=4096 count=11 status=none; echo'
    check "msync(MS_SYNC) has a mapped file saved within a second (then killed)" "msync-bytes" "$(cat "$W/out")"
    # munmap, no msync: the next save has them (the timer's, then killed).
    mstart '/mnt/sd/shmtest store /root/mapped.bin 0 munmap-bytes munmap; sleep 100'
    if wait_out stored 120; then
        wait_log "persist: saved generation" 60
        sleep 1
    fi
    stop
    mrun 'head -c 12 /root/mapped.bin; echo'
    check "munmap without msync: the next save has the stores (the timer's, then killed)" "munmap-bytes" "$(cat "$W/out")"
    # A mapping that stays, no msync, no munmap, over contents sync() saved
    # first: only the 30-second scan finds the stores (a second save; then
    # killed).
    mstart 'printf xxxxxxxxxx > /root/scan.bin; sync; /mnt/sd/shmtest store /root/scan.bin 0 scan-bytes hold'
    if wait_out stored 120; then
        n=0
        while [ "$(grep -c "persist: saved generation" "$W/err")" -lt 2 ] && [ $n -lt 900 ]; do
            sleep 0.1
            n=$((n + 1))
        done
        sleep 1
    fi
    stop
    mrun 'cat /root/scan.bin; echo'
    check "a mapping that stays: the 30-second scan has its stores saved (then killed)" "scan-bytes" "$(cat "$W/out")"
    # The mapping still live when the loader leaves: the final save looks.
    mrun '/mnt/sd/shmtest store /root/live.bin 0 live-bytes hold & sleep 3; echo leaving'
    mrun 'cat /root/live.bin; echo'
    check "a mapping still live at the quit: the final save has its stores" "live-bytes" "$(cat "$W/out")"
    # The same bytes again: no new blob.
    find "$MS/data" -type f 2>/dev/null | sort >"$W/blobs-map-before"
    mrun '/mnt/sd/shmtest store /root/live.bin 0 live-bytes munmap; /mnt/sd/shmtest store /root/mapped.bin 0 munmap-bytes msync'
    find "$MS/data" -type f 2>/dev/null | sort >"$W/blobs-map-after"
    if [ "$(cat "$W/out")" = "stored
synced" ] && cmp -s "$W/blobs-map-before" "$W/blobs-map-after"; then
        ok "a page cache whose contents did not change makes no new blob"
    else
        bad "a page cache whose contents did not change makes no new blob" "$(cat "$W/out"; diff "$W/blobs-map-before" "$W/blobs-map-after")"
    fi
    # A big mapped file (more than a pack's 256 KiB: a blob of its own, which
    # the save copies from the page cache a piece at a time as it writes).
    mrun 'head -c 3145728 /dev/urandom > /root/bigmap.bin && /mnt/sd/shmtest store /root/bigmap.bin 3145000 big-mapped-bytes msync >/dev/null && sha256sum < /root/bigmap.bin'
    sum=$(cat "$W/out")
    mrun 'dd if=/root/bigmap.bin bs=1 skip=3145000 count=16 status=none; echo; sha256sum < /root/bigmap.bin'
    check "a big mapped file: its stores and the rest of it are saved" "big-mapped-bytes
$sum" "$(cat "$W/out")"
else
    bad "build shmtest" "$(cat "$W/err")"
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
