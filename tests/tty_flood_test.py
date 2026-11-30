#!/usr/bin/env python3
"""tty-flood-test.sh's work: python3 -I tty_flood_test.py BIN IMAGE PORT

The terminal's output to a TCP client must never hold the kernel lock while
the client is waited for. Here a program floods the terminal while the
client reads 1 KB per 50 ms; Ctrl-C from that client, and the quit
(AO_QUIT_AFTER: what + does on the console, which takes the kernel lock),
must still work within seconds. What arrives must be the flood's lines in
order, with none missing while the client keeps reading.

On the PC the loader's socket buffer grows to megabytes (loopback), so the
flood is bigger than that, and the time Ctrl-C took is read from the shell
itself (date, after it) rather than from when the client saw it."""
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

binary, image, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
N = 100000                  # the lines of /tmp/n: 1 to N (588 KB)
COPIES = 20                 # the flood: /tmp/n this many times (12 MB)
SLOW_BYTES, SLOW_PAUSE = 1024, 0.05
QUIT_AFTER = 25
FLOOD_START = b"1\r\n2\r\n3\r\n"
logdir = tempfile.mkdtemp(prefix="ao-flood-")
passed = failed = 0


def check(name, ok, detail=""):
    global passed, failed
    if ok:
        passed += 1
        print(f"ok    {name}", flush=True)
    else:
        failed += 1
        print(f"FAIL  {name}  {detail}", flush=True)


class Loader:
    """The loader with its TCP terminal, and a client connected to it."""

    def __init__(self, port, env=None):
        self.err_path = os.path.join(logdir, f"stderr-{port}.txt")
        self.err = open(self.err_path, "wb")   # a file: a full pipe would stop the loader
        self.t0 = time.time()
        self.proc = subprocess.Popen(["qemu-aarch64", binary, "-p", str(port), image, "/usr/bin/bash", "-l"],
                                     stdout=subprocess.DEVNULL, stderr=self.err, env=dict(os.environ, **(env or {})))
        self.out = b""
        self.eof = False
        self.exited = None
        for _ in range(150):
            s = socket.socket()
            # A small receive window: little of what the loader sent waits
            # unread on this side, and the loader sees the client's
            # progress in small steps (on loopback the window otherwise
            # opens 64 KB at a time, seconds apart at the slow pace).
            s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
            try:
                s.connect(("127.0.0.1", port))
                break
            except OSError:
                s.close()
                time.sleep(0.2)
        else:
            self.proc.kill()
            sys.exit("FAIL  no connection to the terminal")
        s.settimeout(0.2)
        self.s = s

    def read(self, sec, until=None, since=0, slow=False, till_exit=False):
        """Reads for up to sec seconds (1 KB per 50 ms when slow) or until
        `until` is in what came after offset since; whether it is. With
        till_exit, until the loader has ended (self.exited: when)."""
        end = time.time() + sec
        while time.time() < end and not self.eof:
            if until is not None and until in self.out[since:]:
                return True
            if self.exited is None and self.proc.poll() is not None:
                self.exited = time.time()
            if till_exit and self.exited is not None:
                break
            try:
                d = self.s.recv(SLOW_BYTES if slow else 65536)
            except socket.timeout:
                continue
            except OSError:
                d = b""
            if not d:
                self.eof = True
                break
            self.out += d
            if slow:
                time.sleep(SLOW_PAUSE)
        return until is not None and until in self.out[since:]

    def ready(self):
        """The prompt bash printed before the client came was not sent to
        it: a command shows that the shell reads."""
        mark = len(self.out)
        self.s.sendall(b"echo READY''-GO\r")
        return self.read(90, b"READY-GO\r\n", since=mark)

    def stderr(self):
        self.err.flush()
        with open(self.err_path, "rb") as f:
            return f.read().decode(errors="replace")

    def end(self):
        try:
            self.s.close()
        except OSError:
            pass
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        err = self.stderr()
        self.err.close()
        check("no fault in the loader", "Segmentation fault" not in err and "the loader died" not in err,
              err.strip().splitlines()[-1:])


def flood_lines(blob):
    """The flood's whole lines in blob (from its first "1"): how many count
    up from 1 (after N comes 1 again), and the first that does not."""
    at = blob.find(FLOOD_START)
    if at < 0:
        return 0, "no flood seen"
    lines = blob[at:].split(b"\r\n")[:-1]   # the last one may be cut short
    want = 1
    for i, line in enumerate(lines):
        if line != str(want).encode():
            return i, f"line {i} is {line[:24]!r}, not {want}"
        want = want % N + 1
    return len(lines), None


