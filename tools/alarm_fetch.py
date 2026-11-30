#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Fetch Arch Linux ARM (aarch64) packages with their dependencies, verified.

    python3 -I tools/alarm_fetch.py [--cache DIR] [--repos core,extra,alarm]
                                    [--manifest FILE] [--no-deps] PKG...

Reads the repository databases from an Arch Linux ARM mirror, resolves the
dependencies of the named packages (by name, by a "provides" entry, and by
soname entries such as libreadline.so=8-64), downloads each package to
<cache>/pkg/, and accepts a file only when

  - its SHA-256 equals the database's %SHA256SUM%, and
  - its detached signature (the database's %PGPSIG%) verifies with gpgv
    against the Arch Linux ARM build key, pinned below by fingerprint.

The key comes from the archlinuxarm-keyring package. It is used only when its
fingerprint equals PINNED_FPR, which archlinuxarm.org publishes over HTTPS
(https://archlinuxarm.org/about/package-signing, "Package Signing Keys").
GnuPG runs with its own home in the cache, never the user's ~/.gnupg.

The manifest (JSON) lists the resolved packages in install order:
dependencies before the packages that need them.
"""
import argparse
import base64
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

PINNED_FPR = "68B3537F39A313B3E574D06777193F152BDBE6A6"  # Arch Linux ARM Build System
DEFAULT_MIRROR = "http://mirror.archlinuxarm.org/aarch64"
DEFAULT_CACHE = os.path.expanduser("~/.cache/arch-ounce")
DB_MAX_AGE = 6 * 3600  # seconds before a repository database is fetched again
USER_AGENT = "arch-ounce-fetch/0.1"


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


def read_db(path):
    """A repository database: {package directory: fields of desc and depends}."""
    fields = {}
    with tarfile.open(path, "r:*") as t:
        for m in t.getmembers():
            base = os.path.basename(m.name)
            if m.isfile() and base in ("desc", "depends"):
                d = parse_desc(t.extractfile(m).read().decode("utf-8", "replace"))
                fields.setdefault(os.path.dirname(m.name), {}).update(d)
    return fields


def parse_desc(text):
    """Parses a pacman 'desc' file into {FIELD: [lines]}."""
    out, key = {}, None
    for line in text.splitlines():
        m = re.fullmatch(r"%([A-Z0-9]+)%", line)
        if m:
            key = m.group(1)
            out[key] = []
        elif line and key:
            out[key].append(line)
    return out


def dep_name(dep):
    """'glibc>=2.40' -> 'glibc'; 'libreadline.so=8-64' -> 'libreadline.so'."""
    return re.split(r"[<>=]", dep, maxsplit=1)[0].strip()


class Repo:
    def __init__(self, mirror, repos, cache, refresh=False):
        self.mirror, self.cache = mirror.rstrip("/"), cache
        self.pkgs = {}      # name -> entry
        self.provides = {}  # provided name -> [package names]
        os.makedirs(os.path.join(cache, "db"), exist_ok=True)
        for repo in repos:
            self._load(repo, refresh)

    def _load(self, repo, refresh):
        path = os.path.join(self.cache, "db", repo + ".db")
        stale = not os.path.exists(path) or time.time() - os.path.getmtime(path) > DB_MAX_AGE
        url = f"{self.mirror}/{repo}/{repo}.db"
        if refresh or stale:
            log(f"fetching {repo}.db")
            download(url, path, read_db)
        # Each package is a directory with a 'desc' file and, in the older
        # layout that Arch Linux ARM still uses, a 'depends' file beside it.
        try:
            fields = read_db(path)
        except (EOFError, OSError, tarfile.TarError) as e:
            log(f"{repo}.db is unreadable ({e}); fetching it again")
            download(url, path, read_db)
            fields = read_db(path)
        for pkgdir in sorted(fields):
            d = fields[pkgdir]
            name = d["NAME"][0]
            if name in self.pkgs:  # the first repository listed wins, as in pacman
                continue
            entry = {
                "name": name,
                "repo": repo,
                "version": d["VERSION"][0],
                "filename": d["FILENAME"][0],
                "sha256": d["SHA256SUM"][0],
                "pgpsig": "".join(d.get("PGPSIG", [])),
                "depends": d.get("DEPENDS", []),
                "provides": d.get("PROVIDES", []),
                "csize": int(d.get("CSIZE", ["0"])[0]),
                "isize": int(d.get("ISIZE", ["0"])[0]),
            }
            self.pkgs[name] = entry
            for p in entry["provides"]:
                self.provides.setdefault(dep_name(p), []).append(name)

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
            e = self.find(dep)
            if e is None:
                raise SystemExit(f"error: nothing provides '{dep}' (needed by {' <- '.join(chain) or 'command line'})")
            n = e["name"]
            if state.get(n) == "done":
                return
            if state.get(n) == "active":
                return  # a dependency cycle; pacman tolerates these too
            state[n] = "active"
            if with_deps:
                for d in e["depends"]:
                    visit(d, chain + [n])
            state[n] = "done"
            order.append(e)

        for w in wanted:
            visit(w, [])
        return order


class Verifier:
    """gpgv against the pinned Arch Linux ARM build key."""

    def __init__(self, repo, cache):
        self.home = os.path.join(cache, "gnupg")
        self.keyring = os.path.join(cache, "alarm-build-key.gpg")
        os.makedirs(self.home, mode=0o700, exist_ok=True)
        if not os.path.exists(self.keyring):
            self._bootstrap(repo, cache)

    def _gpg(self, *args, **kw):
        return subprocess.run(["gpg", "--homedir", self.home, "--batch", "--no-tty", *args],
                              capture_output=True, check=True, **kw)

    def _bootstrap(self, repo, cache):
        e = repo.pkgs.get("archlinuxarm-keyring")
        if not e:
            raise SystemExit("error: archlinuxarm-keyring is not in the repositories")
        path = os.path.join(cache, "pkg", e["filename"])
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if not os.path.exists(path):
            download(f"{repo.mirror}/{e['repo']}/{e['filename']}", path)
        check_sha256(path, e["sha256"])
        with tarfile.open(path, "r:*") as t:
            m = t.getmember("usr/share/pacman/keyrings/archlinuxarm.gpg")
            keys = t.extractfile(m).read()
        self._gpg("--import", input=keys)
        out = self._gpg("--with-colons", "--fingerprint", "--list-keys").stdout.decode()
        fprs = re.findall(r"^fpr:+([0-9A-F]{40}):", out, re.M)
        if PINNED_FPR not in fprs:
            raise SystemExit(f"error: the keyring package lacks the pinned key {PINNED_FPR}")
        exported = self._gpg("--export", PINNED_FPR).stdout
        tmp = self.keyring + ".part"
        with open(tmp, "wb") as f:
            f.write(exported)
        os.replace(tmp, self.keyring)
        # The keyring package itself must verify with the key it carries.
        self.verify(path, e["pgpsig"])
        log(f"trusting {PINNED_FPR} (Arch Linux ARM Build System)")

    def verify(self, path, pgpsig_b64):
        if not pgpsig_b64:
            raise SystemExit(f"error: {os.path.basename(path)} has no signature in the database")
        sig = path + ".sig"
        with open(sig, "wb") as f:
            f.write(base64.b64decode(pgpsig_b64))
        r = subprocess.run(["gpgv", "--homedir", self.home, "--status-fd", "1",
                            "--keyring", os.path.abspath(self.keyring), sig, path],
                           capture_output=True)
        status = r.stdout.decode(errors="replace")
        if r.returncode != 0 or f"VALIDSIG {PINNED_FPR}" not in status:
            raise SystemExit(f"error: bad signature on {os.path.basename(path)}:\n{status}{r.stderr.decode(errors='replace')}")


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
    ap.add_argument("--mirror", default=DEFAULT_MIRROR)
    ap.add_argument("--repos", default="core,extra,alarm")
    ap.add_argument("--cache", default=DEFAULT_CACHE)
    ap.add_argument("--manifest", help="write the resolved list (JSON) here")
    ap.add_argument("--no-deps", action="store_true")
    ap.add_argument("--refresh", action="store_true", help="fetch the databases again")
    a = ap.parse_args()

    repo = Repo(a.mirror, a.repos.split(","), a.cache, a.refresh)
    pkgs = repo.resolve(a.packages, not a.no_deps)
    total = sum(e["csize"] for e in pkgs)
    log(f"{len(pkgs)} packages, {total / 1e6:.1f} MB to fetch at most")
    ver = Verifier(repo, a.cache)
    pkgdir = os.path.join(a.cache, "pkg")
    os.makedirs(pkgdir, exist_ok=True)
    for e in pkgs:
        path = os.path.join(pkgdir, e["filename"])
        if not os.path.exists(path):
            log(f"  get {e['filename']}")
            download(f"{repo.mirror}/{e['repo']}/{e['filename']}", path)
        check_sha256(path, e["sha256"])
        ver.verify(path, e["pgpsig"])
        e["path"] = path
    log(f"all {len(pkgs)} packages verified")
    # The packages asked for by name are installed explicitly; the rest are
    # dependencies (pacman's install reason, tools/mklximg.py).
    asked = {repo.find(p)["name"] for p in a.packages}
    out = [{k: e[k] for k in ("name", "version", "repo", "filename", "path", "sha256", "depends")} for e in pkgs]
    for e in out:
        e["explicit"] = e["name"] in asked
    if a.manifest:
        with open(a.manifest, "w") as f:
            json.dump(out, f, indent=1)
    for e in out:
        print(f"{e['name']} {e['version']}")


if __name__ == "__main__":
    main()
