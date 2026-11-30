#!/bin/sh
# Milestone 1's smoke test on the PC: Arch Linux ARM's bash and tools under
# the loader (qemu-aarch64 runs it). Each case is a shell command and the
# output it must print.
#
#   tests/m1-smoke.sh [image]     (default build/rootfs-m1.lximg)
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-m1.lximg}
BIN=${AO_BIN:-build/host/arch-ounce-host}
RUN="qemu-aarch64 $BIN $IMG"
pass=0
fail=0

check() {
    name=$1
    want=$2
    shift 2
    got=$(timeout 120 $RUN /usr/bin/bash -c "$*" 2>/tmp/ao-smoke-err.$$)
    if [ "$got" = "$want" ]; then
        pass=$((pass + 1))
        printf 'ok    %s\n' "$name"
    else
        fail=$((fail + 1))
        printf 'FAIL  %s\n      wanted: %s\n      got:    %s\n' "$name" "$want" "$got"
        sed 's/^/      stderr: /' /tmp/ao-smoke-err.$$ | head -8
    fi
}

check "echo" "hi" 'echo hi'
check "command substitution" "aarch64" 'echo $(uname -m)'
check "pipe" "3" 'printf "a\nb\nc\n" | wc -l'
check "pipeline of three" "B" 'echo b | tr a-z A-Z | cat'
check "exit status" "7" 'bash -c "exit 7"; echo $?'
check "os-release" 'NAME="Arch Linux ARM"' 'grep ^NAME= /etc/os-release'
check "redirection to a file" "hello" 'echo hello > /tmp/x && cat /tmp/x'
check "append and wc" "2" 'echo a > /tmp/y; echo b >> /tmp/y; wc -l < /tmp/y'
check "here-document" "line one" 'cat <<EOF
line one
EOF'
check "subshell" "in sub" '(echo in sub)'
check "subshell keeps parent" "outer" 'v=outer; (v=inner); echo $v'
check "variable in fork child undone" "parent" 'x=parent; y=$(x=child; echo $x); echo $x'
check "while read" "1-2-3-" 'printf "1\n2\n3\n" | while read n; do printf "%s-" $n; done; echo'
check "sort and uniq" "a b c" 'printf "c\na\nb\na\n" | sort -u | tr "\n" " " | sed "s/ $//"'
check "sed" "hello world" 'echo hello there | sed s/there/world/'
check "awk" "6" 'echo "1 2 3" | awk "{print \$1+\$2+\$3}"'
check "grep -c" "1" 'grep -c root /etc/passwd'
check "find" "/etc/hostname" 'find /etc -maxdepth 1 -name hostname'
check "mkdir, mv, rm" "gone" 'mkdir -p /tmp/d/e && touch /tmp/d/e/f && mv /tmp/d /tmp/g && rm -r /tmp/g && [ ! -e /tmp/g ] && echo gone'
check "symlink" "target" 'echo target > /tmp/t; ln -s /tmp/t /tmp/l; cat /tmp/l'
check "stat" "regular file" 'stat -c %F /etc/hostname'
check "ls of /usr/lib" "yes" 'ls /usr/lib | grep -q "^libc.so.6$" && echo yes'
check "tar and gzip" "data" 'cd /tmp && echo data > f && tar czf a.tgz f && rm f && tar xzf a.tgz && cat f'
check "xz" "compressed" 'echo compressed | xz | xz -d'
check "file" "ELF" 'file -b /usr/bin/ls | cut -c1-3'
check "readlink /proc/self/exe" "/usr/bin/readlink" 'readlink /proc/self/exe'
check "cwd" "/tmp" 'cd /tmp && pwd -P'
check "background and wait" "done" 'sleep 0.1 & wait; echo done'
check "seq and arithmetic" "5050" 'echo $(( $(seq -s + 100) ))'
check "date" "yes" 'date +%Y | grep -q "^20" && echo yes'
check "ps" "yes" 'ps -e >/dev/null 2>&1; echo yes'
check "getent passwd" "root" 'getent passwd root | cut -d: -f1'
check "trap on exit" "bye" 'trap "echo bye" EXIT; true'
check "test -x" "x" '[ -x /usr/bin/bash ] && echo x'
check "diff" "same" 'echo a > /tmp/1; echo a > /tmp/2; diff /tmp/1 /tmp/2 && echo same'
check "which" "/usr/bin/sed" 'which sed'
check "nproc" "6" 'nproc'
# xz's threaded decoder parks worker threads in futex; when xz exits, they
# must end, not go back to its unmapped code (the console's crash after
# "tar -xJf": the game closed). The sleep keeps the loader up while the
# parked workers wake (within 200 ms).
check "xz threads" "same" 'head -c 3000000 /dev/urandom > /tmp/r; xz -T4 --block-size=262144 -k /tmp/r && xz -dc -T4 /tmp/r.xz | cmp - /tmp/r && sleep 1 && echo same'
check "xz threads, tar -J" "same" 'mkdir -p /tmp/t/d; head -c 2000000 /dev/urandom > /tmp/t/d/f; tar -C /tmp/t -cf - d | xz -T4 --block-size=131072 > /tmp/t.txz && mkdir /tmp/x && tar -xJf /tmp/t.txz -C /tmp/x && cmp /tmp/x/d/f /tmp/t/d/f && sleep 1 && echo same'

echo "== $pass passed, $fail failed"
rm -f /tmp/ao-smoke-err.$$
[ "$fail" = 0 ]
