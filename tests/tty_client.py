#!/usr/bin/env python3
"""Drives the loader's TCP terminal like a telnet user: python3 -I tests/tty_client.py PORT"""
import socket, sys, time

port = int(sys.argv[1])
for _ in range(100):
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=2)
        break
    except OSError:
        time.sleep(0.2)
else:
    sys.exit("no connection")
s.settimeout(0.5)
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

def send(line, wait=3.0):
    s.sendall(line.encode())
    read_for(wait)

read_for(6)
send("echo hi from $(uname -n)\r", 4)
send("cd /etc; pwd\r", 3)
send("cat\r", 2)            # cat reads the terminal: interrupt it
send("typed into cat\r", 2)
s.sendall(b"\x03")          # Ctrl-C
read_for(3)
send("echo after-ctrl-c $?\r", 3)
send("exit\r", 3)
text = out.replace(b"\xff\xfb\x01\xff\xfb\x03", b"").decode(errors="replace")
print(text)
