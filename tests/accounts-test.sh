#!/bin/sh
# User accounts on the PC: useradd, chpasswd, su, sudo and login from Arch
# Linux ARM's packages, and Linux's permission checks, under the loader
# (qemu-aarch64). Each case starts the loader afresh (changes live in
# memory), makes the users (alice in wheel, password "secret"; bob not in
# wheel, password "hunter2") as root, then runs a shell command as root and
# compares what it prints.
#
#   tools/build-rootfs.sh rootfs/packages-accounts.txt build/rootfs-accounts.lximg
#   AO_BIN=build/host-NAME/arch-ounce-host tests/accounts-test.sh [image]
#
# A case also fails when the loader itself ends with a signal (a crash) or
# does not end within 120 seconds (a hang).
set -u
cd "$(dirname "$0")/.."
IMG=${1:-build/rootfs-accounts.lximg}
BIN=${AO_BIN:-build/host/arch-ounce-host}
TMP=build/accounts-test.$$
mkdir -p "$TMP"
pass=0
fail=0

SETUP='useradd -m -G wheel alice && useradd -m bob && echo alice:secret | chpasswd && echo bob:hunter2 | chpasswd'

report() {
    name=$1
    want=$2
    got=$3
    rc=$4
    if [ "$got" = "$want" ] && [ "$rc" -lt 128 ] && [ "$rc" != 124 ]; then
        pass=$((pass + 1))
        printf 'ok    %s\n' "$name"
    else
        fail=$((fail + 1))
        printf 'FAIL  %s\n      wanted: %s\n      got:    %s\n' "$name" "$want" "$got"
        [ "$rc" = 124 ] && printf '      the loader did not finish (a hang)\n'
        [ "$rc" -ge 128 ] && printf '      the loader ended with status %s (a crash)\n' "$rc"
        grep -v 'is not implemented' "$TMP/err" | sed 's/^/      stderr: /' | head -8
    fi
}

# check NAME WANTED COMMAND: COMMAND runs as root after SETUP; its output,
# newlines turned into spaces and the last one dropped, must be WANTED, and
# the loader must end normally (a crash shows as 128 + the signal). Lines
# that syslog() writes to /dev/console (no syslog daemon runs; unix_chkpwd
# logs a failed password check there) are left out.
check() {
    name=$1
    want=$2
    shift 2
    timeout 120 qemu-aarch64 "$BIN" "$IMG" /usr/bin/bash -c "$SETUP >/dev/null 2>&1 || echo setup-failed; $*" \
        >"$TMP/out" 2>"$TMP/err"
    rc=$?
    got=$(grep -v '^unix_chkpwd\[[0-9]*\]: ' "$TMP/out" | tr '\n' ' ' | sed 's/ $//')
    report "$name" "$want" "$got" "$rc"
}

# ---- creating accounts -------------------------------------------------------
check "useradd -m -G wheel" "alice:x:1000:1000::/home/alice:/usr/bin/bash wheel:x:997:alice alice:alice 700" \
    'getent passwd alice; getent group wheel; stat -c "%U:%G %a" /home/alice'
check "skeleton files belong to alice" "alice:alice alice:alice alice:alice" \
    'stat -c %U:%G /home/alice/.bashrc /home/alice/.bash_profile /home/alice/.bash_logout'
check "chpasswd sets a yescrypt hash" '$y$' 'grep ^alice: /etc/shadow | cut -d: -f2 | cut -c1-3'
check "useradd by alice is refused" "useradd: Permission denied. useradd: cannot lock /etc/passwd; try again later." \
    'su alice -c "useradd eve" 2>&1'

# ---- su ------------------------------------------------------------------------
check "su alice: id" "uid=1000(alice) gid=1000(alice) groups=1000(alice),997(wheel)" 'su alice -c id'
check "su alice: whoami, HOME" "alice /home/alice" 'su alice -c "whoami; echo \$HOME"'
check "su alice: the brief's command" \
    "uid=1000(alice) gid=1000(alice) groups=1000(alice),997(wheel) alice -rw-r--r-- alice alice touch: cannot touch '/root/nope': Permission denied su=1" \
    'su alice -c "id; whoami; touch ~/x; ls -l ~/x | cut -d\" \" -f1,3,4; touch /root/nope" 2>&1; echo su=$?'
check "a file alice makes is hers" "alice:alice 644" 'su alice -c "echo hi > /tmp/f"; stat -c "%U:%G %a" /tmp/f'
check "su - bob with his password" "/home/bob bob" 'su alice -c "echo hunter2 | su - bob -c \"pwd; id -un\"" 2>/dev/null'
check "su with a wrong password" "su: Authentication failure" \
    'su alice -c "echo nope | su bob -c true" 2>&1 | grep -o "su: Authentication failure"'
