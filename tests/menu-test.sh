#!/bin/sh
# The + menu and the terminal's resume on the PC (loader/src/menu.c,
# quit.c), as tests/localterm-test.sh looks at VT 1: through the display's
# injected input (display_host.c, input_host.c) and VT 1's text.
#
#   tests/menu-test.sh [image]     (default build/rootfs-full.lximg)
#
# AO_BIN picks the loader (default build/host/ubuntu-ounce-host); OUT the
# directory for the screenshots and text dumps (default build/menu-test).
#   - + opens the menu (its lines: menudump), which takes every key while
#     it is open; B closes it, and the B does not reach the terminal;
#   - Quit and save asks again: B goes back, A twice quits; the quit hangs
#     the terminals up (SIGHUP), then SIGTERM, and keeps VT 1 and the
#     shell's directory in the state folder (-s);
#   - Save now saves (persist_sync), a tap on its line too; the switch to
#     the desktop says X is not running; a tap outside closes the menu;
#   - the next start, with the same state folder, asks in the menu's box
#     whether to show the last session's terminal; A: its scrollback is
#     back, a line says ubuntu-ounce restarted and the programs were closed,
#     and the shell starts in the saved directory; bash's history has the
#     commands of the session before (history -a, the image's
#     /etc/profile.d/ubuntu-ounce-history.sh: an image built with it);
#   - after another quit, B at the question starts fresh;
#   - resume_terminal=0 (AO_CFG) keeps nothing;
#   - what VT 1 had held when the menu opened goes up there (input.c):
#     Shift and Ctrl let go under the menu are let go in VT 1, and a touch
#     the menu cut short is no tap (no software keyboard);
#   - a call that keeps k_lock (a host FIFO's open on /mnt/sd, -d): the
#     menu opens, moves and closes, Save now waits for it, typed lines wait
#     and come in order once it lets go; then Quit while one keeps it: the
#     PC leaves within seconds, without the hang-up (the console waits,
#     its screen going on: nx/main.c);
#   - the console's contended k_lock (AO_KLOCK_TRY=0: every try of the
#     display's fails, as libounce's mutex makes them while threads take
#     turns): typing, Ctrl-C with two busy programs, and the quit's
#     hang-up and directory, all through the k_lock agent (kagent.c);
#   - no screen for the menu (AO_MENU_SCREEN=0, the console's gpu_fb=0):
#     + opens nothing, a program's gamepad gets it as BTN_START, and held
#     2 s it quits.
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-full.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
OUT=${OUT:-build/menu-test}
PORT=${PORT:-$((26000 + $$ % 1000))}
rm -rf "$OUT"
mkdir -p "$OUT/state"
pass=0
fail=0
n=0
EXTRA=""   # more of the loader's options for the next start (-d DIR)

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      | /' "$f" 2>/dev/null | grep -v '^      | $' | tail -15; done
}

# One loader run: $1 a name (its files), the rest its environment.
start() {
    name=$1
    shift
    FIFO=$OUT/$name.input
    rm -f "$FIFO"
    mkfifo "$FIFO"
    # shellcheck disable=SC2086
    env AO_SCREENSHOT="$OUT/$name-final.ppm" AO_DISPLAY_INPUT="$FIFO" "$@" \
        timeout 300 qemu-aarch64 "$BIN" -p "$PORT" -s "${STATE:-$OUT/state}" $EXTRA "$IMG" /usr/bin/bash -l \
        >"$OUT/$name.out" 2>"$OUT/$name.err" &
    LOADER=$!
    exec 3<>"$FIFO"
}
say() { printf '%s\n' "$*" >&3; }
# Types a string on the USB keyboard (HID usages; Shift for capitals).
usbtype() {
    python3 -I -c '
import sys
keys = {" ": 0x2c, "-": 0x2d, ".": 0x37, "/": 0x38, "\n": 0x28, ";": 0x33, "=": 0x2e, "_": (0x2d, 1)}
for c in sys.argv[1].replace("\\n", "\n"):
    if c.isalpha():
        u, shift = 4 + ord(c.lower()) - ord("a"), c.isupper()
    elif c.isdigit():
        u, shift = (0x27 if c == "0" else 0x1e + ord(c) - ord("1")), False
    else:
        k = keys[c]
        u, shift = (k if isinstance(k, tuple) else (k, 0))
    if shift:
        print("usbkey 0xe1 1")
    print("usbkey %d" % u)
    if shift:
        print("usbkey 0xe1 0")
' "$1" >&3
}
# The loader ends within $1 seconds: 0, and its status in $status.
ends_within() {
    i=0
    while kill -0 "$LOADER" 2>/dev/null && [ $i -lt $(($1 * 10)) ]; do sleep 0.1; i=$((i + 1)); done
    kill -0 "$LOADER" 2>/dev/null && return 1
    wait "$LOADER"
    status=$?
    return 0
}

