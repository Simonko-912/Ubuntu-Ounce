#!/bin/sh
# Signals (loader/src/ksignal.c) and child-exit notification (waitid,
# pidfds: pidfd.c), on the PC:
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/signals-test.sh [image] [case ...]
#
# signals.c (no libc, a static PIE) is built with the NDK's clang into a
# temporary directory that the loader mounts at /mnt/sd (-d). Each case runs
# under plain qemu-aarch64 first (-cpu cortex-a76: no SVE, as the console's
# cores), where it can: Linux's own answers, which the loader must give
# too. `signals list-linux` names those; the others execve this program
# (plain qemu cannot), use Syscall User Dispatch (qemu would hand it to the
# PC's kernel), or meet a qemu bug. Then every case under the loader, each
# in a loader of its own, so that one that goes wrong cannot spoil the next.
# Then:
#   - asynchronous delivery (trap injection) off (AO_SIGNAL_INJECT=0, as
#     the console's default): a busy loop gets no handler, but the loader
#     must not fail either; and no code page is written at all, not even
#     for a handler's moved pc (qemu's strace and AO_SIGDEBUG count them);
#   - pid 1 and a trap or a blocked call (Syscall User Dispatch) with no
#     handler: it ends by its signal, as on Linux;
#   - the sigtimedwait cases again under a shell (not pid 1);
#   - a code page that cannot be mapped again (AO_TEST_CODE_LOST): its
#     program ends, nothing runs that code again, nothing hangs;
#   - the quit (AO_QUIT_AFTER, and AO_QUIT_FREEZE) while injections are in
#     flight;
#   - dbus-run-session (a full image): its dbus-daemon must end on its
#     SIGTERM, which left it running before handlers ran.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$HERE/signals.c
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
[ $# -gt 0 ] && shift
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
T=$(mktemp -d "${TMPDIR:-/tmp}/signals.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
pass=0
fail=0

ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | head -20; done
}

NDK_BIN=$T/ndk-bin . "$ROOT/tools/ndk-env.sh"
# 64 KiB segments, as the distribution's programs have: image.c puts its
# stubs (and its injection slots) in the unmapped gap after the code.
if ! $NDK_CC -O2 -Wall -Wno-empty-body -Wno-unused-function -Wno-unused-variable -ffreestanding -fno-builtin \
    -fno-stack-protector -mno-outline-atomics -fPIE -nostdlib -static-pie -Wl,--no-dynamic-linker \
    -Wl,-z,noexecstack -Wl,-z,max-page-size=65536 -Wl,-z,separate-loadable-segments -o "$T/signals" "$SRC" \
    2>"$T/cc"; then
    bad "build signals" "$T/cc"
    exit 1
fi
chmod 755 "$T/signals"
mkdir -p "$T/run"

all=$(qemu-aarch64 -cpu cortex-a76 "$T/signals" list)
linux=$(qemu-aarch64 -cpu cortex-a76 "$T/signals" list-linux)
cases=${*:-$all}

# Linux's answers: one line for all of them, the failures by name.
lx_ok=0
for c in $cases; do
    case " $(echo $linux) " in *" $c "*) ;; *) continue ;; esac
    (cd "$T/run" && timeout 60 qemu-aarch64 -cpu cortex-a76 "$T/signals" "$c") >"$T/out" 2>&1
    if grep -q "^ok   $c\$" "$T/out"; then
        lx_ok=$((lx_ok + 1))
    else
        bad "$c under plain qemu-aarch64 (Linux)" "$T/out"
    fi
done
[ "$lx_ok" -gt 0 ] && ok "$lx_ok cases under plain qemu-aarch64 (Linux)"

# The loader: every case, each in a loader of its own, which must end by
# itself (no crash, no hang).
for c in $cases; do
    timeout 90 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/signals "$c" >"$T/out" 2>"$T/err"
    rc=$?
    if [ "$rc" = 0 ] && grep -q "^ok   $c\$" "$T/out"; then
        ok "$c under the loader"
    else
        [ "$rc" = 124 ] && echo "the loader did not finish (a hang)" >>"$T/out"
        [ "$rc" -ge 128 ] && echo "the loader ended with status $rc (a crash)" >>"$T/out"
        bad "$c under the loader (status $rc)" "$T/out" "$T/err"
    fi