check "/proc/self/status ids" "Uid: 1000 1000 1000 1000 Gid: 1000 1000 1000 1000 Groups: 997 1000 CapEff: 0000000000000000" \
    'su alice -c "grep -E \"^(Uid|Gid|Groups|CapEff)\" /proc/self/status" | tr -s "\t " "  " | sed "s/ $//"'

# ---- sudo ----------------------------------------------------------------------
check "sudo -S -u root id (alice, wheel)" "uid=0(root) gid=0(root) groups=0(root)" \
    'su alice -c "echo secret | sudo -S -u root id" 2>/dev/null'
check "sudo -u bob" "bob" 'su alice -c "echo secret | sudo -S -p \"\" -u bob id -un" 2>/dev/null'
check "sudo with a wrong password" "sudo: 1 incorrect password attempt" \
    'su alice -c "echo wrong | sudo -S -p \"\" true" 2>&1 | grep "incorrect password"'
check "sudo for bob (not in wheel)" "bob is not in the sudoers file." \
    'su bob -c "echo hunter2 | sudo -S -p \"\" true" 2>&1 | grep -o "bob is not in the sudoers file."'

# ---- permission checks -----------------------------------------------------------
check "alice cannot read /etc/shadow" "cat: /etc/shadow: Permission denied" 'su alice -c "cat /etc/shadow" 2>&1'
check "alice cannot list /root" "ls: cannot open directory '/root': Permission denied" 'su alice -c "ls /root" 2>&1'
check "alice cannot write /etc/passwd" "bash: line 1: /etc/passwd: Permission denied" \
    'su alice -c "echo x >> /etc/passwd" 2>&1'
check "alice cannot remove /etc/hostname" "rm: cannot remove '/etc/hostname': Permission denied" \
    'su alice -c "rm -f /etc/hostname" 2>&1'
check "rename needs write on the directory" "mv: cannot move '/etc/hostname' to '/tmp/hostname': Permission denied" \
    'su alice -c "mv /etc/hostname /tmp/" 2>&1'
check "sticky /tmp: root's file stays" "rm: cannot remove '/tmp/r': Operation not permitted" \
    'echo r > /tmp/r; su alice -c "rm -f /tmp/r" 2>&1'
check "sticky /tmp: own file goes" "gone" 'su alice -c "touch /tmp/a && rm /tmp/a && echo gone"'
check "search permission on directories" "ls: cannot access '/home/alice/d/f': Permission denied" \
    'su alice -c "mkdir ~/d && touch ~/d/f && chmod 600 ~/d && ls ~/d/f" 2>&1'
check "execute permission" "bash: line 1: /home/alice/t: Permission denied" \
    'su alice -c "cp /usr/bin/true ~/t; chmod 644 ~/t; ~/t" 2>&1'
check "root too needs an x bit" "126" 'cp /usr/bin/true /tmp/t; chmod 644 /tmp/t; /tmp/t 2>/dev/null; echo $?'
check "chmod only by the owner" "chmod: changing permissions of '/etc/hostname': Operation not permitted" \
    'su alice -c "chmod 666 /etc/hostname" 2>&1'
check "chown only by root" "chown: changing ownership of '/tmp/a': Operation not permitted" \
    'su alice -c "touch /tmp/a; chown bob /tmp/a" 2>&1'
check "chgrp to one of her groups" "alice:wheel" 'su alice -c "touch /tmp/a; chgrp wheel /tmp/a; stat -c %U:%G /tmp/a"'
check "chgrp to another group" "chgrp: changing group of '/tmp/a': Operation not permitted" \
    'su alice -c "touch /tmp/a; chgrp root /tmp/a" 2>&1'
check "chmod g+s outside her groups drops it" "755" \
    'touch /home/alice/g; chown alice:root /home/alice/g; su alice -c "chmod 2755 ~/g; stat -c %a ~/g"'
check "chown drops setuid (even root's)" "755" 'touch /tmp/s; chmod 4755 /tmp/s; chown alice /tmp/s; stat -c %a /tmp/s'
check "a write drops setuid" "766" \
    'touch /tmp/w; chown alice /tmp/w; chmod 4766 /tmp/w; su alice -c "echo x >> /tmp/w"; stat -c %a /tmp/w'
check "explicit times: owner only" "touch: setting times of '/etc/hostname': Operation not permitted" \
    'su alice -c "touch -c -d 2020-01-01 /etc/hostname" 2>&1'
