#!/bin/sh
# A Go program under the loader, on the PC: the Go runtime's signals and
# child processes (tests/gosig/main.go), as Go programs from the
# distribution meet them:
#
#   AO_BIN=build/host-NAME/ubuntu-ounce-host tests/go-signals-test.sh [image]
#
# The Go toolchain is Ubuntu's own (the go package in the package
# cache, ~/.cache/ubuntu-ounce/pkg; tools/apt_fetch.py fetches it), run
# under plain qemu-aarch64: the PC has no binfmt_misc entry for aarch64
# programs, so `go build -toolexec` runs each of its tools under qemu too.
# The program is a PIE (-buildmode=pie, as Ubuntu builds Go programs). Each
# case runs under plain qemu-aarch64 first (Linux's answers; glibc's ld.so
# from the package cache), then under the loader:
#   - notify, child, pipe: os/signal (a process-directed and a
#     thread-directed signal), os/exec (Go's pidfds: pidfd_open, CLONE_PIDFD,
#     waitid(P_PIDFD), pidfd_send_signal; SIGCHLD), SIGPIPE;
#   - preempt: goroutines that spin with no call are preempted with SIGURG,
#     whose handler moves the pc (asyncPreempt) before rt_sigreturn: trap
#     injection and a resume at a moved pc;
#   - coop: the same with calls in the loops, also with
#     GODEBUG=asyncpreemptoff=1 and AO_SIGNAL_INJECT=0, the console's
#     default (no SIGURG preemption needed);
#   - storm: os/exec children eight at a time, a SIGCHLD storm on threads
#     in futex and waitid: SA_RESTART calls made again while a second
#     signal comes first (also with AO_SIGNAL_INJECT=0: that is
#     synchronous delivery).
# Without the go package in the cache, it says so and passes.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${AO_ROOT:-$HERE/..}
[ -f "$ROOT/build/rootfs-m1.lximg" ] || ROOT=/home/desktop/Documents/ubuntu-ounce
cd "$ROOT"
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/ubuntu-ounce-host}
PKG=${AO_PKG_CACHE:-$HOME/.cache/ubuntu-ounce/pkg}
pass=0
fail=0
ok() { pass=$((pass + 1)); printf 'ok    %s\n' "$1"; }
bad() {
    fail=$((fail + 1))
    printf 'FAIL  %s\n' "$1"
    shift
    for f in "$@"; do sed 's/^/      /' "$f" | grep -v 'is not implemented' | tail -20; done
}

GO_PKG=$(ls "$PKG"/golang-[0-9]*-go_*.deb "$PKG"/golang-go_*.deb 2>/dev/null | sort -V | tail -1)
LIBC_PKG=$(ls "$PKG"/libc6_*.deb 2>/dev/null | sort -V | tail -1)
if [ -z "$GO_PKG" ] || [ -z "$LIBC_PKG" ]; then
    echo "skip  no golang-go or libc6 package in $PKG (python3 -I tools/apt_fetch.py fetches them)"
    echo "== 0 passed, 0 failed"
    exit 0
fi
T=$(mktemp -d "${TMPDIR:-/tmp}/go-signals.XXXXXX") || exit 1
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/go" "$T/sysroot/lib" "$T/sd" "$T/src"
bsdtar -xOf "$GO_PKG" data.tar.zst | zstd -dc | tar -xf - -C "$T/go" --wildcards './usr/lib/go-*' 2>/dev/null
GOROOT_DIR=$(ls -d "$T"/go/usr/lib/go-* | sort -V | tail -1)
bsdtar -xOf "$LIBC_PKG" data.tar.zst | zstd -dc | tar -xf - -C "$T/sysroot" \
    ./usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1 ./usr/lib/aarch64-linux-gnu/libc.so.6 \
    ./etc/ld.so.conf.d 2>/dev/null
ln -sfn usr/lib/aarch64-linux-gnu "$T/sysroot/lib"   # (ld.so's own path: /lib/ld-linux-aarch64.so.1)
cp "$HERE/gosig/main.go" "$HERE/gosig/go.mod" "$T/src/"
cat >"$T/qtool" <<'TOOL'
#!/bin/sh
tool=$1
shift
exec qemu-aarch64 "$tool" "$@"
TOOL
chmod 755 "$T/qtool"
if ! (cd "$T/src" && GOROOT="$GOROOT_DIR" HOME="$T" GOCACHE="$T/cache" GOPATH="$T/gopath" CGO_ENABLED=0 \
    GOTOOLCHAIN=local GOTELEMETRY=off GOFLAGS=-buildvcs=false timeout 900 qemu-aarch64 "$GOROOT_DIR/bin/go" \
    build -toolexec "$T/qtool" -buildmode=pie -o "$T/sd/gosig" .) >"$T/build.log" 2>&1; then
    bad "build gosig (go build under qemu-aarch64)" "$T/build.log"
    echo "== $pass passed, $fail failed"
    exit 1
fi

# Linux's answers.
for c in notify child pipe coop preempt storm; do
    if (cd "$T" && timeout 120 qemu-aarch64 -L "$T/sysroot" -cpu cortex-a76 "$T/sd/gosig" "$c") >"$T/out" 2>&1 &&
        ! grep -q '^FAIL' "$T/out" && grep -q '^ok' "$T/out"; then
        ok "$c under plain qemu-aarch64 (Linux)"
    else
        bad "$c under plain qemu-aarch64 (Linux)" "$T/out"
    fi
done

# The loader, a loader of its own for each.
run() {   # run NAME ENV...: gosig NAME under the loader, with ENV set
    c=$1
    shift
    env "$@" timeout 120 qemu-aarch64 "$BIN" -d "$T/sd" "$IMG" /mnt/sd/gosig "$c" </dev/null >"$T/out" 2>"$T/err"
}
for c in notify child pipe coop preempt storm; do
    run "$c"
    rc=$?
    if [ "$rc" = 0 ] && ! grep -q '^FAIL' "$T/out" && grep -q '^ok' "$T/out"; then
        ok "$c under the loader"
    else
        [ "$rc" = 124 ] && echo "the loader did not finish (a hang)" >>"$T/out"
        bad "$c under the loader (status $rc)" "$T/out" "$T/err"
    fi
done
run coop GODEBUG=asyncpreemptoff=1 AO_SIGNAL_INJECT=0
rc=$?
if [ "$rc" = 0 ] && grep -q '^ok   coop' "$T/out"; then
    ok "coop with GODEBUG=asyncpreemptoff=1 and AO_SIGNAL_INJECT=0 (the console's default)"
else
    bad "coop with GODEBUG=asyncpreemptoff=1 and AO_SIGNAL_INJECT=0 (status $rc)" "$T/out" "$T/err"
fi
run storm AO_SIGNAL_INJECT=0
rc=$?
if [ "$rc" = 0 ] && grep -q '^ok   storm' "$T/out"; then
    ok "storm with AO_SIGNAL_INJECT=0"
else
    bad "storm with AO_SIGNAL_INJECT=0 (status $rc)" "$T/out" "$T/err"
fi
echo "== $pass passed, $fail failed"
[ "$fail" = 0 ]
