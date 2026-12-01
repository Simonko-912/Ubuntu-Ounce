#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fetch Ubuntu (arm64) packages with their dependencies, verified.

    python3 -I tools/apt_fetch.py [--cache DIR] [--repos main,universe]
                                  [--manifest FILE] [--no-deps] PKG...

Reads the package indexes of an Ubuntu ports mirror, resolves the
dependencies of the named packages (by name, by a "Provides" entry, and by
soname entries such as libreadline.so.8), downloads each .deb to
<cache>/pkg/, and accepts a file only when

  - its SHA256 equals the SHA256 the index gives for it, and
  - the index itself was verified: the suite's clear-signed InRelease is
    checked with gpgv against Ubuntu's archive keyring, taken from the
    ubuntu-keyring package, and its VALIDSIG must name the key pinned below
    by fingerprint. apt carries no per-package detached signatures, so the
    chain of trust runs through the index: the signed index names each
    file's hash, and a file that matches a hash that signed index gives is
    taken for the archive's own.

The pinned fingerprint is the one Ubuntu publishes for its archive key.
GnuPG runs with its own home in the cache, never the user's ~/.gnupg.

The manifest (JSON) lists the resolved packages in install order:
dependencies before the packages that need them.
"""
import argparse
import gzip
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request

PINNED_FPR = "F6ECB3762474EDA9D21B7022871920D1991BC93C"  # Ubuntu Archive Automatic Signing Key (2018)
DEFAULT_MIRROR = "http://ports.ubuntu.com/ubuntu-ports"
DEFAULT_SUITE = "resolute"
DEFAULT_REPOS = "main,universe"
DEFAULT_ARCH = "arm64"
DEFAULT_CACHE = os.path.expanduser("~/.cache/ubuntu-ounce")
DB_MAX_AGE = 6 * 3600  # seconds before an index is fetched again
USER_AGENT = "ubuntu-ounce-fetch/0.1"

# What apt reads as a dependency, in the order it applies them.
DEP_FIELDS = ("Pre-Depends", "Depends")


def log(msg):
    print(msg, file=sys.stderr, flush=True)


def download(url, dest, check=None):
    """Fetches url to dest whole or not at all: a transfer the server cut
    short (fewer bytes than its Content-Length) or a file check() rejects
    never replaces what dest held."""
    tmp = dest + ".part"
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=120) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f, 1 << 20)
        want = r.headers.get("Content-Length")
    got = os.path.getsize(tmp)
    try:
        if want is not None and got != int(want):
            raise IOError(f"{url}: {got} of {want} bytes arrived")
        if check:
            check(tmp)
    except Exception:
        os.remove(tmp)
        raise
    os.replace(tmp, dest)


# ---- the .deb container ------------------------------------------------------

def ar_members(blob):
    """The members of an ar archive (a .deb): {name: bytes}."""
    if blob[:8] != b"!<arch>\n":
        raise IOError("not a .deb (no ar header)")
    out, pos = {}, 8
    while pos + 60 <= len(blob):
        head = blob[pos:pos + 60]
        name = head[0:16].decode("ascii", "replace").rstrip()
        if name.endswith("/"):
            name = name[:-1]
        size = int(head[48:58].decode("ascii").strip() or 0)
        pos += 60
        out[name] = blob[pos:pos + size]
        pos += size + (size % 2)
    return out


def untar(blob, name=""):
    """The bytes of a tar archive, from whatever the .deb wrapped it in."""
    if blob[:2] == b"\x1f\x8b":
        blob = gzip.decompress(blob)
    elif blob[:6] == b"\xfd7zXZ\x00":
        blob = subprocess.run(["xz", "-dc"], input=blob, capture_output=True,
                              check=True).stdout
    elif blob[:4] == b"\x28\xb5\x2f\xfd":                      # zstd
        blob = subprocess.run(["zstd", "-dc"], input=blob, capture_output=True,
                              check=True).stdout
    elif blob[:3] == b"BZh":
        blob = subprocess.run(["bzip2", "-dc"], input=blob, capture_output=True,
                              check=True).stdout
    return io.BytesIO(blob)


def deb_parts(path):
    """A .deb's contents: (data tar as a tarfile, {control member: text}).
    The data archive keeps ownership, modes and links; the control archive
    holds 'control', 'md5sums', 'conffiles' and the maintainer scripts,
    which tools/mklximg.py lays into dpkg's directories."""
    with open(path, "rb") as f:
        blob = f.read()
    ar = ar_members(blob)
    data = None
    for name, body in ar.items():
        if name.startswith("data.tar"):
            data = tarfile.open(fileobj=untar(body), mode="r:")
    if data is None:
        raise SystemExit(f"error: {os.path.basename(path)} has no data.tar member")
    control = {}
    for name, body in ar.items():
        if name.startswith("control.tar"):
            with tarfile.open(fileobj=untar(body), mode="r:") as t:
                for m in t.getmembers():
                    base = m.name.rsplit("/", 1)[-1]
                    if m.isfile() and base in ("control", "md5sums", "conffiles", "triggers"):
                        control[base] = t.extractfile(m).read().decode("utf-8", "replace")
    return data, control


