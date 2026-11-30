#!/bin/sh
# /mnt/sd on the PC (-d DIR): a host directory through hostfs.c. Linux
# programs list, read, copy, move, delete and make files and directories
# there; the results are checked on the host's side. A file mapped
# MAP_SHARED (tests/shmtest.c) is one page cache with read() and write(),
# and its stores reach the host file at msync, soon after munmap, and at
# the quit while it is still mapped, but never another file that took its
# name (as on Linux, under plain qemu-aarch64); its page cache holds the
# pages mapped, not the whole file.
#
#   tests/hostfs-test.sh [image]     (default build/rootfs-m1.lximg)
#
# Scratch files: build/hostfs-test/ (made again each time).
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/arch-ounce-host}
W=build/hostfs-test
D=$W/sd
pass=0
fail=0

rm -rf build/hostfs-test
mkdir -p "$D/sub/deeper" "$D/empty"
echo hello > "$D/a.txt"
printf 'x' > "$D/sub/b"
echo deep > "$D/sub/deeper/c"
printf '#!/bin/sh\necho script ran with $1\n' > "$D/script.sh"
head -c 3000000 /dev/urandom > "$D/big.bin"
big_sum=$(sha256sum < "$D/big.bin" | cut -d' ' -f1)

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/      /'
    sed 's/^/      stderr: /' "$W/err" | tail -6
}
check() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "wanted: $2
got:    $3"; fi; }
# guest NAME WANTED SCRIPT: the guest's bash runs SCRIPT; its output must be WANTED
guest() {
    got=$(timeout 300 qemu-aarch64 "$BIN" -d "$D" "$IMG" /usr/bin/bash -c "$3" 2>"$W/err")
    check "$1" "$2" "$got"
}

echo "== reading"
guest "ls" "a.txt big.bin empty script.sh sub" 'ls /mnt/sd | tr "\n" " " | sed "s/ $//"'
guest "cat" "hello" 'cat /mnt/sd/a.txt'
guest "nested cat" "deep" 'cat /mnt/sd/sub/deeper/c'
guest "modes and owners" "777 0 0 regular file
777 0 0 directory" 'stat -c "%a %u %g %F" /mnt/sd/a.txt /mnt/sd/sub'
guest "sizes" "6 3000000" 'echo $(stat -c %s /mnt/sd/a.txt /mnt/sd/big.bin)'
guest "big file checksum" "$big_sum" 'sha256sum < /mnt/sd/big.bin | cut -d" " -f1'
guest "find" "/mnt/sd/sub/b
/mnt/sd/sub/deeper/c" 'find /mnt/sd/sub -type f | sort'
guest "a script runs from the card" "script ran with arg" '/mnt/sd/script.sh arg'
guest "getcwd inside" "/mnt/sd/sub/deeper" 'cd /mnt/sd/sub/deeper && pwd && cd .. && cd .. && [ "$(pwd)" = /mnt/sd ] || echo wrong'
guest "/proc/self/fd" "/mnt/sd/sub/deeper/c" 'cd /mnt/sd/sub && exec 3<deeper/c && readlink /proc/self/fd/3'
guest "same inode for the same path" "same" '[ "$(stat -c %i /mnt/sd/a.txt)" = "$(ls -i /mnt/sd/a.txt | cut -d" " -f1)" ] && echo same'
guest "statfs" "yes" 'df /mnt/sd | tail -1 | grep -q "[0-9]" && echo yes'

