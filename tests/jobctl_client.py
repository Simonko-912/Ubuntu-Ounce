#!/usr/bin/env python3
"""Job control through the loader's TCP terminal, as a telnet user has it
(tests/jobctl-test.sh starts the loader with bash -l on PORT):

    python3 -I tests/jobctl_client.py PORT [DISPLAY_INPUT]

DISPLAY_INPUT: the loader's AO_DISPLAY_INPUT FIFO (display_host.c), through
which a step types Ctrl-Z on the screen's terminal (VT 1, localterm.c) as
the console's controller does: the same line discipline as the TCP end.

Each step types into bash and looks for what Linux's bash prints. Prints
"ok NAME" or "FAIL NAME" for each, then the whole session when one failed;
the exit status is the number of failures."""
import os
import socket
import sys
import time

port = int(sys.argv[1])
for _ in range(300):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=2)
        break
    except OSError:
        time.sleep(0.2)
else:
    sys.exit("no connection to port %d" % port)
s.settimeout(0.2)
out = b""


def read_for(sec):
    global out
    end = time.time() + sec
    while time.time() < end:
        try:
            d = s.recv(4096)
            if not d:
                return
            out += d
        except socket.timeout:
            pass


def wait_for(marker, sec):
    """Reads until marker shows up after the mark, or sec pass."""
    global out
    end = time.time() + sec
    while time.time() < end:
        if marker.encode() in out[mark:]:
            return True
        read_for(0.2)
    return marker.encode() in out[mark:]


def send(data, wait):
    s.sendall(data if isinstance(data, bytes) else data.encode())
    read_for(wait)


failed = []
mark = 0


def step(name, *markers, sec=8):
    """Every marker must show up, in order, in what came since the step began."""
    global mark
    ok = True
    for m in markers:
        if not wait_for(m, sec):
            ok = False
            break
    print(("ok    " if ok else "FAIL  ") + name, flush=True)
    if not ok:
        failed.append(name)
    mark = len(out)


read_for(4)
send("echo START-$((6*7))\r", 1)
step("bash is up", "START-42", sec=30)

send("sleep 30\r", 1)
send(b"\x1a", 1)                                  # Ctrl-Z: SIGTSTP to the foreground job
send("jobs; echo J1-$?\r", 1)
step("Ctrl-Z stops a foreground job", "Stopped", "J1-0")

send("bg; sleep 1; jobs; echo J$((1+1))\r", 2)
step("bg: it runs again in the background", "Running", "J2")

send("fg\r", 1)
send(b"\x03", 1)                                  # Ctrl-C to it, back in the foreground
send("echo FG-INT-$?\r", 1)
step("fg, then Ctrl-C ends it (130)", "FG-INT-130")

if len(sys.argv) > 2:
    vt = os.open(sys.argv[2], os.O_RDWR)          # (read-write: the open never waits)
    send("sleep 30\r", 1)
    os.write(vt, b"key KEY_LEFTCTRL 1\ntext z\nkey KEY_LEFTCTRL 0\n")   # Ctrl-Z on the screen's VT 1
    read_for(2)
    send("jobs; echo VJ-$((4+4))\r", 1)
    step("Ctrl-Z typed on the screen's terminal (VT 1) stops the job", "Stopped", "VJ-8")
    send("kill %1; sleep 1; jobs; echo VK-$((4+5))\r", 2)
    step("that job, killed (kill %1)", "Terminated", "VK-9")
    os.close(vt)

send("cat\r", 1)
send(b"\x1a", 1)                                  # Ctrl-Z to cat, which waits in read()
send("kill %1; sleep 1; jobs; echo KILLED-$((1+1))\r", 2)
step("a stopped cat, killed (kill %1)", "Stopped", "Terminated", "KILLED-2")

send("(while :; do :; done)\r", 2)                # a subshell that makes no system call
send(b"\x03", 2)                                  # SIGINT reaches it asynchronously
send("echo LOOP-INT-$?\r", 1)
step("Ctrl-C ends a busy loop that makes no call (130)", "LOOP-INT-130")

send("timeout 1 sleep 5; echo TIMEOUT-$?\r", 3)
step("timeout 1 sleep 5 (timer_create, sigsuspend): 124", "TIMEOUT-124")

