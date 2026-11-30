#!/usr/bin/env python3
"""tty-sigwrite-test.sh's work: python3 -I tty_sigwrite_test.py BIN IMAGE PORT

A pending signal whose default action is to be ignored (SIGWINCH here:
caught before exec, so the new program has it pending with SIG_DFL, as
handlers do not run in the loader) must not make writes to the terminal
fail while a TCP client is connected. seq retries EINTR, so it would spin
and print nothing."""
import socket
import subprocess
import sys
import time

binary, image, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
cmd = "sleep 2; trap : WINCH; kill -WINCH $$; exec seq 1 5"
p = subprocess.Popen(["qemu-aarch64", binary, "-p", str(port), image, "/usr/bin/bash", "-c", cmd],
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for _ in range(300):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=2)
        break
    except OSError:
        time.sleep(0.1)
else:
    p.kill()
    sys.exit("FAIL  no connection to the terminal")
s.settimeout(0.5)
out = b""
end = time.time() + 60
while time.time() < end and b"5\r\n" not in out:
    try:
        d = s.recv(4096)
    except socket.timeout:
        continue
    if not d:
        break
    out += d
s.close()
try:
    p.wait(20)
except subprocess.TimeoutExpired:
    p.kill()
    p.wait()
ok = b"1\r\n2\r\n3\r\n4\r\n5\r\n" in out
print(("ok    " if ok else "FAIL  ") + "a program with SIGWINCH pending (default action) writes to the terminal"
      + ("" if ok else f"  got {out[-80:]!r}"))
sys.exit(0 if ok else 1)