echo "== writing"
guest "cp onto the card" "ok" 'cp /etc/os-release /mnt/sd/copied && echo ok'
check "  host sees the copy" 'NAME="Arch Linux ARM"' "$(grep '^NAME=' "$D/copied")"
guest "cp big file within the card" "ok" 'cp /mnt/sd/big.bin /mnt/sd/sub/big-copy.bin && echo ok'
check "  host's copy is whole" "$big_sum" "$(sha256sum < "$D/sub/big-copy.bin" | cut -d' ' -f1)"
guest "cp from the card into the root" "ok" 'cp /mnt/sd/big.bin /root/x && cmp /root/x /mnt/sd/big.bin && echo ok'
guest "mv within the card" "ok" 'mv /mnt/sd/copied /mnt/sd/sub/moved && echo ok'
check "  host: moved" "no yes" "$([ -e "$D/copied" ] && echo yes || echo no) $([ -e "$D/sub/moved" ] && echo yes || echo no)"
guest "mv over an existing file" "replacement" 'echo replacement > /mnt/sd/r1; echo old > /mnt/sd/r2; mv /mnt/sd/r1 /mnt/sd/r2; cat /mnt/sd/r2'
check "  host: replaced" "replacement" "$(cat "$D/r2")"
guest "mv a directory" "ok" 'mv /mnt/sd/sub/deeper /mnt/sd/deeper2 && cat /mnt/sd/deeper2/c >/dev/null && echo ok'
check "  host: directory moved" "deep" "$(cat "$D/deeper2/c")"
guest "mv from the root onto the card (copy across)" "ok" 'echo across > /root/acr && mv /root/acr /mnt/sd/acr && [ ! -e /root/acr ] && echo ok'
check "  host: arrived" "across" "$(cat "$D/acr")"
guest "mkdir -p and write" "ok" 'mkdir -p /mnt/sd/n1/n2/n3 && echo written > /mnt/sd/n1/n2/n3/f && echo ok'
check "  host: new tree" "written" "$(cat "$D/n1/n2/n3/f")"
guest "append" "ok" 'echo one > /mnt/sd/app; echo two >> /mnt/sd/app; echo ok'
check "  host: appended" "one
two" "$(cat "$D/app")"
guest "overwrite truncates" "ok" 'echo looooooong > /mnt/sd/tr; echo s > /mnt/sd/tr; echo ok'
check "  host: truncated" "s" "$(cat "$D/tr")"
guest "dd in the middle of a file" "0123X56789" 'printf 0123456789 > /mnt/sd/mid; printf X | dd of=/mnt/sd/mid bs=1 seek=4 conv=notrunc status=none; cat /mnt/sd/mid'
guest "truncate -s" "4" 'truncate -s 4 /mnt/sd/mid; stat -c %s /mnt/sd/mid'
check "  host: truncated to 4" "4" "$(stat -c %s "$D/mid")"
guest "touch and chmod are accepted" "ok" 'touch /mnt/sd/t && chmod 600 /mnt/sd/t && chown 1:1 /mnt/sd/t && echo ok'
guest "two writers and a reader on one file" "a
b
c" 'exec 3>/mnt/sd/two; echo a >&3; echo b >> /mnt/sd/two; exec 4</mnt/sd/two; cat <&4 >/dev/null; echo c >> /mnt/sd/two; exec 3>&- 4<&-; cat /mnt/sd/two'
check "  host: all of it" "a
b
c" "$(cat "$D/two")"

echo "== removing"
guest "rm a file" "ok" 'rm /mnt/sd/a.txt && [ ! -e /mnt/sd/a.txt ] && echo ok'
check "  host: removed" "no" "$([ -e "$D/a.txt" ] && echo yes || echo no)"
guest "rmdir" "ok" 'rmdir /mnt/sd/empty && echo ok'
check "  host: directory removed" "no" "$([ -e "$D/empty" ] && echo yes || echo no)"
guest "rmdir of a full directory fails" "Directory not empty" 'rmdir /mnt/sd/n1 2>&1 | sed "s/.*: //"'
guest "rm -r" "ok" 'rm -r /mnt/sd/n1 && echo ok'
check "  host: tree removed" "no" "$([ -e "$D/n1" ] && echo yes || echo no)"

echo "== what FAT has not"
guest "symlink: EPERM" "Operation not permitted" 'ln -s x /mnt/sd/l 2>&1 | sed "s/.*: //"'
guest "hard link: EPERM" "Operation not permitted" 'ln /mnt/sd/r2 /mnt/sd/h 2>&1 | sed "s/.*: //"'
guest "mkfifo: EPERM" "Operation not permitted" 'mkfifo /mnt/sd/fifo 2>&1 | sed "s/.*: //"'
guest "missing file: ENOENT" "No such file or directory" 'cat /mnt/sd/nope 2>&1 | sed "s/.*: //"'

echo "== shared mappings"
if (NDK_BIN=$W/ndk-bin . tools/ndk-env.sh && $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector \
    -mno-outline-atomics -fPIE -nostdlib -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack \
    -Wl,-z,max-page-size=65536 -Wl,-z,separate-loadable-segments -o "$D/shmtest" tests/shmtest.c) 2>"$W/err"; then
    guest "a mapping, read() and write() see each other at once" "coherent: map: 1
