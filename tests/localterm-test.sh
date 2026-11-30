#!/bin/sh
# The on-screen terminal (VT 1) on the PC: types into it through the
# display's injected input (display_host.c) and looks at what it shows.
#
#   tests/localterm-test.sh [image]     (default build/rootfs-m1.lximg)
#
# AO_BIN picks the loader (default build/host/arch-ounce-host); OUT the
# directory for the screenshots and text dumps (default build/localterm-test).
# Each check reads VT 1's text (the "dumptext" command); the screenshots
# (PPM, and PNG when python3 is there) are for looking at.
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/arch-ounce-host}
OUT=${OUT:-build/localterm-test}
PORT=${PORT:-$((24000 + $$ % 1000))}
rm -rf "$OUT"
mkdir -p "$OUT"
FIFO=$OUT/input
mkfifo "$FIFO"
pass=0
fail=0

AO_SCREENSHOT=$OUT/final.ppm AO_DISPLAY_INPUT=$FIFO \
    timeout 300 qemu-aarch64 "$BIN" -p "$PORT" "$IMG" /usr/bin/bash -l >"$OUT/stdout.txt" 2>"$OUT/stderr.txt" &
LOADER=$!
# Read-write: opening never waits for the loader.
exec 3<>"$FIFO"

say() { printf '%s\n' "$*" >&3; }

# Waits (up to $2 seconds) until VT 1's text matches the regex $1.
n=0
wait_screen() {
    end=$(($(date +%s) + ${2:-20}))
    while [ "$(date +%s)" -le "$end" ]; do
        n=$((n + 1))
        say "dumptext $OUT/wait.txt"
        sleep 0.4
        if [ -f "$OUT/wait.txt" ] && grep -Eq -- "$1" "$OUT/wait.txt"; then
            return 0
        fi
    done
    return 1
}

check() {
    name=$1
    shift
    if "$@"; then
        pass=$((pass + 1))
        printf 'ok    %s\n' "$name"
    else
        fail=$((fail + 1))
        printf 'FAIL  %s\n' "$name"
        sed 's/^/      | /' "$OUT/wait.txt" 2>/dev/null | grep -v '^      | $' | tail -15
    fi
}

shot() {
    say "shot $OUT/$1.ppm"
    say "dumptext $OUT/$1.txt"
    sleep 1
    if command -v python3 >/dev/null && [ -f "$OUT/$1.ppm" ]; then
        python3 -I - "$OUT/$1.ppm" "$OUT/$1.png" <<'EOF'
import struct, sys, zlib
d = open(sys.argv[1], 'rb').read()
head, i, fields = d, 0, []
while len(fields) < 4:
    while d[i:i+1].isspace(): i += 1
    j = i
    while not d[j:j+1].isspace(): j += 1
    fields.append(d[i:j]); i = j
w, h = int(fields[1]), int(fields[2]); px = d[i + 1:]
raw = b''.join(b'\0' + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
def chunk(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
open(sys.argv[2], 'wb').write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0))
                              + chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))
EOF
    fi
}

check "a prompt on VT 1" wait_screen 'root@alarm' 60
check "no escape residue in the prompt" sh -c "! grep -Eq '\\]0;|2004[hl]|\\[\\?|\\[0m|\\[01;' '$OUT/wait.txt'"

say 'text echo hi\n'
check "echo hi" wait_screen '^hi$' 20
shot echo-hi

say 'text printf "\\033[1;31mred\\033[0m \\033[38;5;27mblue256\\033[0m \\033[38;2;0;200;0mgreen24\\033[0m\\n"\n'
check "colors" wait_screen '^red blue256 green24$' 20

say 'text ls --color=auto /usr\n'
# The whole line: any escape-sequence residue would break the match.
check "ls --color" wait_screen '^bin  include  lib  local  sbin  share  src$' 20

say 'text stty size\n'
check "stty size is the screen's" wait_screen '^40 120$' 20

# readline: Ctrl-A goes to the start of the line, then the line is fixed.
say 'text cho fixed'
say 'key KEY_LEFTCTRL 1'
say 'text a'
say 'key KEY_LEFTCTRL 0'
say 'text e\n'
check "readline editing (Ctrl-A)" wait_screen '^fixed$' 20

# Arrow keys: the history.
say 'key KEY_UP'
say 'key KEY_ENTER'
check "history with the Up key" wait_screen '^fixed$' 20

# less: the alternate screen, then back.
say 'text less /etc/os-release\n'
check "less shows the file" wait_screen 'NAME="Arch Linux ARM"' 20
shot less
say 'text q'
check "back from less" wait_screen '^\[?root@alarm' 20

# nano: an ncurses program; Ctrl-X leaves it.
say 'text nano /etc/hostname\n'
check "nano starts" wait_screen 'GNU nano' 20
shot nano
say 'key KEY_LEFTCTRL 1'
say 'text x'
say 'key KEY_LEFTCTRL 0'
check "nano quits with Ctrl-X" wait_screen '^\[?root@alarm' 20

# top: a full-screen procps program; q quits.
say 'text top -d 1\n'
check "top starts" wait_screen 'Tasks:' 20
shot top
say 'text q'
check "top quits" wait_screen '^\[?root@alarm' 20

# A klog-style line arrives while a prompt is being edited: it goes above
# the prompt, and the typed line still runs.
say 'text echo still'
say 'log display test: a log line'
say 'text  works\n'
check "a log line above the prompt" wait_screen 'display test: a log line' 20
check "the edited line after the log" wait_screen '^still works$' 20
shot log

say 'text clear\n'
sleep 1
say 'text echo hi\n'
check "echo hi on a clear screen" wait_screen '^hi$' 20
shot final-screen

say 'text exit\n'
wait $LOADER
status=$?
check "the shell exits (status $status)" [ "$status" = 0 ]
check "the final screenshot" [ -s "$OUT/final.ppm" ]
exec 3>&-
echo "== $pass passed, $fail failed (screens in $OUT)"
[ "$fail" = 0 ]