done

# Asynchronous delivery off (the console's default until its probe): the
# busy loop's handler does not run (async fails, as it should), and nothing
# else goes wrong.
if [ -z "${*:-}" ]; then
    AO_SIGNAL_INJECT=0 timeout 90 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/signals async >"$T/out" 2>"$T/err"
    rc=$?
    if [ "$rc" = 1 ] && grep -q '^FAIL async' "$T/out"; then
        ok "AO_SIGNAL_INJECT=0: a busy loop takes no signal until its next call"
    else
        bad "AO_SIGNAL_INJECT=0 (status $rc)" "$T/out" "$T/err"
    fi
fi

# Asynchronous delivery off writes no code at all while a program runs, not
# even for a handler's return to a pc of its own (rt_sigreturn's slots,
# whose single-page remap the console's probe has to confirm first): the
# moved pc of pcmove-x16 runs, by a jump that loses x16 and x17 (the case
# says so), and no 4 KiB page of code is mapped again (qemu's strace: no
# 4096-byte PROT_EXEC mprotect; AO_SIGDEBUG: no "code written"). With it on
# the same case writes its slot, which both counts see.
if [ -z "${*:-}" ]; then
    for inj in 0 1; do
        AO_SIGNAL_INJECT=$inj AO_SIGDEBUG=1 timeout 90 qemu-aarch64 -strace "$BIN" -d "$T" "$IMG" /mnt/sd/signals \
            pcmove-x16 >"$T/out" 2>"$T/err"
        rc=$?
        remaps=$(grep -c 'mprotect(0x[0-9a-f]*,4096,PROT_EXEC|PROT_READ)' "$T/err")
        written=$(grep -c 'code written at' "$T/err")
        if [ "$inj" = 0 ] && [ "$rc" = 1 ] && grep -q '^FAIL pcmove-x16: x16 at the moved pc' "$T/out" &&
            [ "$remaps" = 0 ] && [ "$written" = 0 ]; then
            ok "AO_SIGNAL_INJECT=0: a handler's moved pc is a jump, and no code page is written"
        elif [ "$inj" = 1 ] && [ "$rc" = 0 ] && grep -q '^ok   pcmove-x16$' "$T/out" && [ "$remaps" -ge 1 ] &&
            [ "$written" -ge 1 ]; then
            ok "asynchronous delivery on: a handler's moved pc goes through a slot (x16 and x17 kept)"
        else
            echo "status $rc, $remaps single-page code remaps, $written code writes logged" >>"$T/out"
            grep -v 'code written' "$T/err" | grep '^\[\|ubuntu-ounce\]' | tail -5 >>"$T/out"
            bad "pcmove-x16 with AO_SIGNAL_INJECT=$inj" "$T/out"
        fi
    done
fi