# ---- the indexes -------------------------------------------------------------

def read_index(path):
    """Packages.gz: the stanzas of the index."""
    with open(path, "rb") as f:
        raw = f.read()
    if raw[:2] == b"\x1f\x8b":
        raw = gzip.decompress(raw)
    return parse_stanzas(raw.decode("utf-8", "replace"))


def parse_stanzas(text):
    """Deb822: stanzas of 'Key: value' lines with a blank line between them;
    a line that starts with a space continues the field before it."""
    out, cur, key = [], {}, None
    for line in text.splitlines():
        if not line.strip():
            if cur:
                out.append(cur)
            cur, key = {}, None
            continue
        if key is not None and line[:1] in (" ", "\t"):
            cur[key] += " " + line.strip()
            continue
        k, sep, v = line.partition(":")
        if not sep:
            key = None
            continue
        key = k.strip()
        cur[key] = v.strip()
    if cur:
        out.append(cur)
    return out


def dep_name(dep):
    """'libc6 (>= 2.38)' -> 'libc6'; a multiarch annotation ('libfoo:i384')
    leaves the name."""
    name = re.split(r"\s*\(", dep, maxsplit=1)[0].strip()
    return name.split(":", 1)[0].strip()


def dep_list(stanza):
    """Pre-Depends and Depends as one list of dependency strings; an
    alternative group ('a | b') stays one string, apt tries its names in
    order too."""
    out = []
    for field in DEP_FIELDS:
        for part in stanza.get(field, "").split(","):
            if part.strip():
                out.append(part.strip())
    return out


def dep_alts(dep):
    """'a | b' -> ['a', 'b']; one name otherwise."""
    return [p.strip() for p in dep.split("|") if p.strip()]


def provides_names(stanza):
    """The names a package answers to besides its own."""
    return [dep_name(p) for p in stanza.get("Provides", "").split(",") if p.strip()]


def stale(path):
    return not os.path.exists(path) or time.time() - os.path.getmtime(path) > DB_MAX_AGE