send("timeout -s INT 1 bash -c 'trap \"echo got-$((2*2))I; exit 3\" INT; while :; do :; done'; echo TRAP-$?\r", 3)
step("a bash trap on INT in a busy loop runs", "got-4I", "TRAP-124")

send("cat &\r", 1)                                # a background reader of the terminal
send("sleep 1; jobs; echo J$((1+2))\r", 2)
step("a background cat stops on SIGTTIN", "Stopped", "J3")
send("fg\r", 1)
send("typed-for-cat\r", 1)
send(b"\x04", 1)                                  # end of file to cat, in the foreground again
send("echo AFTER-$?\r", 1)
step("fg: cat reads what is typed, then ends (0)", "typed-for-cat", "AFTER-0")

# (A program of its own: a fork child, such as a subshell running its
# builtin echo, runs on its parent's thread until its execve here, and
# cannot stop before; its write is made, as the next step checks.)
send("stty tostop; /usr/bin/printf 'out-of-%s\\n' bg & sleep 1; jobs; echo J$((2+2))\r", 2)
step("with TOSTOP, a background writer stops on SIGTTOU", "Stopped", "J4")
send("stty -tostop; fg\r", 2)
step("fg: its output comes", "out-of-bg")

send("stty tostop; (sleep 0.3; echo sub-$((2+3))) & sleep 1; stty -tostop; echo J$((2+3))\r", 3)
step("with TOSTOP, a background subshell's own write is made (no stop before execve)", "sub-5", "J5")

send("bash -c 'trap \"echo got-$((6*7))W\" WINCH; stty cols 101; stty cols 120; sleep 0.3'\r", 2)
step("a new size (TIOCSWINSZ) sends SIGWINCH to the foreground group", "got-42W")

send(b"\x03", 1)                                  # Ctrl-C at the idle prompt
send("echo C$((0+1))\r", 1)
send("partial", 0.5)
send(b"\x03", 1)                                  # on a partial line: dropped, a fresh prompt
send("echo C$((1+1))\r", 1)
step("Ctrl-C at the prompt and on a partial line gives a fresh prompt", "C1", "C2")

send("command -v lua5.4 >/dev/null && echo HAS-$((1))LUA || echo NO-LUA\r", 1)
if wait_for("HAS-1LUA", 2):
    mark = len(out)
    send("lua5.4 -e 'local n=0 while true do n=n+1 end'\r", 2)
    send(b"\x03", 2)                              # lua.c's handler sets a hook from inside the loop
    send("echo LUA-$?\r", 1)
    step("lua5.4's busy loop: Ctrl-C (its handler, then a hook)", "interrupted!", "LUA-1")
mark = len(out)

# A pty (script(1): its child takes the pty as its controlling terminal,
# script's own loop waits with signalfd): Ctrl-Z, jobs and kill %1 in the
# interactive bash there, then a new size there sends SIGWINCH.
send("script -qc 'bash --norc --noprofile -i' /dev/null\r", 3)
send("echo IN-$((3*3))\r", 1)
step("an interactive bash in script(1)'s pty", "IN-9", sec=15)
send("sleep 30\r", 1)
send(b"\x1a", 1)                                  # Ctrl-Z, through the pty's line discipline
send("jobs; echo PJ-$((1+1))\r", 1)
step("in the pty, Ctrl-Z stops the foreground job", "Stopped", "PJ-2")
send("kill %1; sleep 1; jobs; echo PK-$((2+2))\r", 2)
step("in the pty, kill %1 ends the stopped job", "Terminated", "PK-4")
send("bash -c 'trap \"echo pty-$((7))W\" WINCH; stty cols 91; sleep 0.3'\r", 2)
step("in the pty, a new size (TIOCSWINSZ) sends SIGWINCH", "pty-7W")
send("stty cols 80; exit\r", 2)
send("echo OUT-$((5*5))\r", 1)
step("script(1) ends with its shell", "OUT-25")

send("echo END-$((6*7))\r", 1)
step("bash still answers", "END-42")
send("exit\r", 1)
if failed:
    print("---- the session:")
    print(out.replace(b"\xff\xfb\x01\xff\xfb\x03", b"").decode(errors="replace"))
sys.exit(len(failed))