wait_screen() {
    end=$(($(date +%s) + ${2:-20}))
    while [ "$(date +%s)" -le "$end" ]; do
        say "dumptext $OUT/wait.txt"
        sleep 0.4
        if [ -f "$OUT/wait.txt" ] && grep -Eq -- "$1" "$OUT/wait.txt"; then
            return 0
        fi
    done
    return 1
}
# The menu's lines now (menudump) into $OUT/menu.txt.
menu_now() {
    rm -f "$OUT/menu.txt"
    say "menudump $OUT/menu.txt"
    i=0
    while [ ! -f "$OUT/menu.txt" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
}
menu_has() { menu_now; grep -Eq -- "$1" "$OUT/menu.txt"; }
menu_closed() { menu_now; [ ! -s "$OUT/menu.txt" ]; }
# The menu's lines match $1 within $2 seconds (what a worker thread says).
menu_wait() {
    end=$(($(date +%s) + ${2:-10}))
    while [ "$(date +%s)" -le "$end" ]; do
        menu_has "$1" && return 0
        sleep 0.3
    done
    return 1
}
check() {
    what=$1
    shift
    if "$@"; then
        ok "$what"
    else
        bad "$what" "$OUT/wait.txt" "$OUT/menu.txt"
    fi
}
shot() {
    say "shot $OUT/$1.ppm"
    sleep 1
    if command -v python3 >/dev/null && [ -f "$OUT/$1.ppm" ]; then
        python3 -I - "$OUT/$1.ppm" "$OUT/$1.png" <<'EOF'
import struct, sys, zlib
d = open(sys.argv[1], 'rb').read()
i, fields = 0, []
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

# ---- the first session -----------------------------------------------------------
start first
check "a prompt on VT 1" wait_screen 'root@ubuntu' 90
say 'text cd /usr/share; echo before-the-quit\n'
check "a command before the menu" wait_screen '^before-the-quit$' 20
say 'text echo history-marker-1\n'
check "a command for the history" wait_screen '^history-marker-1$' 20

say "plus"
check "+ opens the menu" menu_has '^> Resume$'
for line in '^  Quit and save$' '^  Save now$' '^  Switch to the desktop \(VT 7\)$' '^  Software keyboard$' \
    '^HOME pauses ubuntu-ounce with everything still running$'; do
    grep -Eq -- "$line" "$OUT/menu.txt" && ok "the menu has: $line" || bad "the menu has: $line" "$OUT/menu.txt"
done
shot menu
say 'text echo typed-into-the-menu\n'
sleep 1.5
say "dumptext $OUT/wait.txt"
sleep 0.5
if grep -q '^typed-into-the-menu$' "$OUT/wait.txt"; then
    bad "the menu takes the keys (nothing reaches the terminal)" "$OUT/wait.txt"
else
    ok "the menu takes the keys (nothing reaches the terminal)"
fi
say "padbtn 0 B"
check "B closes the menu" menu_closed
say 'text echo bleed'
say "plus"
say "padbtn 0 B"
say 'text \n'
check "the B that closed the menu reaches nothing (no Backspace)" wait_screen '^bleed$' 20

# Held when the menu opens, let go while it is open: VT 1 lets go too (the
# menu's opening releases what it had: input.c's in_release_held).
say "usbkey 0xe1 1"          # Left Shift
say "plus"
say "usbkey 0xe1 0"
say "padbtn 0 B"
usbtype 'echo after-shift\n'
check "Shift let go under the menu is let go in VT 1 too" wait_screen '^after-shift$' 20
say "usbkey 0xe0 1"          # Left Ctrl
say "plus"
say "usbkey 0xe0 0"
say "padbtn 0 B"
usbtype 'echo after-ctrl\n'
check "Ctrl let go under the menu is let go in VT 1 too" wait_screen '^after-ctrl$' 20
# A tap on VT 1 asks for the software keyboard; a touch that the menu's
# opening cut short does not.
kb() { grep -c 'software keyboard was asked for' "$OUT/first.err"; }
k0=$(kb)
say "tap 200 200"
sleep 1
k1=$(kb)
[ "$k1" -gt "$k0" ] && ok "(control) a tap on VT 1 asks for the software keyboard" ||
    bad "(control) a tap on VT 1 asks for the software keyboard" "$OUT/first.err"
say "abs ABS_X 200"
say "abs ABS_Y 200"
say "key BTN_TOUCH 1"
say "plus"
say "key BTN_TOUCH 0"
say "padbtn 0 B"
sleep 1
check "the menu closes after the touch" menu_closed
[ "$(kb)" = "$k1" ] && ok "a touch the menu cut short is no tap (no keyboard)" ||
    bad "a touch the menu cut short is no tap (no keyboard)" "$OUT/first.err"

# Quit asks again; B goes back.
say "plus"
say "padbtn 0 DOWN"
check "Down chooses Quit and save" menu_has '^> Quit and save$'
say "padbtn 0 A"
check "Quit and save asks again" menu_has 'Press A again to quit, B to go back'
sleep 1
kill -0 "$LOADER" 2>/dev/null && ok "one A does not quit" || bad "one A does not quit" "$OUT/first.err"
say "padbtn 0 B"
check "B takes the question back, the menu stays" menu_has '^> Quit and save$'
grep -q 'Press A again' "$OUT/menu.txt" && bad "B takes the question back" "$OUT/menu.txt" || ok "the question is gone"
# Save now, with A, then with a tap on its line.
say "padbtn 0 DOWN"
say "padbtn 0 A"
check "Save now saves (persist_sync)" menu_wait '^Saved \([0-9.]+ s\)\.$'
say "padbtn 0 DOWN"
say "padbtn 0 A"
check "the desktop is not running: the menu says so" menu_has 'The desktop is not running'
say "tap 300 200"
check "a tap outside the box closes the menu" menu_closed
say "plus"
say "tap 600 485"           # Save now: the box (992x351 at 464,364), its fifth row
check "a tap on Save now saves" menu_wait '^Saved \([0-9.]+ s\)\.$'
say "padbtn 0 PLUS"
check "+ closes the menu" menu_closed

# Quit and save, for real.
say "plus"
say "padbtn 0 DOWN"
say "padbtn 0 A"
say "padbtn 0 A"
# The menu says Quitting while the programs save. With signal delivery
# they can all be gone at once (bash ends on SIGHUP), and the PC's loader
# with them, before the menu is read: that is the quit going on too.
if menu_has '^Quitting'; then
    ok "the menu shows the quit going on"
    shot quitting
else
    sleep 1
    ! kill -0 "$LOADER" 2>/dev/null && grep -q 'quit: every program ended by itself' "$OUT/first.err" &&
        ok "the menu shows the quit going on (it was over before the menu was read)" ||
        bad "the menu shows the quit going on" "$OUT/menu.txt" "$OUT/first.err"
fi
wait $LOADER
status=$?
exec 3>&-
[ "$status" = 0 ] && ok "the loader quits (status 0)" || bad "the loader quits (status $status)" "$OUT/first.err"
grep -q 'quit: SIGHUP to [1-9][0-9]* of [1-9][0-9]* process(es)' "$OUT/first.err" &&
    ok "the quit hangs the terminals up (SIGHUP)" || bad "the quit hangs the terminals up (SIGHUP)" "$OUT/first.err"
grep -q 'quit: SIGTERM to' "$OUT/first.err" || grep -q 'every program ended by itself' "$OUT/first.err" &&
    ok "then SIGTERM (or nothing was left)" || bad "then SIGTERM" "$OUT/first.err"
grep -q "and the shell's directory (/usr/share) are kept" "$OUT/first.err" &&
    ok "VT 1 and the shell's directory are kept" || bad "VT 1 and the shell's directory are kept" "$OUT/first.err"
[ -s "$OUT/state/terminal.resume" ] && ok "state/terminal.resume" || bad "state/terminal.resume" "$OUT/first.err"

# ---- the next start: the question, then A ----------------------------------------
start second
check "the next start asks whether to show the last terminal" menu_wait "^ubuntu-ounce kept the last session's terminal\.$" 90
grep -q '^Its shell was in /usr/share\.$' "$OUT/menu.txt" && ok "the question names the directory" ||
    bad "the question names the directory" "$OUT/menu.txt"
grep -q '^> Show it again: the shell starts in that directory$' "$OUT/menu.txt" && grep -q '^  Start fresh$' "$OUT/menu.txt" &&
    ok "Show it again (chosen) and Start fresh" || bad "Show it again (chosen) and Start fresh" "$OUT/menu.txt"
shot question
say "padbtn 0 A"
check "A closes the question" menu_closed
check "the last session's scrollback is back" wait_screen '^before-the-quit$' 60
check "a line says what happened" wait_screen 'ubuntu-ounce restarted: the programs from last time were closed\. The shell starts in /usr/share' 20
check "a prompt again" wait_screen 'root@ubuntu share\]' 60
say 'text pwd\n'
check "the shell starts in the saved directory" wait_screen '^/usr/share$' 20
if timeout 60 qemu-aarch64 "$BIN" "$IMG" /usr/bin/test -e /etc/profile.d/ubuntu-ounce-history.sh >/dev/null 2>&1; then
    say 'text grep -c history-marker-1 ~/.bash_history\n'
    check "bash's history has the last session's commands (history -a)" wait_screen '^1$' 20
else
    echo "skip  (bash's history: this image has no /etc/profile.d/ubuntu-ounce-history.sh)"
fi
[ ! -e "$OUT/state/terminal.resume" ] && [ -e "$OUT/state/terminal.resume.old" ] &&
    ok "the saved screen is shown once (terminal.resume.old)" || bad "the saved screen is shown once" "$OUT/second.err"
shot resumed
# Another quit, for the next question.
say 'text cd /etc; echo second-session\n'
check "a command in the second session" wait_screen '^second-session$' 20
say "plus"
say "padbtn 0 DOWN"
say "padbtn 0 A"
say "padbtn 0 A"
wait $LOADER
exec 3>&-

# ---- the next start: the question, then B -------------------------------------------
start third
check "the question again" menu_wait "^Its shell was in /etc\.$" 90
say "padbtn 0 B"
check "B starts fresh (the question closes)" menu_closed
check "a prompt in /" wait_screen 'root@ubuntu /\]' 60
say 'text pwd\n'
check "the shell starts in / (fresh)" wait_screen '^/$' 20
say "dumptext $OUT/wait.txt"
sleep 0.5
grep -q 'second-session\|ubuntu-ounce restarted' "$OUT/wait.txt" && bad "B shows nothing of the last session" "$OUT/wait.txt" ||
    ok "B shows nothing of the last session"
say 'text exit\n'
wait $LOADER
exec 3>&-

# ---- resume_terminal=0 ------------------------------------------------------------
printf 'resume_terminal=0\n' >"$OUT/off.cfg"
start fourth AO_CFG="$OUT/off.cfg"
check "a prompt (resume_terminal=0)" wait_screen 'root@ubuntu' 90
say 'text echo fourth-session\n'
check "a command (resume_terminal=0)" wait_screen '^fourth-session$' 20
say "plus"
say "padbtn 0 DOWN"
say "padbtn 0 A"
say "padbtn 0 A"
wait $LOADER
exec 3>&-
[ ! -e "$OUT/state/terminal.resume" ] && ok "resume_terminal=0 keeps nothing" ||
    bad "resume_terminal=0 keeps nothing" "$OUT/fourth.err"

# ---- a call that keeps k_lock --------------------------------------------------------
# hostfs opens host files with k_lock held, and a FIFO's open waits for a
# writer: a stand-in for a call that does not come back.
mkdir -p "$OUT/sd" "$OUT/state-stuck"
rm -f "$OUT/sd/fifo" "$OUT/sd/fifo2"
mkfifo "$OUT/sd/fifo" "$OUT/sd/fifo2"
STATE=$OUT/state-stuck
EXTRA="-d $OUT/sd"
start stuck
EXTRA=""
check "a prompt (k_lock test)" wait_screen 'root@ubuntu' 90
say 'text cat /mnt/sd/fifo; echo fifo-done\n'
sleep 3
say 'text echo typed-while-held\n'
sleep 2
say "dumptext $OUT/wait.txt"
sleep 0.5
grep -q '^typed-while-held$' "$OUT/wait.txt" && bad "(setup) a call keeps k_lock: the typed line waits" "$OUT/wait.txt" ||
    ok "(setup) a call keeps k_lock: the typed line waits"
say "plus"
check "the menu opens while a call keeps k_lock" menu_wait '^> Resume$' 10
say "padbtn 0 DOWN"
check "the menu moves while a call keeps k_lock" menu_wait '^> Quit and save$' 5
say "padbtn 0 DOWN"
say "padbtn 0 A"
check "Save now waits for k_lock (Saving...)" menu_wait '^Saving\.\.\.$' 5
say "padbtn 0 B"
check "B closes the menu while a call keeps k_lock" menu_closed
timeout 20 sh -c "echo released > '$OUT/sd/fifo'"
check "the call ends once the FIFO has a writer" wait_screen '^fifo-done$' 30
check "the line typed meanwhile arrives" wait_screen '^typed-while-held$' 30
grep -xE 'fifo-done|typed-while-held' "$OUT/wait.txt" | tr '\n' ' ' | grep -q '^fifo-done typed-while-held $' &&
    ok "in order: the call's end, then the line typed while it kept k_lock" || bad "in order" "$OUT/wait.txt"
i=0
while ! grep -q 'menu: Saved' "$OUT/stuck.err" && [ $i -lt 200 ]; do sleep 0.1; i=$((i + 1)); done
grep -q 'menu: Saved' "$OUT/stuck.err" && ok "Save now is done once k_lock is free" || bad "Save now is done" "$OUT/stuck.err"
# The Quit while a call keeps k_lock again.
say 'text cat /mnt/sd/fifo2\n'
sleep 3
say "plus"
say "padbtn 0 DOWN"
say "padbtn 0 A"
say "padbtn 0 A"
check "Quit is confirmed while a call keeps k_lock" menu_wait '^Quitting' 5
if ends_within 20; then
    ok "the PC's loader leaves while the call keeps k_lock (status $status)"
else
    bad "the PC's loader leaves while the call keeps k_lock" "$OUT/stuck.err"
    timeout 20 sh -c "echo released > '$OUT/sd/fifo2'"
    wait "$LOADER"
fi
exec 3>&-
grep -q 'quit: the kernel lock was held for 3000 ms: no hang-up' "$OUT/stuck.err" &&
    grep -q 'a call keeps the kernel lock: leaving without the final save' "$OUT/stuck.err" &&
    ok "the quit gives up on k_lock at its deadlines, and says so" || bad "the quit gives up on k_lock" "$OUT/stuck.err"
timeout 5 sh -c "echo released > '$OUT/sd/fifo2'" 2>/dev/null

# ---- the console's contended k_lock (AO_KLOCK_TRY=0) ---------------------------------
mkdir -p "$OUT/state-busy"
STATE=$OUT/state-busy
start busy AO_KLOCK_TRY=0
check "a prompt (every try of k_lock fails)" wait_screen 'root@ubuntu' 90
grep -q 'kagent: AO_KLOCK_TRY=0' "$OUT/busy.err" && ok "(AO_KLOCK_TRY=0 is on)" || bad "(AO_KLOCK_TRY=0 is on)" "$OUT/busy.err"
say 'text cd /usr/share; echo typed-through-the-agent\n'
check "typing goes through the k_lock agent" wait_screen '^typed-through-the-agent$' 20
say 'text seq 2 | xargs -P2 -n1 sh -c "cat /dev/zero > /dev/null"\n'
sleep 4
say 'text \x03'
sleep 1
say 'text echo after-ctrl-c\n'
check "Ctrl-C with two programs making calls back to back" wait_screen '^after-ctrl-c$' 30
say 'text (seq 2 | xargs -P2 -n1 sh -c "cat /dev/zero > /dev/null") &\n'
sleep 3
say "plus"
say "padbtn 0 DOWN"
say "padbtn 0 A"
say "padbtn 0 A"
if ends_within 60; then
    [ "$status" = 0 ] && ok "the quit, with two busy programs (status 0)" || bad "the quit (status $status)" "$OUT/busy.err"
else
    bad "the quit with two busy programs" "$OUT/busy.err"
    kill "$LOADER" 2>/dev/null
fi
exec 3>&-
grep -q 'quit: SIGHUP to [1-9][0-9]* of [1-9][0-9]* process(es)' "$OUT/busy.err" &&
    ok "the hang-up gets k_lock through the agent" || bad "the hang-up gets k_lock through the agent" "$OUT/busy.err"
grep -q "and the shell's directory (/usr/share) are kept" "$OUT/busy.err" &&
    ok "so does the shell's directory" || bad "the shell's directory through the agent" "$OUT/busy.err"

# ---- no screen for the menu (AO_MENU_SCREEN=0) ---------------------------------------
mkdir -p "$OUT/state-headless"
STATE=$OUT/state-headless
start headless AO_MENU_SCREEN=0
check "a prompt (no screen for the menu)" wait_screen 'root@ubuntu' 90
say "pad 1 pro"
say "padbtn 1 PLUS"
sleep 1
grep -q 'input: + pressed; there is no screen for the menu: hold it 2 s to quit' "$OUT/headless.err" &&
    ok "+ on a terminal's controller says to hold it" || bad "+ says to hold it" "$OUT/headless.err"
say 'text cat /dev/input/event3 > /tmp/ev3.bin &\n'
sleep 3
grep -q "controller 1 is a program's gamepad now" "$OUT/headless.err" && ok "(cat has the gamepad)" ||
    bad "(cat has the gamepad)" "$OUT/headless.err"
say "padbtn 1 PLUS"
sleep 1
# An input_event is 24 bytes: od's 9th to 12th u16 are its type, code and value.
say "text echo start-\$(od -An -v -tu2 -w24 /tmp/ev3.bin | grep -cE '^( +[0-9]+){8} +1 +315 +1 +0\$')\\n"
check "a program's gamepad gets + as BTN_START" wait_screen '^start-[1-9][0-9]*$' 20
say "padbtn 1 PLUS 1"
sleep 3
say "padbtn 1 PLUS 0"
if ends_within 30; then
    [ "$status" = 0 ] && ok "+ held 2 s on a program's gamepad quits (status 0)" ||
        bad "+ held quits (status $status)" "$OUT/headless.err"
else
    bad "+ held 2 s on a program's gamepad quits" "$OUT/headless.err"
    kill "$LOADER" 2>/dev/null
fi
exec 3>&-
grep -q 'input: + held: quitting' "$OUT/headless.err" && ok "(the log says why)" || bad "(the log says why)" "$OUT/headless.err"
grep -q 'menu: open' "$OUT/headless.err" && bad "no menu opens without a screen" "$OUT/headless.err" ||
    ok "no menu opens without a screen"

echo "== $pass passed, $fail failed (screens in $OUT)"
[ "$fail" = 0 ]
