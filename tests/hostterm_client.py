#!/usr/bin/env python3
"""Job control on the PC's own terminal: the loader run without -p, on a
terminal of the host's (here a pty this script holds the other end of), as
a developer runs it by hand. The terminal's Ctrl-Z, Ctrl-C and a new size
must reach the guest's foreground job, not qemu (kplat_host.c's host
signal forwarding); with AO_HOST_SIGNALS=0 they are the host's again.

    python3 -I tests/hostterm_client.py LOADER IMAGE

Prints "ok NAME" or "FAIL NAME" for each step, then the session when one
failed; the exit status is the number of failures."""
import fcntl
import os
import select
import signal
import struct
import subprocess
import sys
import termios
import time

loader, image = sys.argv[1], sys.argv[2]
failed = []


def start(env_extra):
    master, slave = os.openpty()
    fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
    env = dict(os.environ, **env_extra)

    def ctty():
        # A session of its own with the pty as its controlling terminal:
        # the pty's line discipline then signals the loader's group, as the
        # user's terminal signals its foreground job. The terminal's signals
        # at their defaults, as a terminal's shell leaves them (a script run
        # in the background has SIGINT and SIGQUIT ignored, and qemu would
        # keep them ignored for the loader).
        for sig in (signal.SIGINT, signal.SIGQUIT, signal.SIGTSTP, signal.SIGWINCH):
            signal.signal(sig, signal.SIG_DFL)
        fcntl.ioctl(0, termios.TIOCSCTTY, 0)

    p = subprocess.Popen(["qemu-aarch64", loader, image, "/usr/bin/bash", "--norc", "--noprofile", "-i"],
                         stdin=slave, stdout=slave, stderr=slave, start_new_session=True, preexec_fn=ctty,
                         env=env, close_fds=True)
    os.close(slave)
    return p, master


class Session:
    def __init__(self, env_extra):
        self.p, self.fd = start(env_extra)
        self.out = b""
        self.mark = 0

    def read_for(self, sec):
        end = time.time() + sec
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.1)
            if r:
                try:
                    d = os.read(self.fd, 4096)
                except OSError:
                    return
                if not d:
                    return
                self.out += d

    def send(self, data, wait):
        os.write(self.fd, data if isinstance(data, bytes) else data.encode())
        self.read_for(wait)

    def wait_for(self, marker, sec):
        end = time.time() + sec
        while time.time() < end:
            if marker.encode() in self.out[self.mark:]:
                return True
            self.read_for(0.2)
        return marker.encode() in self.out[self.mark:]

    def step(self, name, *markers, sec=10):
        ok = all(self.wait_for(m, sec) for m in markers)
        print(("ok    " if ok else "FAIL  ") + name, flush=True)
        if not ok:
            failed.append(name)
        self.mark = len(self.out)
        return ok


s = Session({})
s.read_for(3)
s.send("echo START-$((6*7))\r", 1)
s.step("bash -i on the PC's terminal", "START-42", sec=60)

s.send("sleep 30\r", 1)
s.send(b"\x1a", 2)                         # Ctrl-Z: the host's SIGTSTP, to qemu's group
s.send("jobs; echo J-$((1+1))\r", 1)
s.step("Ctrl-Z stops the guest's foreground job, not qemu", "Stopped", "J-2")

s.send("fg\r", 1)
s.send(b"\x03", 2)                         # Ctrl-C: the host's SIGINT
s.send("echo FG-INT-$?\r", 1)
s.step("fg, then Ctrl-C ends it (130), not qemu", "FG-INT-130")

s.send(b"\x03", 1)                         # at the prompt: a fresh one
s.send("echo C-$((2+2))\r", 1)
s.step("Ctrl-C at the prompt", "C-4")

# A foreground reader stopped by Ctrl-Z reads nothing (Linux's stopped
# task): the line typed next is the shell's, which runs it; after fg the
# reader gets the line typed for it (the terminal's echo, and cat's copy).
s.send("cat\r", 1.5)
s.send(b"\x1a", 2)                         # Ctrl-Z: cat stops
s.send("echo AFTER-$((5*5))\r", 2)
s.step("a stopped foreground reader reads nothing: the next line is the shell's", "AFTER-25")
s.send("fg\r", 1.5)
s.send("LINE-FOR-CAT\r", 1.5)
s.send(b"\x04", 1.5)                       # ^D ends cat
s.send("echo END-$((2*4))\r", 1)
got = s.wait_for("END-8", 10) and s.out[s.mark:].count(b"LINE-FOR-CAT") >= 2
print(("ok    " if got else "FAIL  ") + "fg: the reader goes on and reads its own line", flush=True)
if not got:
    failed.append("fg-reader")
s.mark = len(s.out)

s.send("cat &\r", 1)                       # a background reader of the terminal
s.send("sleep 1; jobs; echo J-$((1+2))\r", 3)
s.step("a background reader stops on SIGTTIN", "Stopped", "J-3")
s.send("kill -9 %1; sleep 0.5\r", 2)

s.send("bash -c 'trap \"echo got-$((6*7))W\" WINCH; sleep 3'\r", 1.5)
fcntl.ioctl(s.fd, termios.TIOCSWINSZ, struct.pack("HHHH", 31, 101, 0, 0))   # the host's SIGWINCH
s.step("a new size of the terminal: SIGWINCH to the foreground job", "got-42W")
s.send("stty size\r", 1)
s.step("the guest sees the new size", "31 101")

s.send("exit\r", 2)
try:
    rc = s.p.wait(timeout=30)
except subprocess.TimeoutExpired:
    s.p.kill()
    rc = "a hang"
print(("ok    " if rc == 0 else "FAIL  ") + "the loader ends with bash (status %s)" % rc, flush=True)
if rc != 0:
    failed.append("end")

# AO_HOST_SIGNALS=0: the terminal's Ctrl-C is the host's again, and ends qemu.
t = Session({"AO_HOST_SIGNALS": "0"})
t.read_for(3)
t.send("echo UP-$((3*3))\r", 1)
up = t.step("AO_HOST_SIGNALS=0: bash is up", "UP-9", sec=60)
t.send("sleep 30\r", 1)
t.send(b"\x03", 1)
try:
    rc2 = t.p.wait(timeout=20)
except subprocess.TimeoutExpired:
    t.p.kill()
    rc2 = "a hang"
ok = up and rc2 == -2
print(("ok    " if ok else "FAIL  ") + "AO_HOST_SIGNALS=0: Ctrl-C ends qemu (status %s)" % rc2, flush=True)
if not ok:
    failed.append("off")

if failed:
    for sess in (s, t):
        print("---- a session:")
        print(sess.out.decode(errors="replace"))
sys.exit(len(failed))