# pid 1 and a trap, or a call Syscall User Dispatch blocks, with no handler:
# Linux's force_sig clears init's protection, and it ends by that signal as
# any process would, instead of going on past its trap (the code after a
# compiler's trap is no code). Linux's own answer for the two traps first.
if [ -z "${*:-}" ]; then
    for m in brk-exit:5 hlt-exit:4 sud-exit:31; do
        c=${m%%:*}
        sig=${m#*:}
        if [ "$c" != sud-exit ]; then   # (qemu hands the prctl to the PC's own kernel)
            # (in a shell of its own, which reports the signal into $T/out)
            (cd "$T/run" && sh -c 'timeout 60 qemu-aarch64 -cpu cortex-a76 "$1" "$2"; exit $?' sh "$T/signals" "$c") \
                >"$T/out" 2>&1
            rc=$?
            [ "$rc" = $((128 + sig)) ] || bad "$c under plain qemu-aarch64 (status $rc)" "$T/out"
        fi
        timeout 60 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/signals "$c" >"$T/out" 2>"$T/err"
        rc=$?
        if [ "$rc" = $((128 + sig)) ] && grep -q "pid 1 ended by signal $sig\$" "$T/err" && ! grep -q CONTINUED "$T/out"
        then
            ok "$c: pid 1 ends by its signal ($sig)"
        else
            bad "$c: pid 1 (status $rc)" "$T/out" "$T/err"
        fi
    done
fi

# The sigtimedwait cases (and one restart case) under a shell, not as pid
# 1: the fast paths that end or stop a whole process must leave a signal
# that a thread waits for to sigtimedwait there too.
if [ -z "${*:-}" ]; then
    list="sigwait-term sigwait-term-tgkill sigwait-tstp sigwait-winch sigwait-chld restart-pending"
    timeout 120 qemu-aarch64 "$BIN" -d "$T" "$IMG" /usr/bin/bash -c \
        "for c in $list; do /mnt/sd/signals \$c; echo \"[\$c: status \$?]\"; done" >"$T/out" 2>"$T/err"
    n=$(grep -c '^ok   ' "$T/out")
    if [ "$n" = 6 ]; then
        ok "the sigtimedwait cases under a shell (not pid 1)"
    else
        bad "the sigtimedwait cases under a shell ($n of 6)" "$T/out" "$T/err"
    fi
fi

# A code page that could not be mapped again (AO_TEST_CODE_LOST: the PC's
# stand-in for a refusal the console might give, once its writes are on):
# the program running that memory ends (SIGKILL), none of its threads runs
# that code again (no crash), and nothing hangs. Through an injection
# (async) and through rt_sigreturn's slot (pcmove-x16).
if [ -z "${*:-}" ]; then
    for c in async pcmove-x16; do
        AO_TEST_CODE_LOST=1 timeout 90 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/signals "$c" >"$T/out" 2>"$T/err"
        rc=$?
        if [ "$rc" = 137 ] && grep -q 'is lost' "$T/err" && grep -q 'pid 1 ended by signal 9$' "$T/err"; then
            ok "a lost code page ($c): its program ends, nothing runs that code again"
        else
            bad "a lost code page ($c; status $rc)" "$T/out" "$T/err"
        fi
    done
fi

# The quit while injections are in flight (signals storm: three threads
# spin with a handler and keep getting signals). SIGKILL (AO_QUIT_AFTER)
# must end everything; the last resort (AO_QUIT_FREEZE) must end without a
# crash or a hang, the threads in their own code left running (the PC
# cannot pause them, the console does).
if [ -z "${*:-}" ]; then
    AO_QUIT_AFTER=3 timeout 90 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/signals storm >"$T/out" 2>"$T/err"
    rc=$?
    if [ "$rc" = 0 ] && grep -q '^storm: running' "$T/out" && grep -q 'quit: 0 program(s) left' "$T/err"; then
        ok "the quit (SIGKILL) while injections are in flight"
    else
        bad "the quit (SIGKILL) while injections are in flight (status $rc)" "$T/out" "$T/err"
    fi
    AO_QUIT_AFTER=3 AO_QUIT_FREEZE=1 timeout 90 qemu-aarch64 "$BIN" -d "$T" "$IMG" /mnt/sd/signals storm \
        >"$T/out" 2>"$T/err"
    rc=$?
    if { [ "$rc" = 0 ] || [ "$rc" = 4 ]; } && grep -q 'freeze: [0-9]* thread(s) left' "$T/err"; then
        ok "the quit's freeze (k_frozen) while injections are in flight"
    else
        bad "the quit's freeze (k_frozen) while injections are in flight (status $rc)" "$T/out" "$T/err"
    fi
fi

# dbus-run-session: the bus it starts must end on its SIGTERM.
FULL=build/rootfs-m2.lximg
if [ -z "${*:-}" ] && [ -f "$FULL" ]; then
    timeout 120 qemu-aarch64 "$BIN" "$FULL" /usr/bin/bash -c \
        'dbus-run-session -- sh -c "echo inside"; sleep 1; ps -e -o comm= | grep -c dbus-daemon' >"$T/out" 2>"$T/err"
    if grep -q '^inside$' "$T/out" && [ "$(tail -1 "$T/out")" = 0 ]; then
        ok "dbus-run-session: the bus ends on its SIGTERM"
    else
        bad "dbus-run-session" "$T/out" "$T/err"
    fi
fi

echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
