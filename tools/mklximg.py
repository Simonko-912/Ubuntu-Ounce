#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build an lximg root file system image from Ubuntu packages.

    python3 -I tools/mklximg.py --manifest m.json [--add DIR] -o rootfs.lximg
    python3 -I tools/mklximg.py --list rootfs.lximg [PATH]

The packages (in the manifest's order: dependencies first) are read straight
from their .deb data archives, so ownership and modes are kept without root,
and no file is extracted on the PC. --add DIR lays a directory tree over the
result (ubuntu-ounce's own configuration files). Package maintainer scripts
and apt's Post-Invoke steps do not run; what apt itself needs from them is
made here instead:

  - dpkg's database of installed packages, /var/lib/dpkg/status, from each
    package's control member and file list, with the md5sums the control
    archive carries (the manifest's "explicit" packages are installed
    explicitly, the rest as dependencies);
  - the CA bundle in /etc/ssl/certs/ca-certificates.crt (what
    update-ca-certificates makes), from the ca-certificates package's PEM
    anchors in usr/share/ca-certificates, plus /etc/ssl/cert.pem beside it;
  - apt's trust in /etc/apt/trusted.gpg.d stays as the ubuntu-keyring
    package leaves it: its .gpg files are already there when the package is
    laid out, so nothing else is needed. apt makes its own keyring of its
    own when wanted (`apt-key` is in apt).

With SOURCE_DATE_EPOCH set, all that is made here is dated by it, so the
image depends only on the packages, the --add trees (times included) and the
tools.

lximg, version 1 (little-endian), read by loader/src/lximg.c:

  header (64 bytes)
    0  "LXIMG\\0\\0\\1"      8  u32 version (1)    12 u32 inode count
    16 u64 inode table       24 u64 dirent table  32 u64 string table
    40 u64 data area         48 u64 total size    56 u32 root inode (1)
  inode i (48 bytes, at inode table + (i - 1) * 48)
    0 u32 mode  4 u32 uid  8 u32 gid  12 u32 nlink
    16 u64 size (file: bytes; directory: entries; symlink: target length)
    24 s64 mtime
    32 u64 where (file: data offset in the image; directory: index of its
             first dirent; symlink: string table offset of the target;
             device: rdev)
    40 u64 0
  dirent (16 bytes): u32 name offset (string table), u16 name length,
    u16 0, u32 inode, u32 0. A directory's entries are consecutive and
    sorted by name (bytes); "." and ".." are not stored.
  File data is aligned to 16 bytes.
"""
import argparse
import base64
import glob
import hashlib
import json
import os
import re
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time

MAGIC = b"LXIMG\0\0\1"
SKIP = {"debian-binary", "control.tar", "data.tar"}


class Node:
    __slots__ = ("mode", "uid", "gid", "mtime", "data", "target", "children", "ino", "rdev", "nlink")

    def __init__(self, mode, uid=0, gid=0, mtime=0):
        self.mode, self.uid, self.gid, self.mtime = mode, uid, gid, mtime
        self.data = b""
        self.target = b""
        self.children = {} if stat.S_ISDIR(mode) else None
        self.ino = 0
        self.rdev = 0
        self.nlink = 1


class Tree:
    def __init__(self):
        self.root = Node(stat.S_IFDIR | 0o755)

    def _walk(self, parts, create_dirs):
        n = self.root
        for p in parts:
            c = n.children.get(p)
            if c is None:
                if not create_dirs:
                    return None
                c = n.children[p] = Node(stat.S_IFDIR | 0o755)
            if c.children is None:
                return None
            n = c
        return n

    def put(self, path, node):
        parts = [p for p in path.split("/") if p and p != "."]
        if not parts:
            # The root directory's own attributes.
            self.root.mode, self.root.uid, self.root.gid, self.root.mtime = node.mode, node.uid, node.gid, node.mtime
            return
        parent = self._walk(parts[:-1], True)
        if parent is None:
            raise SystemExit(f"error: a parent of /{path} is not a directory")
        old = parent.children.get(parts[-1])
        if old is not None and old.children is not None and node.children is not None:
            # A directory again: keep its contents, take the new attributes.
            old.mode, old.uid, old.gid, old.mtime = node.mode, node.uid, node.gid, node.mtime
            return
        parent.children[parts[-1]] = node

    def get(self, path):
        parts = [p for p in path.split("/") if p and p != "."]
        if not parts:
            return self.root
        parent = self._walk(parts[:-1], False)
        return parent.children.get(parts[-1]) if parent else None


def parse_control(text):
    """The control member of a .deb: its first stanza as {key: [values]}
    (continuation lines stay in the value of their key)."""
    out, cur, key = {}, None, None
    for line in text.splitlines():
        if not line.strip():
            if cur:
                break
            continue
        if key is not None and line[:1] in (" ", "\t"):
            cur[key][-1] += " " + line.strip()
            continue
        k, sep, v = line.partition(":")
        if sep:
            key = k.strip()
            cur = out.setdefault(key, [])
            cur.append(v.strip())
        else:
            key = None
    return out


def add_package(tree, path):
    """Adds a package's files; returns what dpkg's database keeps of it."""
    info = {"control": {}, "md5sums": {}, "conffiles": [], "files": []}
    data, control = apt_fetch.deb_parts(path)
    if "control" in control:
        info["control"] = parse_control(control["control"])
    if "md5sums" in control:
        for line in control["md5sums"].splitlines():
            md5, _, name = line.partition("  ")
            if name:
                info["md5sums"][name.strip()] = md5.strip()
    if "conffiles" in control:
        info["conffiles"] = [ln.strip() for ln in control["conffiles"].splitlines() if ln.strip()]
    with data as t:
        for m in t:
            name = m.name
            while name.startswith("./"):
                name = name[2:]
            name = "" if name == "." else name.strip("/")
            if name in SKIP:
                continue
            if name:
                info["files"].append(name + "/" if m.isdir() else name)
            mode = m.mode & 0o7777
            if m.isdir():
                tree.put(name, Node(stat.S_IFDIR | mode, m.uid, m.gid, int(m.mtime)))
            elif m.isreg():
                n = Node(stat.S_IFREG | mode, m.uid, m.gid, int(m.mtime))
                n.data = t.extractfile(m).read()
                tree.put(name, n)
            elif m.issym():
                n = Node(stat.S_IFLNK | 0o777, m.uid, m.gid, int(m.mtime))
                n.target = m.linkname.encode()
                tree.put(name, n)
            elif m.islnk():
                link = m.linkname
                while link.startswith("./"):
                    link = link[2:]
                target = tree.get(link)
                if target is None or target.children is not None:
                    raise SystemExit(f"error: {path}: hard link {name} -> {m.linkname} has no target")
                tree.put(name, target)  # the same Node: one inode, two names
            elif m.ischr() or m.isblk() or m.isfifo():
                kind = stat.S_IFCHR if m.ischr() else stat.S_IFBLK if m.isblk() else stat.S_IFIFO
                n = Node(kind | mode, m.uid, m.gid, int(m.mtime))
                n.rdev = (m.devmajor << 8) | m.devminor
                tree.put(name, n)
    return info


# ---- what install scripts and hooks would have made --------------------------

def put_dirs(tree, path, mtime, mode=0o755):
    """Makes path and its parents directories, where they are not yet."""
    parts = [p for p in path.split("/") if p]
    for i in range(1, len(parts) + 1):
        sub = "/".join(parts[:i])
        if tree.get(sub) is None:
            tree.put(sub, Node(stat.S_IFDIR | mode, 0, 0, mtime))


def put_file(tree, path, data, mtime, mode=0o644):
    put_dirs(tree, os.path.dirname(path), mtime)
    n = Node(stat.S_IFREG | mode, 0, 0, mtime)
    n.data = data
    tree.put(path, n)


# desc's fields in the order libalpm writes them (be_local.c), with the
# .PKGINFO key each comes from.
DESC_FIELDS = [("NAME", "pkgname"), ("VERSION", "pkgver"), ("BASE", "pkgbase"), ("DESC", "pkgdesc"),
               ("GROUPS", "group"), ("URL", "url"), ("LICENSE", "license"), ("ARCH", "arch"),
               ("BUILDDATE", "builddate"), ("INSTALLDATE", None), ("PACKAGER", "packager"), ("SIZE", "size"),
               ("REASON", None), ("VALIDATION", None), ("REPLACES", "replaces"), ("DEPENDS", "depend"),
               ("OPTDEPENDS", "optdepend"), ("CONFLICTS", "conflict"), ("PROVIDES", "provides"),
               ("XDATA", "xdata")]


def pacman_db(tree, pkgs, now):
    """/var/lib/pacman/local, as pacman leaves it after installing pkgs:
    [(info from add_package, explicit)]."""
    root = "var/lib/pacman/local"
    put_file(tree, root + "/ALPM_DB_VERSION", b"9\n", now)
    for info, explicit in pkgs:
        pi = info["pkginfo"]
        if not pi.get("pkgname") or not pi.get("pkgver"):
            continue
        name, ver = pi["pkgname"][0], pi["pkgver"][0]
        d = f"{root}/{name}-{ver}"
        desc = []
        for field, key in DESC_FIELDS:
            if field == "INSTALLDATE":
                vals = [str(now)]
            elif field == "REASON":
                vals = [] if explicit else ["1"]
            elif field == "VALIDATION":
                vals = ["pgp"]   # apt_fetch.py checked every package's signature
            else:
                vals = pi.get(key, [])
            if vals:
                desc.append(f"%{field}%\n" + "".join(v + "\n" for v in vals) + "\n")
        put_file(tree, d + "/desc", "".join(desc).encode(), now)
        files = "%FILES%\n" + "".join(f + "\n" for f in info["files"]) + "\n"
        backup = pi.get("backup", [])
        if backup:
            files += "%BACKUP%\n"
            for b in backup:
                n = tree.get(b)
                md5 = hashlib.md5(n.data).hexdigest() if n is not None and stat.S_ISREG(n.mode) else ""
                files += f"{b}\t{md5}\n"
            files += "\n"
        put_file(tree, d + "/files", files.encode(), now)
        if info["mtree"]:
            put_file(tree, d + "/mtree", info["mtree"], now)
        if info["install"]:
            put_file(tree, d + "/install", info["install"], now)
    for d in ("var/lib/pacman/sync", "var/cache/pacman/pkg"):
        put_dirs(tree, d, now)


def der_tlv(b, i):
    """(tag, start of the value, its end) of the DER element at b[i]."""
    tag, n = b[i], b[i + 1]
    i += 2
    if n & 0x80:
        k = n & 0x7f
        n = int.from_bytes(b[i:i + k], "big")
        i += k
    return tag, i, i + n


def der_children(b, start, end):
    out, i = [], start
    while i < end:
        tag, s, e = der_tlv(b, i)
        out.append((tag, i, s, e))
        i = e
    return out


# Extended key usage: the extension's OID, and the purposes as DER OIDs.
OID_EKU = bytes.fromhex("551d25")
PURPOSES = {"tls": bytes.fromhex("2b06010505070301"),       # serverAuth
            "email": bytes.fromhex("2b06010505070304"),     # emailProtection
            "objsign": bytes.fromhex("2b06010505070303")}   # codeSigning


def eku_purposes(ext):
    """The purposes (DER OIDs) in an Extension's extnValue, or None."""
    try:
        _, s, e = der_tlv(ext, 0)
        kids = der_children(ext, s, e)
        if not kids or ext[kids[0][2]:kids[0][3]] != OID_EKU:
            return None
        octet = kids[-1]
        _, s, e = der_tlv(ext, octet[2])
        return {ext[c[2]:c[3]] for c in der_children(ext, s, e) if c[0] == 0x06}
    except IndexError:
        return None


def cert_parts(der):
    """A certificate's SubjectPublicKeyInfo (DER) and the purposes of its own
    extended key usage extension (None: it has none)."""
    _, s, e = der_tlv(der, 0)
    _, ts, te = der_tlv(der, s)                 # tbsCertificate
    kids = der_children(der, ts, te)
    k = 1 if kids and kids[0][0] == 0xa0 else 0  # [0] version
    spki = kids[k + 5]
    purposes = None
    for tag, i, cs, ce in kids[k + 6:]:
        if tag != 0xa3:                          # [3] extensions
            continue
        _, xs, xe = der_tlv(der, cs)
        for _, xi, _, xend in der_children(der, xs, xe):
            p = eku_purposes(der[xi:xend])
            if p is not None:
                purposes = p
    return der[spki[1]:spki[3]], purposes


def p11kit_unescape(v):
    v = v.strip()
    if v.startswith('"') and v.endswith('"'):
        v = v[1:-1]
    out, i = bytearray(), 0
    while i < len(v):
        if v[i] == "%" and i + 2 < len(v) and re.fullmatch(r"[0-9a-fA-F]{2}", v[i + 1:i + 3]):
            out.append(int(v[i + 1:i + 3], 16))
            i += 3
        else:
            out += v[i].encode("utf-8")
            i += 1
    return bytes(out)


def parse_p11kit(text):
    """p11-kit's .p11-kit format: [{attr: value}, with 'pem' and 'der'.]"""
    objs, cur, pem = [], None, None
    for line in text.splitlines():
        if pem is not None:
            pem.append(line)
            if line.startswith("-----END "):
                body = "".join(l for l in pem[1:-1] if l and ":" not in l)
                cur["pemtype"] = pem[0][len("-----BEGIN "):].rstrip("-")
                cur["der"] = base64.b64decode(body)
                pem = None
            continue
        if line.startswith("#") or not line.strip():
            continue
        if line.strip() == "[p11-kit-object-v1]":
            cur = {}
            objs.append(cur)
        elif cur is not None and line.startswith("-----BEGIN "):
            pem = [line]
        elif cur is not None and ":" in line:
            k, v = line.split(":", 1)
            cur[k.strip()] = v.strip()
    return objs


def ca_bundles(tree, now):
    """update-ca-trust's bundles from the trust source (p11-kit's
    'trust extract --format=pem-bundle --filter=ca-anchors --purpose ...')."""
    srcdir = tree.get("usr/share/ca-certificates/trust-source")
    if srcdir is None or srcdir.children is None:
        return 0
    objs = []
    for name in sorted(srcdir.children):
        n = srcdir.children[name]
        if name.endswith(".p11-kit") and stat.S_ISREG(n.mode):
            objs += parse_p11kit(n.data.decode("utf-8", "replace"))
    stapled = {}   # SPKI -> purposes, from the x-certificate-extension objects
    for o in objs:
        if o.get("class") == "x-certificate-extension" and o.get("object-id") == "2.5.29.37" and "der" in o:
            p = eku_purposes(p11kit_unescape(o.get("value", "")))
            if p is not None:
                stapled[o["der"]] = p
    anchors = []
    for o in objs:
        if o.get("pemtype") != "CERTIFICATE" or o.get("class", "certificate") != "certificate":
            continue
        if o.get("trusted") != "true" or o.get("x-distrusted") == "true":
            continue
        spki, own = cert_parts(o["der"])
        anchors.append((p11kit_unescape(o.get("label", "")).decode("utf-8", "replace"), o["der"],
                        stapled.get(spki, own)))
    if not anchors:
        return 0
    for kind, oid in PURPOSES.items():
        out = []
        for label, der, purposes in anchors:
            if purposes is not None and oid not in purposes:
                continue
            b64 = base64.b64encode(der).decode()
            out.append(f"# {label}\n-----BEGIN CERTIFICATE-----\n" +
                       "".join(b64[i:i + 64] + "\n" for i in range(0, len(b64), 64)) +
                       "-----END CERTIFICATE-----\n")
        # p11-kit's layout: a blank line between certificates.
        put_file(tree, f"etc/ca-certificates/extracted/{kind}-ca-bundle.pem", "\n".join(out).encode(), now)
    return len(anchors)


def pacman_keyring(tree, now, epoch=None):
    """/etc/pacman.d/gnupg from usr/share/pacman/keyrings, made with the PC's
    gpg in a home of its own (see the module's notes). epoch is
    SOURCE_DATE_EPOCH, or None."""
    kdir = tree.get("usr/share/pacman/keyrings")
    if kdir is None or kdir.children is None or tree.get("usr/bin/pacman-key") is None:
        return []
    rings = sorted(n[:-4] for n in kdir.children if n.endswith(".gpg"))
    if not rings:
        return []
    # gpg writes the time it runs at into trustdb.gpg, so with
    # SOURCE_DATE_EPOCH its clock stands still at that epoch, and two builds
    # make the same keyring. Never earlier than the keyring's files,
    # though: gpg leaves out, with exit status 0 all the same, a key it
    # takes to be made after its clock ("time warp"), and keys and their
    # signatures are older than the files that hold them.
    clock = []
    if epoch is not None:
        clock = ["--faked-system-time", f"{max([epoch] + [n.mtime for n in kdir.children.values()])}!"]
    with tempfile.TemporaryDirectory(prefix="ao-keyring-") as home:
        os.chmod(home, 0o700)
        # The keyring format (pubring.gpg), as pacman-key makes it. No
        # secring.gpg: gpg would want an agent to migrate it.
        open(os.path.join(home, "pubring.gpg"), "wb").close()

        def gpg(*args, data=None):
            r = subprocess.run(["gpg", "--homedir", home, "--batch", "--no-tty", "--no-autostart", "--quiet",
                                *clock, *args], input=data, capture_output=True)
            if r.returncode != 0:
                raise SystemExit(f"error: gpg {' '.join(args)}: {r.stderr.decode(errors='replace')}")
            return r.stdout

        trust, revoked = [], []
        for ring in rings:
            gpg("--import", data=kdir.children[ring + ".gpg"].data)
            t = kdir.children.get(ring + "-trusted")
            for line in (t.data.decode().splitlines() if t else []):
                m = re.fullmatch(r"([0-9A-Fa-f]{40}):\d+:?", line.strip())
                if m:
                    trust.append(m.group(1).upper())
            r = kdir.children.get(ring + "-revoked")
            for line in (r.data.decode().splitlines() if r else []):
                if re.fullmatch(r"[0-9A-Fa-f]{40}", line.strip()):
                    revoked.append(line.strip().upper())
        if trust:
            gpg("--import-ownertrust", data="".join(f"{fpr}:6:\n" for fpr in trust).encode())
        for fpr in revoked:
            gpg("--command-fd", "0", "--edit-key", fpr, data=b"disable\nquit\n")
        gpg("--check-trustdb")
        # gpg leaves out a key it cannot use and still exits 0: each trusted
        # key must be there, or pacman would not trust what it was meant to.
        listed = gpg("--with-colons", "--no-auto-check-trustdb", "--list-keys").decode()
        have = set(re.findall(r"^fpr:+([0-9A-F]{40}):", listed, re.M))
        lacking = [fpr for fpr in trust if fpr not in have]
        if lacking:
            raise SystemExit(f"error: gpg left out the keyring's trusted key(s) {', '.join(lacking)}")
        subprocess.run(["gpgconf", "--homedir", home, "--kill", "all"], capture_output=True)
        conf = ("no-greeting\nno-permission-warning\nkeyserver-options timeout=10\n"
                "keyserver-options import-clean\nkeyserver-options no-self-sigs-only\n")
        files = {"pubring.gpg": 0o644, "trustdb.gpg": 0o644}
        put_dirs(tree, "etc/pacman.d/gnupg", now)
        for f, mode in files.items():
            with open(os.path.join(home, f), "rb") as fh:
                put_file(tree, "etc/pacman.d/gnupg/" + f, fh.read(), now, mode)
        put_file(tree, "etc/pacman.d/gnupg/gpg.conf", conf.encode(), now)
        put_file(tree, "etc/pacman.d/gnupg/gpg-agent.conf", b"disable-scdaemon\n", now)
    return trust


def add_dir(tree, top):
    for dirpath, dirnames, filenames in os.walk(top):
        rel = os.path.relpath(dirpath, top)
        rel = "" if rel == "." else rel
        st = os.lstat(dirpath)
        tree.put(rel, Node(stat.S_IFDIR | (st.st_mode & 0o7777), 0, 0, int(st.st_mtime)))
        for f in filenames + [d for d in dirnames if os.path.islink(os.path.join(dirpath, d))]:
            p = os.path.join(dirpath, f)
            st = os.lstat(p)
            name = os.path.join(rel, f)
            if stat.S_ISLNK(st.st_mode):
                n = Node(stat.S_IFLNK | 0o777, 0, 0, int(st.st_mtime))
                n.target = os.readlink(p).encode()
            else:
                n = Node(stat.S_IFREG | (st.st_mode & 0o7777), 0, 0, int(st.st_mtime))
                with open(p, "rb") as fh:
                    n.data = fh.read()
            tree.put(name, n)


def write_image(tree, out):
    inodes, seen = [], {}

    def number(n):
        if id(n) in seen:
            n.nlink += 1
            return
        seen[id(n)] = n
        inodes.append(n)
        n.ino = len(inodes)
        if n.children is not None:
            for name in sorted(n.children, key=lambda s: s.encode()):
                number(n.children[name])

    number(tree.root)
    # Directories' link counts: 2 + subdirectories.
    for n in inodes:
        if n.children is not None:
            n.nlink = 2 + sum(1 for c in n.children.values() if c.children is not None)

    strtab = bytearray()
    strpos = {}

    def string(b):
        if b not in strpos:
            strpos[b] = len(strtab)
            strtab.extend(b)
        return strpos[b]

    dirents = bytearray()
    first = {}
    for n in inodes:
        if n.children is None:
            continue
        first[n.ino] = len(dirents) // 16
        for name in sorted(n.children, key=lambda s: s.encode()):
            nb = name.encode()
            dirents += struct.pack("<IHHII", string(nb), len(nb), 0, n.children[name].ino, 0)
    for n in inodes:
        if stat.S_ISLNK(n.mode):
            string(n.target)

    hdr_size = 64
    inode_off = hdr_size
    dirent_off = inode_off + 48 * len(inodes)
    str_off = dirent_off + len(dirents)
    data_off = (str_off + len(strtab) + 4095) & ~4095

    data = bytearray()
    where = {}
    for n in inodes:
        if stat.S_ISREG(n.mode):
            where[n.ino] = data_off + len(data)
            data += n.data
            data += b"\0" * (-len(data) % 16)
    total = data_off + len(data)

    table = bytearray()
    for n in inodes:
        if n.children is not None:
            size, w = len(n.children), first[n.ino]
        elif stat.S_ISLNK(n.mode):
            size, w = len(n.target), string(n.target)
        elif stat.S_ISREG(n.mode):
            size, w = len(n.data), where[n.ino]
        else:
            size, w = 0, n.rdev
        table += struct.pack("<IIIIQqQQ", n.mode, n.uid, n.gid, n.nlink, size, n.mtime, w, 0)

    with open(out + ".part", "wb") as f:
        f.write(MAGIC + struct.pack("<IIQQQQQII", 1, len(inodes), inode_off, dirent_off, str_off, data_off,
                                    total, 1, 0))
        f.write(table)
        f.write(dirents)
        f.write(strtab)
        f.write(b"\0" * (data_off - f.tell()))
        f.write(data)
    os.replace(out + ".part", out)
    return len(inodes), total


def list_image(path, sub):
    with open(path, "rb") as f:
        img = f.read()
    if img[:8] != MAGIC:
        raise SystemExit("not an lximg")
    _, count, ioff, doff, soff, _, total, root, _ = struct.unpack_from("<IIQQQQQII", img, 8)

    def inode(i):
        return struct.unpack_from("<IIIIQqQQ", img, ioff + (i - 1) * 48)

    def entries(i):
        mode, _, _, _, size, _, w, _ = inode(i)
        for k in range(size):
            no, nl, _, ino, _ = struct.unpack_from("<IHHII", img, doff + (w + k) * 16)
            yield img[soff + no:soff + no + nl].decode(errors="replace"), ino

    ino = root
    for part in [p for p in sub.split("/") if p]:
        ino = dict(entries(ino)).get(part)
        if ino is None:
            raise SystemExit(f"{sub}: not found")
    for name, i in entries(ino):
        mode, uid, gid, nlink, size, mtime, w, _ = inode(i)
        extra = ""
        if stat.S_ISLNK(mode):
            extra = " -> " + img[soff + w:soff + w + size].decode(errors="replace")
        print(f"{stat.filemode(mode)} {uid:5} {gid:5} {size:10} {name}{extra}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--manifest", help="the package list from apt_fetch.py --manifest")
    ap.add_argument("--add", action="append", default=[], help="a directory laid over the packages")
    ap.add_argument("-o", "--output")
    ap.add_argument("--list", metavar="IMAGE")
    ap.add_argument("path", nargs="?", default="/")
    a = ap.parse_args()
    if a.list:
        list_image(a.list, a.path)
        return
    if not a.manifest or not a.output:
        ap.error("--manifest and -o are needed")
    tree = Tree()
    with open(a.manifest) as f:
        pkgs = json.load(f)
    # SOURCE_DATE_EPOCH (reproducible-builds.org) dates what is made here:
    # unset or empty, the time of the build; not a whole number of seconds,
    # an error, as the specification asks.
    epoch = os.environ.get("SOURCE_DATE_EPOCH", "")
    if epoch and not re.fullmatch(r"[0-9]+", epoch):
        raise SystemExit(f"error: SOURCE_DATE_EPOCH={epoch!r} is not a whole number of seconds")
    epoch = int(epoch) if epoch else None
    infos = []
    for p in pkgs:
        infos.append((add_package(tree, p["path"]), p.get("explicit", True)))
    now = int(time.time()) if epoch is None else epoch
    pacman_db(tree, infos, now)
    anchors = ca_bundles(tree, now)
    trusted = pacman_keyring(tree, now, epoch)
    for d in a.add:
        add_dir(tree, d)
    n, total = write_image(tree, a.output)
    extras = f"; {anchors} CA anchors" if anchors else ""
    extras += f"; pacman keyring trusting {', '.join(trusted)}" if trusted else ""
    print(f"{a.output}: {len(pkgs)} packages, {n} inodes, {total / 1e6:.1f} MB{extras}", file=sys.stderr)


if __name__ == "__main__":
    main()
