#!/bin/sh
# The input devices on the PC (loader/src/input.c, evdev.c, evdev_sys.c),
# driven through the test hooks that stand in for hid (input_host.c):
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/input-test.sh [image]
#
# The image needs X and xev: build/rootfs-full.lximg (rootfs/packages-full.txt),
# or any image made from packages-x11.txt; with xorg-xinput and evtest in it
# (packages-full.txt has them since this work) their checks run too, else
# they say skip. The parts:
#   0. tests/input-ring-test.c, on the PC itself: input_ring.c's reader of
#      hid's rings of samples (a ring out of step never hangs it).
#   1. input-edge.c (no libc, a static PIE) under plain qemu-aarch64: the
#      numbers the loader uses against Linux's own headers (struct sizes,
#      ioctls, codes); then the same under the loader.
#   2. input-edge check under the loader: evdev, joydev, force feedback,
#      /sys/class/input, /proc/bus/input and hot-plug, with a Pro
#      Controller that comes, rumbles, presses, goes, and a Joy-Con pair
#      that comes after it. (The PC's own /dev/input is its user's keyboard
#      and mouse: nothing here opens it, so these answers are checked
#      against Linux's documented ones rather than the PC's.)
#   3. VT 1 (as tests/localterm-test.sh looks at it): a USB keyboard types,
#      with Shift, the keypad and Num Lock, and Linux's autorepeat (which
#      any key's release stops); a USB mouse clicks and scrolls for a
#      program that asked for the mouse; a controller types until a program
#      opens its gamepad (which reads A as BTN_EAST), and again after, and
#      a button held while the program closes it does not type; evtest
#      lists the devices; /sys/class/input shows them.
#   4. X (as tests/x11-test.sh starts it): the USB keyboard's keys and the
#      mouse's five buttons and two wheels reach xev; a key, and the
#      controller's D-pad, held when the + menu opens over X go up there
#      (one press, one release: X's own autorepeat does not run on); xinput
#      lists X's devices.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${AO_ROOT:-$HERE/..}
cd "$ROOT"
IMG=${1:-build/rootfs-full.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/input-test.XXXXXX") || exit 1
trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$T"' EXIT
PORT=${PORT:-$((25000 + $$ % 1000))}
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" 2>/dev/null | grep -v 'is not implemented' | tail -15; done
}

# ---- 0. hid's rings (input_ring.c), on the PC ----------------------------------------
if cc -O2 -Wall -pthread -I"$ROOT/loader/src" -o "$T/input-ring-test" "$HERE/input-ring-test.c" \
    "$ROOT/loader/src/input_ring.c" 2>"$T/cc" && timeout 60 "$T/input-ring-test" >"$T/ring" 2>&1; then
    ok "hid's rings: $(tail -1 "$T/ring")"
else
    bad "hid's rings (input-ring-test)" "$T/cc" "$T/ring"
fi

# ---- 1. the ABI, under Linux and the loader ---------------------------------------
NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
if ! $NDK_CC -O2 -Wall -ffreestanding -fno-builtin -fno-stack-protector -mno-outline-atomics -fPIE -nostdlib \
    -static-pie -Wl,--no-dynamic-linker -Wl,-z,noexecstack -Wl,-z,max-page-size=65536 \
    -Wl,-z,separate-loadable-segments -o "$T/input-edge" "$HERE/input-edge.c" 2>"$T/cc"; then
    bad "build input-edge" "$T/cc"
    exit 1
fi
chmod 755 "$T/input-edge"
if timeout 60 qemu-aarch64 "$T/input-edge" abi >"$T/out" 2>&1 && grep -q '^input-edge abi: ok$' "$T/out"; then
    ok "the loader's numbers are Linux's (input-edge abi under plain qemu-aarch64)"
else
    bad "input-edge abi under plain qemu-aarch64 (Linux)" "$T/out"
fi
if timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/input-edge abi >"$T/out" 2>"$T/err" &&
    grep -q '^input-edge abi: ok$' "$T/out"; then
    ok "input-edge abi under the loader"
else
    bad "input-edge abi under the loader" "$T/out" "$T/err"
fi

# ---- 2. the devices' answers, with a controller that comes and goes ---------------
: >"$T/in"
(AO_INPUT=$T/in timeout 180 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/input-edge check >"$T/check" 2>"$T/check.err"
    echo "rc=$?" >>"$T/check") &