flood_cmd = b"cat" + b" /tmp/n" * COPIES

# ---- a client that keeps up, then a slow one, and Ctrl-C from it ----------------
L = Loader(port)
check("the shell answers", L.ready())

mark = len(L.out)
t = time.time()
L.s.sendall(b"seq 1 %d > /tmp/n; cat /tmp/n; echo FAST''-END\r" % N)
got = L.read(300, b"\r\nFAST-END\r\n", since=mark)
body = L.out[mark:]
if got:
    body = body[:body.find(b"\r\nFAST-END\r\n") + 2]
n, err = flood_lines(body)
check("a client that keeps up gets all %d lines in order (%.1f s)" % (N, time.time() - t), got and n == N and not err,
      err or f"{n} lines")

# The flood, read slowly for 8 s: its first megabytes fill the socket, and
# then the loader has to wait for the client (or drop for it).
mark = len(L.out)
L.s.sendall(flood_cmd + b"; echo FLOOD''-END\r")
L.read(8, slow=True)
# Ctrl-C, and a command typed after it; the client goes on reading slowly
# for 5 s more, then takes everything. The command's date says when the
# shell got back to it.
t_int = time.time()
L.s.sendall(b"\x03" + b"date +%s.%N; echo AFTER''-INT\r")
L.read(5, slow=True)
got = L.read(120, b"AFTER-INT\r\n", since=mark)
after = L.out[mark:]
m = re.search(rb"(\d{10}\.\d+)\r\nAFTER-INT\r\n", after)
dt = float(m.group(1)) - t_int if m else -1
check("the shell runs a command typed after Ctrl-C", got and m, "no date before AFTER-INT")
check("Ctrl-C from the slow client takes effect at once (the shell was back %.1f s after it)" % dt,
      m and 0 <= dt < 3, f"{dt:.1f} s")
cut = after.find(b"^C\r\n")
n, err = flood_lines(after[:cut] if cut >= 0 else after)
check("the flood before ^C is in order, none missing (%d lines, %.1f MB)" % (n, (cut if cut >= 0 else len(after)) / 1e6),
      cut >= 0 and n > N and not err, err or (f"{n} lines" if cut >= 0 else "no ^C seen"))
# What Ctrl-C interrupted must not come after it: the client would read
# through it before it saw the shell again.
rest = after[cut + 4:m.start()] if cut >= 0 and m else b""
late = [line for line in rest.split(b"\r\n") if line.isdigit()]
check("nothing of the flood comes after the ^C", cut >= 0 and m and not late, f"{len(late)} flood lines after it")
L.s.sendall(b"exit\r")
L.read(3)
L.end()

# ---- the quit while a program floods the slow client ------------------------------
L = Loader(port + 1, {"AO_QUIT_AFTER": str(QUIT_AFTER)})
check("the shell answers (for the quit)", L.ready())
mark = len(L.out)
L.s.sendall(b"seq 1 %d > /tmp/n; " % N + flood_cmd + b"\r")
# Until the loader quits, or long after it should have. (The connection
# outlives it: the PC still sends what its socket holds.)
L.read(QUIT_AFTER + 40 - (time.time() - L.t0), slow=True, till_exit=True)
code = L.proc.poll()
dt = (L.exited or time.time()) - L.t0
n, err = flood_lines(L.out[mark:])
check("the flood was going when the quit came (%d lines in order)" % n, 1000 < n < COPIES * N and not err,
      err or f"{n} lines")
err_text = L.stderr()
check("the quit ends the loader in time (%.1f s after its start, AO_QUIT_AFTER=%d)" % (dt, QUIT_AFTER),
      code is not None and dt < QUIT_AFTER + 15, "still running" if code is None else f"exit {code}")
check("no program is left after the quit", "quit: 0 program(s) left" in err_text,
      [line for line in err_text.splitlines() if "quit:" in line or "still running" in line][-3:])
L.end()

print(f"== {passed} passed, {failed} failed" + (f" (loader logs in {logdir})" if failed else ""))
if not failed:
    shutil.rmtree(logdir, ignore_errors=True)
sys.exit(1 if failed else 0)