check "times now: needs write" "touch: setting times of '/etc/hostname': Permission denied" \
    'su alice -c "touch -c /etc/hostname" 2>&1'
check "explicit times on her file" "2020-01-01" 'su alice -c "touch -d 2020-01-01 ~/o; stat -c %y ~/o | cut -c1-10"'
check "setgid directory" "wheel wheel:drwxr-sr-x" \
    'mkdir /srv/team; chgrp wheel /srv/team; chmod 2775 /srv/team; su alice -c "touch /srv/team/f; mkdir /srv/team/d"; stat -c %G /srv/team/f; stat -c %G:%A /srv/team/d'
check "kill another user's process" "Operation not permitted" 'su alice -c "kill -0 1" 2>&1 | grep -o "Operation not permitted"'

# ---- execve: setuid and setgid ------------------------------------------------------
check "setuid program: euid of its owner" "uid=1000(alice) gid=1000(alice) euid=1001(bob) groups=1000(alice),997(wheel)" \
    'cp /usr/bin/id /tmp/myid; chown bob /tmp/myid; chmod 4755 /tmp/myid; su alice -c /tmp/myid'
check "setgid program: egid of its group" "egid=997(wheel)" \
    'cp /usr/bin/id /tmp/gid; chgrp wheel /tmp/gid; chmod 2755 /tmp/gid; su bob -c /tmp/gid | grep -o "egid=[0-9]*([a-z]*)"'
check "AT_SECURE: LD_PRELOAD ignored only for setuid" "0 1" \
    'cp /usr/bin/id /tmp/myid; chown bob /tmp/myid; chmod 4755 /tmp/myid; su alice -c "echo \$(LD_PRELOAD=/nonexistent.so /tmp/myid 2>&1 >/dev/null | wc -l) \$(LD_PRELOAD=/nonexistent.so /usr/bin/id 2>&1 >/dev/null | wc -l)"'
check "faccessat: real ids unless AT_EACCESS" "eu=0 ru=1000 test-r=yes 0" \
    'cp /usr/bin/bash /tmp/sbash; chmod 4755 /tmp/sbash; su alice -c "/tmp/sbash -p -c \"echo eu=\\\$(id -u) ru=\\\$(id -ru); [ -r /etc/shadow ] && echo test-r=yes; find /etc/shadow -readable | wc -l\""'

# ---- login, on a pseudo-terminal ------------------------------------------------------
if command -v python3 >/dev/null 2>&1; then
    BIN="$BIN" IMG="$IMG" SETUP="$SETUP" timeout 120 python3 -I - >"$TMP/out" 2>"$TMP/err" <<'EOF'
import os, pty, re, select, sys, time
cmd = ["qemu-aarch64", os.environ["BIN"], os.environ["IMG"], "/usr/bin/bash", "-c",
       os.environ["SETUP"] + " >/dev/null 2>&1; login alice; echo login-status=$?"]
# Wait for each prompt, then answer it.
script = [(b"Password:", b"secret\r"), (b"$ ", b"echo who=$(id -un) home=$PWD; exit\r")]
pid, fd = pty.fork()
if pid == 0:
    os.execvp(cmd[0], cmd)
out, step, end, eof = b"", 0, time.time() + 100, False
while time.time() < end and not eof:
    if select.select([fd], [], [], 0.2)[0]:
        try:
            d = os.read(fd, 4096)
        except OSError:
            d = b""
        eof = not d
        out += d
    if step < len(script) and script[step][0] in out:
        time.sleep(0.2)
        os.write(fd, script[step][1])
        step += 1
if not eof:
    os.kill(pid, 9)   # a hang: report it as timeout(1) does
_, status = os.waitpid(pid, 0)
if not eof:
    status = 124 << 8
text = out.decode(errors="replace")
# The terminal echoes what was typed ("who=$(id"): only values count.
words = re.findall(r"(?:who|home|login-status)=[A-Za-z0-9_/]+", text)
print(" ".join(dict.fromkeys(words)))
sys.exit(os.WEXITSTATUS(status) if os.WIFEXITED(status) else 128 + os.WTERMSIG(status))
EOF
    rc=$?
    report "login alice (password on a terminal)" "who=alice home=/home/alice login-status=0" \
        "$(tr '\n' ' ' <"$TMP/out" | sed 's/ $//')" "$rc"
else
    printf 'skip  login (no python3 for the pseudo-terminal)\n'
fi

echo "== $pass passed, $fail failed"
rm -rf "$TMP"
[ "$fail" = 0 ]