done_steps=""
i=0
while [ $i -lt 1500 ] && ! grep -q '^rc=' "$T/check" 2>/dev/null; do
    i=$((i + 1))
    sleep 0.1
    for s in connect rumble rumble-off buttons js disconnect reconnect; do
        case " $done_steps " in *" $s "*) continue ;; esac
        grep -q "^WAIT $s\$" "$T/check" 2>/dev/null || continue
        done_steps="$done_steps $s"
        case $s in
        connect) echo "pad 1 pro" >>"$T/in" ;;
        rumble) sleep 0.4; echo "rumbledump $T/rumble-on" >>"$T/in" ;;
        rumble-off) sleep 0.4; echo "rumbledump $T/rumble-off" >>"$T/in" ;;
        buttons) printf 'padbtn 1 A 1\npadstick 1 32767 0 0 0\npadbtn 1 A 0\n' >>"$T/in" ;;
        js) echo "padbtn 1 B 1" >>"$T/in" ;;
        disconnect) echo "pad 1 none" >>"$T/in" ;;
        reconnect) echo "pad 2 joydual" >>"$T/in" ;;
        esac
    done
done
if grep -q '^input-edge: all ok$' "$T/check" && grep -q '^rc=0$' "$T/check"; then
    ok "evdev, joydev, force feedback, /sys/class/input, /proc/bus/input, hot-plug (input-edge check)"
else
    bad "input-edge check under the loader" "$T/check" "$T/check.err"
fi
sleep 0.5
if [ "$(cat "$T/rumble-on" 2>/dev/null)" = "1 32768 16384" ] && [ "$(cat "$T/rumble-off" 2>/dev/null)" = "1 0 0" ]; then
    ok "FF_RUMBLE plays on the controller (32768/16384), and stops"
else
    printf 'on: %s\noff: %s\n' "$(cat "$T/rumble-on" 2>/dev/null)" "$(cat "$T/rumble-off" 2>/dev/null)" >"$T/r"
    bad "FF_RUMBLE reaches the controller's rumble" "$T/r"
fi
if grep -q 'input: controller 1 (Pro Controller) connected: /dev/input/event3 and /dev/input/js0' "$T/check.err" &&
    grep -q 'input: controller 1 (Pro Controller) disconnected' "$T/check.err" &&
    [ "$(grep -c 'input: controller 1 (Pro Controller) connected' "$T/check.err")" = 1 ]; then
    ok "hot-plug is logged, once per change"
else
    bad "hot-plug is logged once per change" "$T/check.err"
fi

# ---- 3. VT 1 ----------------------------------------------------------------------------
# What the image has (evtest and xinput are not in every one).
timeout 120 qemu-aarch64 "$BIN" "$IMG" /usr/bin/bash -c \
    'test -x /usr/bin/evtest && echo have-evtest; test -x /usr/bin/xinput && echo have-xinput' >"$T/have" 2>/dev/null
grep -q have-evtest "$T/have" && HAVE_EVTEST=1 || HAVE_EVTEST=0
grep -q have-xinput "$T/have" && HAVE_XINPUT=1 || HAVE_XINPUT=0
FIFO=$T/vt1-input
mkfifo "$FIFO"
AO_SCREENSHOT=$T/vt1.ppm AO_DISPLAY_INPUT=$FIFO \
    timeout 400 qemu-aarch64 "$BIN" -p "$PORT" "$IMG" /usr/bin/bash -l >"$T/vt1.out" 2>"$T/vt1.err" &
LOADER=$!
exec 3<>"$FIFO"
say() { printf '%s\n' "$*" >&3; }

