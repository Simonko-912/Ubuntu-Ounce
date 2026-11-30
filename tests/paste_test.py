#!/usr/bin/env python3
"""tests/paste-test.sh's work: python3 -I tests/paste_test.py BIN IMAGE PORT"""
import base64
import hashlib
import os
import re
import socket
import subprocess
import sys
import time

binary, image, port = sys.argv[1], sys.argv[2], int(sys.argv[3])
loader = subprocess.Popen(["qemu-aarch64", binary, "-p", str(port), image, "/usr/bin/bash", "-l"],
                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
for _ in range(150):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=2)
        break
    except OSError:
        time.sleep(0.2)
else:
    loader.kill()
    sys.exit("FAIL  no connection to the terminal")
s.settimeout(0.3)
out = b""
passed = failed = 0


def read_until(marker, sec):
    global out
    end = time.time() + sec
    while time.time() < end:
        if marker in out:
            return True
        try:
            d = s.recv(65536)
            if not d:
                return marker in out
            out += d
        except socket.timeout:
            pass
    return marker in out


def check(name, ok, detail=""):
    global passed, failed
    if ok:
        passed += 1
        print(f"ok    {name}", flush=True)
    else:
        failed += 1
        print(f"FAIL  {name}  {detail}", flush=True)


read_until(b"]# ", 30)
data = os.urandom(200 * 1024)
want = hashlib.sha256(data).hexdigest()
b64 = base64.encodebytes(data).decode().replace("\n", "\r")
t0 = time.time()
s.sendall(("base64 -d > /tmp/pasted << 'EOF'\r" + b64 + "EOF\r").encode())
s.sendall(b"sha256sum /tmp/pasted; echo PASTE''-END\r")
got_end = read_until(b"PASTE-END\r\n", 600)
m = re.search(rb"([0-9a-f]{64})  /tmp/pasted", out)
check("paste of 200 KB of base64 arrives whole (%.1f s)" % (time.time() - t0), got_end and m and m.group(1).decode() == want,
      m.group(1).decode() if m else "no checksum")

out = b""
s.sendall(b"mkdir -p /tmp/t/d /tmp/x; head -c 2000000 /dev/urandom > /tmp/t/d/f; "
          b"tar -C /tmp/t -cf - d | xz -T4 --block-size=131072 > /tmp/t.txz; "
          b"tar -xJf /tmp/t.txz -C /tmp/x && cmp /tmp/x/d/f /tmp/t/d/f && echo UN''PACKED\r")
check("tar -xJf of a threaded xz archive", read_until(b"UNPACKED", 300))
s.sendall(b"sleep 1; echo STILL''-HERE\r")
check("the loader is still there after xz's workers ended", read_until(b"STILL-HERE\r\n", 60))

s.sendall(b"exit\r")
time.sleep(2)
s.close()
loader.terminate()
try:
    loader.wait(10)
except subprocess.TimeoutExpired:
    loader.kill()
err = loader.stderr.read().decode(errors="replace")
check("no fault in the loader", "Segmentation fault" not in err and "the loader died" not in err,
      err.strip().splitlines()[-1] if err.strip() else "")
print(f"== {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