coherent: another fd's read sees a store through the mapping: 1
coherent: the mapping sees a write through another fd: 1
coherent: done" '/mnt/sd/shmtest coherent /mnt/sd/coh.bin'
    check "  host: the mapping's store and the write are in the file" "M W" \
        "$(dd if="$D/coh.bin" bs=1 skip=100 count=1 status=none) $(dd if="$D/coh.bin" bs=1 skip=4101 count=1 status=none)"
    # In the background: the host file is looked at while the program still
    # holds its mapping (msync) or sleeps after munmap (the flusher).
    bg() {
        timeout 120 qemu-aarch64 "$BIN" -d "$D" "$IMG" /usr/bin/bash -c "$1" >"$W/out" 2>"$W/err" &
        qpid=$!
        n=0
        while ! grep -q "$2" "$W/out" 2>/dev/null && [ $n -lt 600 ] && kill -0 "$qpid" 2>/dev/null; do
            sleep 0.1
            n=$((n + 1))
        done
    }
    bg '/mnt/sd/shmtest store /mnt/sd/ms.bin 8192 written-at-msync msync-hold' synced
    got=$(dd if="$D/ms.bin" bs=1 skip=8192 count=16 status=none 2>/dev/null)
    kill "$qpid" 2>/dev/null
    wait "$qpid" 2>/dev/null
    check "msync(MS_SYNC) writes the stores to the host file (the mapping still live)" "written-at-msync" "$got"
    bg '/mnt/sd/shmtest store /mnt/sd/mu.bin 0 written-after-munmap munmap; sleep 30' stored
    got=
    n=0
    while [ "$got" != written-after-munmap ] && [ $n -lt 100 ]; do
        sleep 0.1
        got=$(head -c 20 "$D/mu.bin" 2>/dev/null)
        n=$((n + 1))
    done
    kill "$qpid" 2>/dev/null
    wait "$qpid" 2>/dev/null
    check "munmap and close without msync: the stores reach the host file soon after" "written-after-munmap" "$got"
    # The mapping still live when the loader leaves (bash, the first
    # program, ends first): the quit's write-back has the stores.
    timeout 120 qemu-aarch64 "$BIN" -d "$D" "$IMG" /usr/bin/bash -c \
        '/mnt/sd/shmtest store /mnt/sd/live.bin 4096 written-at-the-quit hold & sleep 3; echo leaving' \
        >"$W/out" 2>"$W/err"
    check "a mapping still live at the quit: the quit's write-back has the stores" "written-at-the-quit" \
        "$(dd if="$D/live.bin" bs=1 skip=4096 count=19 status=none 2>/dev/null | tr -d '\000')"
    # vs NAME MODE FILE ARGS...: shmtest MODE under plain qemu-aarch64 (Linux,
    # FILE in $W/lin) and under the loader (FILE in /mnt/sd) says the same.
    mkdir -p "$W/lin"
    vs() {
        name=$1 mode=$2 file=$3
        shift 3
        want=$(timeout 60 qemu-aarch64 "$D/shmtest" "$mode" "$W/lin/$file" "$@" 2>&1)
        guest "$name" "$want" "/mnt/sd/shmtest $mode /mnt/sd/$file $*"
    }
    # A mapped file removed or renamed over, its descriptor closed: the
    # stores through the old mapping are not the new file's (Linux sends them
    # to the old one), whether msync or the write-back after munmap has them.
    n=0
    for how in unlink rename; do
        for sync in msync munmap; do
            n=$((n + 1))
            vs "a mapped file, $how and another in its place, then $sync: the new file keeps its bytes" \
                replaced "rep$n.bin" "$how" "$sync"
            check "  host: the new file is as written" "nnnnnnnn" "$(head -c 8 "$D/rep$n.bin" 2>/dev/null)"
        done
    done
    vs "pwrite, then a store puts the old byte back: the file has the store" aba aba.bin
    check "  host: byte 0 is the store's" "0" "$(head -c 1 "$D/aba.bin" 2>/dev/null)"
    # A page of a 64 MiB file: a page of page cache, read from a slow card
    # (20 ms per MiB) in no time.
    got=$(AO_HOSTFS_TEST_DELAY=20 timeout 120 qemu-aarch64 "$BIN" -d "$D" "$IMG" /mnt/sd/shmtest window /mnt/sd/win.bin 64 \
        2>"$W/err")
    check "a page of a 64 MiB file mapped: a page of page cache (loader only), the store reaches the file" \
        "window: map a page in the middle: 1
window: Cached kB grew by: 4
window: msync: 0
window: the store is the file's: 1" "$got"
    check "  host: the store is in the file" "w" "$(dd if="$D/win.bin" bs=1 skip=$((32 * 1048576 + 7)) count=1 status=none)"
    rm -f "$D/win.bin" "$W/lin/win.bin"
    # 64 MiB stored through a mapping, unmapped, and the program (pid 1)
    # ends at once: the loader leaves while the flusher writes them back
    # (100 ms per MiB): its final save takes the write-back over and has
    # every store.
    AO_HOSTFS_TEST_DELAY=100 timeout 120 qemu-aarch64 "$BIN" -d "$D" "$IMG" /mnt/sd/shmtest dirty /mnt/sd/du.bin 64 munmap \
        >"$W/out" 2>"$W/err"
    check "64 MiB unmapped as the loader leaves: the final save has every store (pages with one)" "16384" \
        "$(python3 -I -c 'import sys; d = open(sys.argv[1], "rb").read(); print(sum(d[i] == 100 for i in range(0, len(d), 4096)))' \
            "$D/du.bin" 2>&1)"
    rm -f "$D/du.bin"
else
    bad "build shmtest" "$(cat "$W/err")"
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
