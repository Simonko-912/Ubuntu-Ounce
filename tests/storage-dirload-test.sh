#!/bin/sh
# An image directory whose entries cannot all be read into memory (the
# console's loader reserve has run out) loses none of them: the look that
# failed says ENOMEM, the next one reads the directory, and a change made
# there is saved without the image's other entries recorded as deleted.
# Before, the entries that failed were dropped for the session, and the
# next save deleted them for good (libraries in /usr/lib, say). At boot, a
# saved state that cannot be applied whole is not saved over.
#
#   tests/storage-dirload-test.sh [image]     (default build/rootfs-m1.lximg)
#
# AO_TEST_DIRLOAD_FAIL=PATH:N (PC builds) makes the Nth allocation for the
# entries of the image's directory PATH fail, once. In usr/lib/sasl2 (24
# entries) each entry takes three: its node, its entry, its name.
#
# Scratch files: build/storage-dirload-test/ (made again each time).
set -u
cd "$(dirname "$0")/.."
# (A copy of this file kept outside tests/ finds the project through
# AO_ROOT.)
[ -f build/rootfs-m1.lximg ] || cd "${AO_ROOT:-/home/desktop/Documents/ubuntu-ounce}" || exit 2
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
W=build/storage-dirload-test
pass=0
fail=0

rm -rf "$W"
mkdir -p "$W"

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/      /'
    sed 's/^/      stderr: /' "$W/err" | tail -4
}
check() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "wanted: $2
got:    $3"; fi; }
# run STATE SCRIPT [FAIL]: the guest's bash runs SCRIPT, saving in STATE;
# FAIL is AO_TEST_DIRLOAD_FAIL. Output in $W/out, the log in $W/err.
run() {
    AO_TEST_DIRLOAD_FAIL=${3:-} timeout 300 qemu-aarch64 "$BIN" -s "$1" "$IMG" /usr/bin/bash -c "$2" >"$W/out" 2>"$W/err"
}

run "$W/fresh" 'ls -A /usr/lib/sasl2; echo; ls -A /usr/share/licenses/zlib'
sasl2=$(sed -n '1,/^$/p' "$W/out" | sed '/^$/d')
zlib=$(sed '1,/^$/d' "$W/out")
if [ "$(printf '%s\n' "$sasl2" | wc -l)" -ge 3 ] && [ -n "$zlib" ]; then
    ok "the image's entries ($(printf '%s\n' "$sasl2" | wc -l) in /usr/lib/sasl2)"
else
    bad "the image's entries" "$(cat "$W/out")"
fi

# dirload N CHANGE: the first look into /usr/lib/sasl2 (a stat) has its Nth
# allocation fail; then CHANGE adds "added" there, and a sync. The next
# start must list the image's entries and "added".
dirload() {
    S=$W/state-$1
    run "$S" "
stat -c %n /usr/lib/sasl2/libplain.so.3.0.0 2>&1 | sed 's/.*: //'
$2
sync
echo done
" "usr/lib/sasl2:$1"
    check "sasl2:$1: the look that failed says so (ENOMEM, not a missing file)" "Cannot allocate memory
done" "$(cat "$W/out")"
    run "$S" "ls -A /usr/lib/sasl2"
    check "sasl2:$1: after a restart, /usr/lib/sasl2 has all its entries and the change" \
        "$(printf '%s\nadded\n' "$sasl2" | sort)" "$(sort "$W/out")"
}

echo "== the third entry's dirent cannot be had; a file is made beside the others"
dirload 8 'touch /usr/lib/sasl2/added'
echo "== the third entry's node cannot be had; a file is moved in"
dirload 7 'echo moved > /root/movable; mv /root/movable /usr/lib/sasl2/added'

echo "== rmdir of an image directory whose entries cannot be had"
S=$W/state-rmdir
run "$S" 'rmdir /usr/share/licenses/zlib 2>&1 | sed "s/.*: //"; sync; echo done' "usr/share/licenses/zlib:1"
check "rmdir fails rather than removing a full directory" "Cannot allocate memory
done" "$(cat "$W/out")"
run "$S" 'ls -A /usr/share/licenses/zlib 2>&1'
check "after a restart the directory and its file are there" "$zlib" "$(cat "$W/out")"

echo "== at boot, a saved directory whose image entries cannot be had"
# The saved state changes /usr/lib/sasl2; the next boot cannot read that
# directory's entries while it applies the state. That session must not
# save (its tree is not the saved state); the one after has it all.
S=$W/state-boot
run "$S" 'touch /usr/lib/sasl2/added; sync; echo done'
run "$S" 'ls -A /usr/lib/sasl2 | wc -l; echo meanwhile > /root/meanwhile; sync; echo done' "usr/lib/sasl2:2"
if grep -q "out of memory applying manifest" "$W/err"; then
    ok "boot: the state that cannot be applied whole is reported"
else
    bad "boot: the state that cannot be applied whole is reported"
fi
run "$S" 'ls -A /usr/lib/sasl2; [ ! -e /root/meanwhile ] && echo nothing-saved-meanwhile'
check "boot: the next start has the saved state whole, and nothing of the session between" \
    "$(printf '%s\nadded\nnothing-saved-meanwhile\n' "$sasl2" | sort)" "$(sort "$W/out")"

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