# Waits (up to $2 seconds) until VT 1's text matches the regex $1.
wait_screen() {
    end=$(($(date +%s) + ${2:-20}))
    while [ "$(date +%s)" -le "$end" ]; do
        say "dumptext $T/screen.txt"
        sleep 0.4
        if [ -f "$T/screen.txt" ] && grep -Eq -- "$1" "$T/screen.txt"; then
            return 0
        fi
    done
    return 1
}
check() {
    name=$1
    shift
    if "$@"; then
        ok "$name"
    else
        cp "$T/screen.txt" "$T/last-screen.txt" 2>/dev/null
        bad "$name" "$T/last-screen.txt"
    fi
}
# Types a string on the USB keyboard (HID usages; Shift for capitals).
usbtype() {
    python3 -I -c '
import sys
keys = {" ": 0x2c, "-": 0x2d, ".": 0x37, "/": 0x38, "\n": 0x28, ";": 0x33, "=": 0x2e, "_": (0x2d, 1), ">": (0x37, 1)}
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

check "a prompt on VT 1" wait_screen 'root@ubuntu' 90
usbtype 'echo usb-keyboard\n'
check "the USB keyboard types into VT 1's shell" wait_screen '^usb-keyboard$' 20
usbtype 'echo Shift-Works\n'
check "Shift (HID usage 0xe1)" wait_screen '^Shift-Works$' 20
# Linux's autorepeat: 250 ms, then every 33 ms (a second: about 23 more).
usbtype 'echo '
say "usbkey 4 1"
say "sleep 1000"
say "usbkey 4 0"
usbtype '\n'
check "autorepeat: a held key repeats (Linux's 250 ms / 33 ms)" wait_screen '^a{15,40}$' 20
# Any key's release stops it (input_pass_values): a and b held, b repeats,
# a let go: no more b's, though b is still down (about 11; 55 if not).
usbtype 'echo '
say "usbkey 4 1"
say "usbkey 5 1"
say "sleep 600"
say "usbkey 4 0"
say "sleep 1500"
say "usbkey 5 0"
usbtype '\n'
check "autorepeat stops when any key is let go" wait_screen '^ab{4,25}$' 20
# The keypad: digits with Num Lock (on at first), Home with it off.
usbtype 'echo '
say "usbkey 0x59"
say "usbkey 0x5a"
usbtype '\n'
check "the keypad types digits (Num Lock on)" wait_screen '^12$' 20
say "usbkey 0x53"
usbtype 'cho numlock-off'
say "usbkey 0x5f"   # KP7: Home, with Num Lock off
usbtype 'e\n'
say "usbkey 0x53"
check "Num Lock off: the keypad's 7 is Home" wait_screen '^numlock-off$' 20
# F-keys and the editing keys: Home and End through readline.
usbtype 'cho edit'
say "usbkey 0x4a"   # Home
usbtype 'e'
say "usbkey 0x4d"   # End
usbtype '-keys\n'
check "Home and End (readline)" wait_screen '^edit-keys$' 20

# The mouse, for a program that asked for it (SGR reports, cat -v shows them).
say 'text printf "\\033[?1000h\\033[?1006h"; cat -v\n'
sleep 2
say "usbmouse 160 54 1"     # 10 cells right, 2 down, the left button
say "usbmouse 0 0 0"
say "usbmouse 0 0 0 1"      # the wheel, away from the user
usbtype '\n'
check "a USB mouse clicks in VT 1 for a program that asked (1000/1006)" wait_screen '\^\[\[<0;11;3M\^\[\[<0;11;3m\^\[\[<64;11;3M' 20
say "usbkey 0xe0 1"
say "usbkey 6"              # Ctrl-C ends cat
say "usbkey 0xe0 0"
say 'text printf "\\033[?1000l\\033[?1006l"\n'

# A controller types into the terminal until a program opens its gamepad
# (cat here: any reader of /dev/input/event3; it is ended with SIGKILL, for
# until the signals work an evdev read ends only for that one).
say "pad 1 pro"
say 'text echo role-terminal'
say "padbtn 1 A"
check "a controller types (A is Enter) while no program has it" wait_screen '^role-terminal$' 20
say 'text cat /dev/input/event3 > /tmp/ev3.bin &\n'
sleep 4
say 'text echo role-gamepad'
say "padbtn 1 A"
sleep 2
say "dumptext $T/screen.txt"
sleep 0.5
if grep -q '^role-gamepad$' "$T/screen.txt"; then
    bad "a program's gamepad does not type (A reached the terminal)" "$T/screen.txt"
else
    ok "a program's gamepad does not type into the terminal"
fi
usbtype '\n'
check "(the keyboard still types)" wait_screen '^role-gamepad$' 20
# What it read: an input_event is 24 bytes, od's 9th to 12th u16 its type,
# code and value: EV_KEY, 305 (BTN_EAST), 1. (A marker: the count alone
# could match a number on the screen from before.)
say "text echo btn-east-\$(od -An -v -tu2 -w24 /tmp/ev3.bin | grep -cE '^( +[0-9]+){8} +1 +305 +1 +0\$')\\n"
check "the program reads the A button as BTN_EAST" wait_screen '^btn-east-[1-9][0-9]*$' 20
say 'text kill -KILL %1; sleep 1; echo role-back\n'
check "the program ends" wait_screen '^role-back$' 20
say 'text echo role-again'
say "padbtn 1 A"
check "the controller types again once the program closed it" wait_screen '^role-again$' 20
# A held while the program closes the gamepad stays the program's until
# let go: it is no Enter for the read after it. (Not timeout(1): without
# the signals work its SIGALRM handler never runs.)
say 'text cat /dev/input/event3 > /dev/null & sleep 3; kill -KILL $!; wait $! 2>/dev/null; read -r -p "typed: " x; echo "got [$x]"\n'
sleep 1.5
say "padbtn 1 A 1"
sleep 3.5
say "padbtn 1 A 0"
sleep 1
usbtype 'notleaked\n'
check "a button held while the program closes its gamepad does not type" wait_screen '^got \[notleaked\]$' 20
if [ "$HAVE_EVTEST" = 1 ]; then
    say 'text evtest < /dev/null 2>&1 | grep -E "^/dev/input/event"\n'
    check "evtest lists the gamepad" wait_screen '^/dev/input/event3:[[:space:]]+Nintendo Switch Pro Controller$' 30
    check "evtest lists the keyboard" wait_screen '^/dev/input/event0:[[:space:]]+ubuntu-ounce keyboard$' 5
else
    echo "skip  evtest lists the devices (this image has no evtest)"
fi
say 'text ls /sys/class/input | tr "\\n" " "; echo\n'
check "/sys/class/input" wait_screen '^event0 event1 event2 event3 input0 input1 input2 input3 js0$' 20
say 'text echo devices-$(grep -c "^I:" /proc/bus/input/devices)\n'
check "/proc/bus/input/devices lists 4 devices" wait_screen '^devices-4$' 20
say "shot $T/vt1-final.ppm"
say 'text exit\n'
wait $LOADER
exec 3>&-

# ---- 4. X -----------------------------------------------------------------------------
: >"$T/xin"
cat >"$T/guest.sh" <<'EOF'
export DISPLAY=:0
. /etc/profile.d/x11-ubuntu-ounce.sh
/usr/lib/Xorg :0 vt7 -nolisten tcp -dumbSched -noreset -logfile /tmp/Xorg.0.log > /tmp/xorg.out 2>&1 &
i=0
while [ ! -S /tmp/.X11-unix/X0 ] && [ $i -lt 600 ]; do sleep 0.5; i=$((i + 1)); done
[ -S /tmp/.X11-unix/X0 ] && echo "X-SOCKET" || { echo "X-NO-SOCKET"; cat /tmp/xorg.out; exit 1; }
xinput list --name-only | sed 's/^/xinput: /'
xev -geometry 400x300+0+0 -name xev-input > /tmp/xev.txt 2>&1 &
i=0
while ! grep -q "^Expose" /tmp/xev.txt && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
echo "READY-XEV"
i=0
while ! grep -q "keysym 0xffc6, F9" /tmp/xev.txt && [ $i -lt 240 ]; do sleep 0.5; i=$((i + 1)); done
sleep 1
grep -oE "keysym 0x[0-9a-f]+, [A-Za-z_0-9]+|button [0-9]+" /tmp/xev.txt | sort -u | sed 's/^/xev: /'
for k in "keysym 0x62, b" "keysym 0x61, a" "keysym 0xff53, Right"; do
    p=$(grep -A2 "^KeyPress" /tmp/xev.txt | grep -c "$k")
    r=$(grep -A2 "^KeyRelease" /tmp/xev.txt | grep -c "$k")
    echo "COUNT $k press=$p release=$r"
done
echo "XEV-DONE"
sleep 1000
EOF
AO_INPUT="$T/xin" timeout 400 qemu-aarch64 "$BIN" "$IMG" /usr/bin/bash -c "$(cat "$T/guest.sh")" >"$T/x.log" 2>&1 &
XPID=$!
wait_log() {
    i=0
    while ! grep -q "$1" "$T/x.log" 2>/dev/null; do
        i=$((i + 1))
        [ $i -gt $(($2 * 2)) ] && return 1
        kill -0 "$XPID" 2>/dev/null || return 1
        sleep 0.5
    done
}
if wait_log READY-XEV 400; then
    ok "Xorg and xev start"
    # The pointer into xev's window first, at the top left (with no window
    # manager the window under the pointer has the keyboard).
    {
        echo "usbmouse -3000 -3000 0"
        echo "sleep 200"
        echo "usbmouse 60 60 0"
        echo "sleep 300"
        echo "usbkey 0x3e"          # F5
        echo "usbkey 0x4a"          # Home
        echo "usbkey 0x59"          # KP1
        echo "usbkey 0x4c"          # Delete
        echo "usbkey 0xe1 1"
        echo "usbkey 4"             # Shift + a
        echo "usbkey 0xe1 0"
        echo "usbmouse 0 0 1"       # left
        echo "usbmouse 0 0 0"
        echo "usbmouse 0 0 16"      # back: BTN_SIDE, X's button 8
        echo "usbmouse 0 0 0"
        echo "usbmouse 0 0 8"       # forward: BTN_EXTRA, button 9
        echo "usbmouse 0 0 0"
        # (Apart: motion and wheel turns within 2 ms are one packet, summed.)
        echo "usbmouse 0 0 0 1"     # the wheel up: button 4
        echo "sleep 100"
        echo "usbmouse 0 0 0 -1"    # down: 5
        echo "sleep 100"
        echo "usbmouse 0 0 0 0 1"   # right: 7
        echo "sleep 300"
        # (control) b down and up, no menu: one press, one release.
        echo "usbkey 5 1"
        echo "sleep 200"
        echo "usbkey 5 0"
        echo "sleep 300"
        # a held when + opens the menu, let go under it, B closes it: X
        # must see a go up (else its own autorepeat types it on and on).
        echo "usbkey 4 1"
        echo "sleep 200"
        echo "plus"
        echo "sleep 300"
        echo "usbkey 4 0"
        echo "sleep 300"
        echo "padbtn 0 B"
        echo "sleep 1500"
        # The controller's D-pad (the terminal's Right) held the same way.
        echo "padbtn 0 RIGHT 1"
        echo "sleep 200"
        echo "padbtn 0 PLUS 1"
        echo "sleep 100"
        echo "padbtn 0 PLUS 0"
        echo "sleep 300"
        echo "padbtn 0 RIGHT 0"
        echo "sleep 300"
        echo "padbtn 0 B"
        echo "sleep 1500"
        echo "usbkey 0x42"          # F9: the end
    } >>"$T/xin"
else
    bad "Xorg and xev start" "$T/x.log"
fi
if wait_log XEV-DONE 240; then
    for k in "keysym 0xffc2, F5" "keysym 0xff50, Home" "keysym 0xff9c, KP_End" "keysym 0xffff, Delete" \
        "keysym 0x41, A"; do
        grep -q "xev: $k" "$T/x.log" && ok "the USB keyboard's key reaches X: $k" ||
            bad "the USB keyboard's key reaches X: $k" "$T/x.log"
    done
    for b in 1 4 5 7 8 9; do
        grep -q "xev: button $b\$" "$T/x.log" && ok "the USB mouse's button $b reaches X" ||
            bad "the USB mouse's button $b reaches X" "$T/x.log"
    done
    grep -q '^COUNT keysym 0x62, b press=1 release=1$' "$T/x.log" && ok "(control) b: one press, one release in X" ||
        bad "(control) b: one press, one release in X" "$T/x.log"
    grep -q '^COUNT keysym 0x61, a press=1 release=1$' "$T/x.log" &&
        ok "a key held across the + menu's opening goes up in X (one press, one release)" ||
        bad "a key held across the + menu's opening goes up in X" "$T/x.log"
    grep -q '^COUNT keysym 0xff53, Right press=1 release=1$' "$T/x.log" &&
        ok "the D-pad held across the + menu's opening goes up in X" ||
        bad "the D-pad held across the + menu's opening goes up in X" "$T/x.log"
else
    bad "xev saw the USB keyboard and mouse" "$T/x.log"
fi
if [ "$HAVE_XINPUT" = 1 ]; then
    grep -q "xinput: keyboard" "$T/x.log" && grep -q "xinput: mouse" "$T/x.log" &&
        ok "xinput lists X's keyboard and mouse" || bad "xinput lists X's keyboard and mouse" "$T/x.log"
else
    echo "skip  xinput lists X's devices (this image has no xinput)"
fi
kill "$XPID" 2>/dev/null
wait "$XPID" 2>/dev/null

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
