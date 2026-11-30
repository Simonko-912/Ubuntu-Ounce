"""Upload files to the console's SW2Transfer server, as its web page does.

Usage: python3 -I sw2put.py BASE_URL LOCAL REMOTE [LOCAL REMOTE ...]
POST /api/create?path&size&x, then PUT /ul<path>?offset&total&x per 2 MiB
chunk; afterwards /api/list confirms the size on the SD card.
"""
import json
import os
import secrets
import sys
import urllib.parse
import urllib.request

CHUNK = 2 * 1024 * 1024


def call(method, url, body=None):
    req = urllib.request.Request(url, data=body, method=method)
    with urllib.request.urlopen(req, timeout=60) as r:
        data = r.read()
    if data:
        j = json.loads(data)
        if j.get("ok") is False:
            raise RuntimeError(f"{method} {url}: {j.get('error')}")
        return j
    return {}


def put(base, local, remote):
    size = os.path.getsize(local)
    xid = secrets.token_hex(8)
    q = urllib.parse.urlencode({"path": remote, "size": size, "x": xid})
    call("POST", f"{base}/api/create?{q}")
    enc = "/".join(urllib.parse.quote(p, safe="") for p in remote.split("/"))
    with open(local, "rb") as f:
        off = 0
        while off < size or size == 0:
            part = f.read(CHUNK)
            call("PUT", f"{base}/ul{enc}?offset={off}&total={size}&x={xid}", part)
            off += len(part)
            if size == 0:
                break
    folder, name = remote.rsplit("/", 1)
    q = urllib.parse.urlencode({"path": folder or "/"})
    entries = call("GET", f"{base}/api/list?{q}").get("entries", [])
    got = next((e.get("size") for e in entries if e.get("name") == name), None)
    status = "ok" if got == size else f"MISMATCH (server has {got})"
    print(f"{local} -> {remote}: {size} bytes, {status}")
    return got == size


def main():
    base = sys.argv[1].rstrip("/")
    pairs = sys.argv[2:]
    if not pairs or len(pairs) % 2:
        sys.exit(__doc__)
    ok = all([put(base, pairs[i], pairs[i + 1]) for i in range(0, len(pairs), 2)])
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