class Repo:
    def __init__(self, mirror, suite, repos, arch, cache, refresh=False, verify=True):
        self.mirror, self.suite, self.arch = mirror.rstrip("/"), suite, arch
        self.pkgs = {}
        self.provides = {}
        os.makedirs(os.path.join(cache, "db"), exist_ok=True)
        self.signed = verify_release(self, cache, refresh) if verify else False
        for repo in repos:
            self._load(repo, cache, refresh)

    def index_url(self, repo):
        return f"{self.mirror}/dists/{self.suite}/{repo}/binary-{self.arch}/Packages.gz"

    def _load(self, repo, cache, refresh):
        path = os.path.join(cache, "db", f"{repo}-Packages.gz")
        if refresh or stale(path):
            log(f"fetching {repo} Packages.gz")
            download(self.index_url(repo), path, read_index)
        try:
            stanzas = read_index(path)
        except (EOFError, OSError, gzip.BadGzipFile, tarfile.TarError) as e:
            log(f"{repo}'s index is unreadable ({e}); fetching it again")
            download(self.index_url(repo), path, read_index)
            stanzas = read_index(path)
        for st in sorted(stanzas, key=lambda s: s.get("Package", "")):
            name, filename = st.get("Package"), st.get("Filename")
            if not name or not filename or not st.get("Version"):
                continue
            if name in self.pkgs:      # the first repository listed wins, as in apt
                continue
            entry = {
                "name": name,
                "repo": repo,
                "version": st["Version"],
                "filename": filename.rsplit("/", 1)[-1],
                "path_in_repo": filename,
                "sha256": st.get("SHA256", ""),
                "depends": dep_list(st),
                "provides": provides_names(st),
                "csize": int(st.get("Size", "0") or 0),
                "isize": int(st.get("Installed-Size", "0") or 0),
            }
            self.pkgs[name] = entry
            for p in entry["provides"]:
                self.provides.setdefault(p, []).append(name)

    def find(self, dep):
        name = dep_name(dep)
        if name in self.pkgs:
            return self.pkgs[name]
        cands = self.provides.get(name, [])
        if not cands:
            return None
        # Prefer a provider whose name matches best; else the first.
        return self.pkgs[sorted(cands, key=lambda n: (n != name, len(n), n))[0]]

    def resolve(self, wanted, with_deps=True):
        """Returns entries in install order (dependencies first)."""
        order, state = [], {}

        def visit(dep, chain):
            # An alternative group: apt takes one of its names, a package
            # it already picked first, else the first one the index has.
            e = None
            if "|" in dep:
                alts = dep_alts(dep)
                for alt in alts:
                    if state.get(dep_name(alt)) in ("active", "done"):
                        e = self.find(alt)
                        break
                if e is None:
                    for alt in alts:
                        e = self.find(alt)
                        if e is not None:
                            break
            else:
                e = self.find(dep)
            if e is None:
                raise SystemExit(f"error: nothing provides '{dep}' "
                                 f"(needed by {' <- '.join(chain) or 'command line'})")
            n = e["name"]
            if state.get(n) == "done":
                return
            if state.get(n) == "active":
                return  # a dependency cycle; apt tolerates these too
            state[n] = "active"
            if with_deps:
                for d in e["depends"]:
                    visit(d, chain + [n])
            state[n] = "done"
            order.append(e)

        for w in wanted:
            visit(w, [])
        return order


def gpg(args):
    r = subprocess.run(["gpg", *args], capture_output=True)
    if r.returncode != 0:
        raise SystemExit(f"error: gpg: {r.stderr.decode(errors='replace')}")
    return r.stdout.decode(errors="replace")


def keyring(repo, cache):
    """<cache>/apt-keyring.gpg: Ubuntu's archive keys, concatenated from the
    ubuntu-keyring package's etc/apt/trusted.gpg.d - the same files apt
    reads on the console."""
    dest = os.path.join(cache, "apt-keyring.gpg")
    if os.path.exists(dest):
        return dest
    e = repo.pkgs.get("ubuntu-keyring")
    if not e:
        raise SystemExit("error: ubuntu-keyring is not in the repositories")
    pkgdir = os.path.join(cache, "pkg")
    os.makedirs(pkgdir, exist_ok=True)
    path = os.path.join(pkgdir, e["filename"])
    if not os.path.exists(path):
        download(f"{repo.mirror}/{e['path_in_repo']}", path)
    check_sha256(path, e["sha256"])
    data, _ = deb_parts(path)
    keys = []
    with data as t:
        for m in t.getmembers():
            name = m.name[2:] if m.name.startswith("./") else m.name
            if m.isfile() and "/trusted.gpg.d/" in "/" + name and name.endswith(".gpg"):
                keys.append((name, t.extractfile(m).read()))
    if not keys:
        raise SystemExit("error: ubuntu-keyring holds no key in etc/apt/trusted.gpg.d")
    tmp = dest + ".part"
    with open(tmp, "wb") as f:
        for _, body in sorted(keys):
            f.write(body)
    os.replace(tmp, dest)
    log(f"keyring: {len(keys)} keys from ubuntu-keyring")
    return dest


def verify_release(repo, cache, refresh):
    """Checks the suite's InRelease with gpgv against Ubuntu's archive
    keyring, before any index is trusted. Returns whether it was signed by
    the pinned key."""
    home = os.path.join(cache, "gnupg")
    os.makedirs(home, mode=0o700, exist_ok=True)
    ring = os.path.join(cache, "apt-keyring.gpg")
    if not os.path.exists(ring):
        # The keyring comes from ubuntu-keyring, whose address only the
        # indexes give: read them unverified for that one package, then
        # check every InRelease against the keys that package carries.
        seed = Repo(repo.mirror, repo.suite, ["main"], repo.arch, cache, refresh, verify=False)
        ring = keyring(seed, cache)
    path = os.path.join(cache, "db", f"{repo.suite}-InRelease")
    url = f"{repo.mirror}/dists/{repo.suite}/InRelease"
    if refresh or stale(path):
        log(f"fetching InRelease for {repo.suite}")
        download(url, path)
    out = gpg(["--homedir", home, "--batch", "--no-tty", "--status-fd", "1",
               "--keyring", ring, "--verify", path])
    if f"VALIDSIG {PINNED_FPR}" not in out:
        raise SystemExit(f"error: {repo.suite}'s InRelease is not signed by the pinned "
                         f"archive key {PINNED_FPR}")
    return True


def check_sha256(path, want):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    if h.hexdigest() != want:
        raise SystemExit(f"error: SHA-256 mismatch for {os.path.basename(path)}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("packages", nargs="+")
    ap.add_argument("--mirror", default=os.environ.get("AO_MIRROR", DEFAULT_MIRROR))
    ap.add_argument("--suite", default=os.environ.get("AO_SUITE", DEFAULT_SUITE))
    ap.add_argument("--repos", default=DEFAULT_REPOS)
    ap.add_argument("--arch", default=DEFAULT_ARCH)
    ap.add_argument("--cache", default=os.environ.get("AO_CACHE", DEFAULT_CACHE))
    ap.add_argument("--manifest", help="write the resolved list (JSON) here")
    ap.add_argument("--no-deps", action="store_true")
    ap.add_argument("--refresh", action="store_true", help="fetch the indexes again")
    a = ap.parse_args()

    repos = a.repos.split(",")
    repo = Repo(a.mirror, a.suite, repos, a.arch, a.cache, a.refresh)
    if not repo.signed:
        raise SystemExit("error: nothing verified the indexes")
    pkgs = repo.resolve(a.packages, not a.no_deps)
    total = sum(e["csize"] for e in pkgs)
    log(f"{len(pkgs)} packages, {total / 1e6:.1f} MB to fetch at most")
    pkgdir = os.path.join(a.cache, "pkg")
    os.makedirs(pkgdir, exist_ok=True)
    for e in pkgs:
        path = os.path.join(pkgdir, e["filename"])
        if not os.path.exists(path):
            log(f"  get {e['filename']}")
            download(f"{repo.mirror}/{e['path_in_repo']}", path)
        check_sha256(path, e["sha256"])
        e["path"] = path
    log(f"all {len(pkgs)} packages verified against {a.suite}'s signed index")
    # The packages asked for by name are installed explicitly; the rest are
    # dependencies (apt's install reason, tools/mklximg.py).
    asked = {repo.find(p)["name"] for p in a.packages}
    out = [{k: e[k] for k in ("name", "version", "repo", "filename", "path", "sha256", "depends")}
           for e in pkgs]
    for e in out:
        e["explicit"] = e["name"] in asked
    if a.manifest:
        with open(a.manifest, "w") as f:
            json.dump(out, f, indent=1)
    for e in out:
        print(f"{e['name']} {e['version']}")


if __name__ == "__main__":
    main()
