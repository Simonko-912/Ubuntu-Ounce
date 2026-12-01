#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run apt's install-time steps in an lximg image, and keep what they make.

    python3 -I tools/run-hooks.py [--loader BIN] [--limit SECONDS]
                                  [--work DIR] IMAGE [-o OUT]

tools/mklximg.py lays the packages out without running anything in them, so
what apt's install-time steps make after an installation is missing: the
MIME database, GSettings' compiled schemas, GIO's module cache, GTK 3's
input method cache, the icon themes' caches, fontconfig's configuration
links and font caches, the desktop file database, ldconfig's cache, the CA
certificate stores. GTK programs fail without them. apt has no hook files:
its steps come from three places, and this collects them the way apt
would, then runs them inside the image under the PC loader (qemu-aarch64
with --loader: AO_BIN, else build/host/ubuntu-ounce-host), once, as after
installing every package in the image into an empty root:

  - Each package's control archive carries a `triggers` member: lines
    'interest(-noawait|-noawait)' naming a directory. TRIGGERS maps every
    directory some package shows interest in to the command that updates
    what lives there (the same pairing dpkg's activate step makes). One
    command per directory, run once, whatever the number of packages that
    asked for it.
  - apt's own steps: the DPkg::Post-Invoke values of the image's
    /etc/apt/apt.conf.d/*. And the CA store: update-ca-certificates,
    which the ca-certificates package registers there.
  - ldconfig last, as dpkg runs it after every transaction.
  - Hooks that act on a running systemd, udev, D-Bus or kernel, or make
    what only those read, are skipped (SKIP says why for each).
  - Each step has a time limit (--limit, AO_HOOK_LIMIT, 300 s), after which
    it is killed with everything it started. One that fails is reported and
    the others go on. When the loader itself dies or hangs in a step, the
    steps run again from the start without that one.
  - Then what the hooks made under /usr, /etc and /var comes back to the PC
    as a tar archive (the host folder at /mnt/sd keeps no symlinks, owners
    or modes): every path whose own times are newer than the hooks' start,
    and every path that names another inode than it did before them, which
    takes in what a folder they moved holds, whatever its times. With it
    comes a list of every path left there (type, mode, owner, size, time,
    inode, link target). What they changed elsewhere is named in the
    output, not kept (/tmp and /run hold only what lives while the system
    runs, and /dev, /proc, /sys and /mnt are the loader's).

That is laid over the image (owners, modes, times and links as the steps
left them, times after that SOURCE_DATE_EPOCH brought back to it; what they
deleted is taken out) and checked against the list, path for path. Nothing
is kept unless the guest's list of the paths before the steps is the
image's own (the loader showed it all), and a list at the end that lacks
more than MAX_DELETED of the image's paths, inodes and all, is taken for a
broken one. The image is written again (over IMAGE unless -o) once a copy
read back holds all of it. Each step that runs gets a line in the output.

The exit status is 0 when the steps' work is laid over (a step that fails
is reported, as apt reports it, and the others' work kept), or when no
step has anything to run here, which leaves the image as it was. It is 1,
and OUT is not written, when steps should run but cannot (no qemu-aarch64,
no loader, or an image without the programs GUEST_NEEDS names), when what
they made cannot be packed up, or when the result does not check out: an
image without the hooks' caches is then made only on purpose
(tools/build-rootfs.sh with AO_HOOKS=0).
"""
import argparse
import functools
import hashlib
import mmap
import os
import re
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time

# The sibling tools (mklximg's tree and writer, apt_fetch's parsers of
# dpkg's files): python3 -I leaves the script's own directory off
# sys.path. Nor does it imply -B, and importing them must not write
# tools/__pycache__ into the source tree at every build.
HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, HERE)
import mklximg  # noqa: E402
from apt_fetch import dep_name, parse_stanzas  # noqa: E402

DEFAULT_LOADER = os.path.join(os.path.dirname(HERE), "build/host/ubuntu-ounce-host")
# dpkg's own trigger areas, lowest priority first: the distribution's hooks
# live under usr, the local admin's under etc (dpkg --assert-support-predepends
# reads its directories the same way).
SYSTEM_HOOKS = "usr/share/debianutils"
DEFAULT_HOOKDIR = "etc/apt/apt.conf.d"
# Where the steps leave their work. /run and /tmp hold only what lives
# while the system runs, and /dev, /proc and /sys are the loader's own.
TREES = ("usr", "etc", "var")
# What the loader writes itself when it starts: /etc/resolv.conf, with the
# PC's DNS servers (which also gives /etc a new time). It is not the steps'
# work, and the image keeps its own. (The guest's find commands leave it out
# by name too.)
LOADERS = {"etc/resolv.conf"}
# Seconds past a step's limit before the PC stops the loader. The guest's
# SIGKILL takes effect at the hook's next system call, so one that computes
# without making any outlives its limit there.
GRACE = 60
CAPTURE_LIMIT = 900   # seconds for packing up what the steps made
EXIT_LIMIT = 30       # seconds for the loader to end after that
# More of the image's paths gone than this, each counted (all that a folder
# held too), means a broken list of paths, not steps: no step deletes that
# much. A path counts as gone when the list at the end has neither it nor
# its inode, so a folder a step moves does not count, however big.
MAX_DELETED = 1000
SHOWN = 12            # paths named at most in each of the output's lists

# Steps that would do nothing useful here: each acts on a running systemd,
# udev, D-Bus or kernel (the helpers skip those themselves in a chroot,
# which is what systemd-detect-virt calls the loader), or makes what only
# those read. systemd-sysusers and systemd-tmpfiles are not here: accounts
# and directories matter without systemd.
SKIP = {
    "systemd-binfmt": "registers binary formats with the running kernel",
    "systemd-catalog": "journalctl's message catalog; no journal is kept here",
    "udev-hwdb": "udev's hardware database; no udev runs here",
    "sysctl": "applies kernel settings; there is no kernel to take them",
    "systemctl-daemon-reload": "reloads a running systemd",
    "udev-reload": "reloads a running udev",
    "depmod": "kernel modules' dependencies; there are no kernel modules here",
    "dbus-reload": "reloads a running system bus",
}

# dpkg's trigger interests, as the packages' control archives state them,
# with the command that updates what lives under the watched directory (the
# pairing dpkg's activate step and Ubuntu's hook packages make). A directory
# some package shows interest in in this image runs its command once.
TRIGGERS = {
    "/usr/share/glib-2.0/schemas": ["glib-compile-schemas", "/usr/share/glib-2.0/schemas"],
    "/usr/share/mime/packages": ["update-mime-database", "/usr/share/mime"],
    "/usr/share/man": ["mandb", "-q"],
    "/usr/share/icons": ["gtk-update-icon-cache", "-q", "-f", "/usr/share/icons/hicolor"],
    "/etc/fonts": ["fc-cache", "-f"],
    "/usr/lib/imlib2": ["ldconfig"],
    "/usr/share/fonts": ["fc-cache", "-f"],
}

# The guest's side: run-hooks.py writes it to /mnt/sd/hooks.sh with a "run"
# line per hook between these two. Progress goes to /mnt/sd/status a line at
# a time, so the PC can follow it and knows, if the loader dies, which hook
# it died in. The lists go to /mnt/sd too, out of the hooks' way.
GUEST_HEAD = r'''# Written by tools/run-hooks.py: pacman's PostTransaction hooks.
cd / || exit 1
umask 022
S=/mnt/sd
T=/tmp/ao-hooks
mkdir -p "$T" || exit 1
# What the hooks create or change is newer than this mark. The loader's
# times are whole seconds, so the hooks start in the next one.
touch "$T/mark" && sleep 1.1 || exit 1
# The inode at each path before the hooks. A path that names another one
# at the end (a new name, or anything in a folder a hook moved) is taken
# then even when its own times are older than the mark: renaming a folder
# gives the folder a new time, but not what is in it.
find usr etc var ! -path etc/resolv.conf -printf '%i %p\0' > "$S/before" || exit 1
changed() {   # changed MARK FIND-ACTION...
    find usr etc var \( -newer "$1" -o -cnewer "$1" \) ! -path etc/resolv.conf "${@:2}"
}
run() {   # run N LIMIT STDIN PROGRAM ARGS...
    n=$1 limit=$2 in=$3
    shift 3
    touch "$T/mark-$n" && sleep 1.1
    echo "start $n" >> "$S/status"
    t0=$(date +%s)
    # A session of its own, so that a hook past its limit goes with
    # everything it started. No signal handler runs in the loader (nor
    # would timeout's), but SIGKILL's default action does, at the hook's
    # next system call.
    setsid "$@" < "$in" > "$S/out-$n" 2>&1 &
    pid=$!
    sleep "$limit" &
    dog=$!
    wait -n -p first "$pid" "$dog"
    st=$?
    if [ "$first" = "$dog" ]; then
        kill -KILL -- -"$pid" 2>/dev/null
        kill -KILL "$pid" 2>/dev/null
        wait "$pid"
        st=timeout
    else
        kill -KILL "$dog" 2>/dev/null
        wait "$dog" 2>/dev/null
    fi
    echo "end $n $st $(( $(date +%s) - t0 )) $(changed "$T/mark-$n" -printf . | wc -c)" >> "$S/status"
}
'''

# The programs the guest's side runs, in the image's /usr/bin.
GUEST_NEEDS = ("bash", "comm", "cut", "date", "find", "mkdir", "setsid", "sleep", "sort", "tar", "touch", "wc")

GUEST_TAIL = r'''# What the hooks made, as a tar archive (the card keeps no symlinks, owners
# or modes), and every path left, which shows what they deleted and what
# the image has to hold in the end. What they left running goes first, so
# that nothing changes meanwhile. Each step's exit status goes to the PC.
echo capture >> "$S/status"
kill -KILL -1 2>/dev/null
sleep 1
set -o pipefail
# One pass for three lists: every path with its type, mode, owner, size,
# time, inode and link target; each path's inode, as before the hooks; and
# the paths whose own times are newer than the mark.
find usr etc var -fprintf "$S/paths" '%y %#m %U %G %s %T@ %i %p\0%l\0' \
    ! -path etc/resolv.conf -fprintf "$T/after" '%i %p\0' \
    \( -newer "$T/mark" -o -cnewer "$T/mark" \) -fprint0 "$T/newer"
list=$?
# The newer paths and those with another inode than before, in byte order,
# in which a folder comes before what is in it.
LC_ALL=C sort -z -o "$T/before" "$S/before" &&
    LC_ALL=C sort -z -o "$T/after" "$T/after" &&
    LC_ALL=C comm -z -13 "$T/before" "$T/after" | cut -z -d ' ' -f 2- > "$T/moved" &&
    LC_ALL=C sort -z -u -o "$T/changed" "$T/newer" "$T/moved"
pick=$?
tar --create --no-recursion --null --no-unquote --numeric-owner --format=gnu \
    --file="$S/changes.tar" --files-from="$T/changed" 2> "$S/tar.err"
t=$?
# Changes anywhere else are named, not kept. /tmp and /run hold only what
# lives while the system runs, and /dev, /proc, /sys and /mnt are the
# loader's own.
find / -mindepth 1 \( -path /usr -o -path /etc -o -path /var -o -path /tmp -o -path /run -o -path /dev \
    -o -path /proc -o -path /sys -o -path /mnt \) -prune -o \( -newer "$T/mark" -o -cnewer "$T/mark" \) \
    -print0 > "$S/elsewhere"
echo "done $t $list $pick $?" >> "$S/status"
'''


def log(msg):
    print(msg, file=sys.stderr, flush=True)


class Stop(BaseException):
    """SIGTERM or SIGHUP, raised wherever the program is, so that the loader
    is stopped and the work folder and a half-written image are removed,
    as on ^C."""


def stop(signum, frame):
    raise Stop(signum)


def fail(why):
    """Ends the step with exit status 1, OUT not written: hooks fire, and an
    image without their work (GTK programs fail on it) is not what the
    build was asked for."""
    log(f"error: hooks: {why}")
    log("hooks: nothing laid over the image; tools/build-rootfs.sh makes one without the hooks' work "
        "when AO_HOOKS=0")
    raise SystemExit(1)


def source_date_epoch():
    """SOURCE_DATE_EPOCH (reproducible-builds.org): None when it is unset or
    empty. A value that is not a whole number of seconds stops the build,
    as the specification asks."""
    value = os.environ.get("SOURCE_DATE_EPOCH", "")
    if not value:
        return None
    if not re.fullmatch(r"[0-9]+", value):
        raise SystemExit(f"error: SOURCE_DATE_EPOCH={value!r} is not a whole number of seconds")
    return int(value)


def names(paths):
    """Paths for the output: the first SHOWN of them, and how many more."""
    more = f" and {len(paths) - SHOWN} more" if len(paths) > SHOWN else ""
    return ", ".join(paths[:SHOWN]) + more


# ---- the image ---------------------------------------------------------------

def read_image(path):
    """An lximg image as mklximg's Tree. Files' contents stay in the mapped
    image (memoryviews into it), so a large image costs only its index."""
    with open(path, "rb") as f:
        img = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if img[:8] != mklximg.MAGIC:
        raise SystemExit(f"error: {path} is not an lximg image")
    _, count, ioff, doff, soff, _, _, root, _ = struct.unpack_from("<IIQQQQQII", img, 8)
    view = memoryview(img)
    nodes, dirs = [None], []
    for i in range(1, count + 1):
        mode, uid, gid, _, size, mtime, where, _ = struct.unpack_from("<IIIIQqQQ", img, ioff + (i - 1) * 48)
        n = mklximg.Node(mode, uid, gid, mtime)
        if stat.S_ISREG(mode):
            n.data = view[where:where + size]
        elif stat.S_ISLNK(mode):
            n.target = bytes(img[soff + where:soff + where + size])
        elif stat.S_ISDIR(mode):
            dirs.append((n, where, size))
        else:
            n.rdev = where
        nodes.append(n)
    # One Node per inode: the names of one inode stay hard links when the
    # tree is written again.
    for n, first, size in dirs:
        for k in range(size):
            no, nl, _, ino, _ = struct.unpack_from("<IHHII", img, doff + (first + k) * 16)
            n.children[img[soff + no:soff + no + nl].decode()] = nodes[ino]
    tree = mklximg.Tree()
    tree.root = nodes[root]
    return tree


def newest_time(tree):
    """The latest modification time of anything in tree."""
    newest, stack = tree.root.mtime, [tree.root]
    while stack:
        for n in stack.pop().children.values():
            newest = max(newest, n.mtime)
            if n.children is not None:
                stack.append(n)
    return newest


def tree_paths(tree):
    """{path: Node} for every path under TREES in tree (each name of an
    inode with several)."""
    out, stack = {}, [(top, tree.root.children.get(top)) for top in TREES]
    while stack:
        path, n = stack.pop()
        if n is None:
            continue
        out[path] = n
        for name, c in (n.children or {}).items():
            stack.append((f"{path}/{name}", c))
    return out


def text(node):
    return bytes(node.data).decode("utf-8", "replace")


# The loader's /dev, which it mounts over the image's (loader/src/vfs.c). Of
# what it holds, only /dev/null matters here: a symbolic link to it masks a
# hook.
DEV_NULL = mklximg.Node(stat.S_IFCHR | 0o666)
DEV_NULL.rdev = (1 << 8) | 3
LOADER_DEV = mklximg.Node(stat.S_IFDIR | 0o755)
LOADER_DEV.children["null"] = DEV_NULL


def _parts(path):
    """The names in path, with '.' kept and a trailing '/' turned into a
    final '.'. Both need what comes before them to be a folder (the kernel
    gives ENOTDIR for 'file/' and 'file/.'), so lookup must see them."""
    parts = [p for p in path.split("/") if p]
    if path.endswith("/") and parts:
        parts.append(".")
    return parts


def lookup(tree, path):
    """Follows path in the image as the kernel would, with the loader's
    /dev (LOADER_DEV) in place of the image's. Returns (the node, or None;
    the path reached, with every symbolic link followed). A missing name,
    or any name after one that is not a folder, gives no node, even when a
    '..' later climbs back out of it: the kernel stops there (ENOENT,
    ENOTDIR). The path then goes on lexically, as realpath -m's does, which
    tells a dangling link from a loop. A link loop gives (None, None)."""
    parts = _parts(path)
    names_, nodes, hops, lost = [], [tree.root], 0, False
    while parts:
        p = parts.pop(0)
        here = nodes[-1]
        if here is None or here.children is None:
            lost = True   # nothing can follow a missing name or a file, not even '..' or '.'
        if p == ".":
            continue
        if p == "..":
            if names_:
                names_.pop()
                nodes.pop()
            continue
        if here is tree.root and p == "dev":
            n = LOADER_DEV
        else:
            n = here.children.get(p) if here is not None and here.children is not None else None
        if n is not None and stat.S_ISLNK(n.mode):
            hops += 1
            if hops > 40:
                return None, None
            target = n.target.decode("utf-8", "surrogateescape")
            if target.startswith("/"):
                names_, nodes = [], [tree.root]
            parts = _parts(target) + parts
            continue
        names_.append(p)
        nodes.append(n)
    return None if lost else nodes[-1], "/".join(names_)


def resolve(tree, path):
    """The node at path in the image, following symlinks, or None."""
    return lookup(tree, path)[0]


def is_file(tree, path):
    """Whether path in the image is a regular file, following symlinks."""
    n = resolve(tree, path)
    return n is not None and stat.S_ISREG(n.mode)


def regular_text(tree, path):
    return text(resolve(tree, path)) if is_file(tree, path) else None


class Package:
    def __init__(self, name, provides, files):
        self.name, self.provides, self.files = name, provides, files


def installed(tree):
    """The packages in pacman's database in the image (mklximg writes it
    from each package's .PKGINFO and file list)."""
    local = tree.get("var/lib/pacman/local")
    pkgs = []
    for entry in sorted(local.children) if local is not None and local.children is not None else []:
        d = local.children[entry]
        if d.children is None or "desc" not in d.children:
            continue
        desc = parse_desc(text(d.children["desc"]))
        files = parse_desc(text(d.children["files"])) if "files" in d.children else {}
        if desc.get("NAME"):
            pkgs.append(Package(desc["NAME"][0], {dep_name(p) for p in desc.get("PROVIDES", [])},
                                files.get("FILES", [])))
    return pkgs


# ---- hooks, as libalpm reads them (hook.c, util.c) ----------------------------

class Hook:
    def __init__(self, name, path):
        self.name, self.path = name, path
        self.triggers = []        # [{"ops": set, "type": str, "targets": [glob]}]
        self.when = self.desc = self.exec = None
        self.depends = []
        self.needs_targets = False
        self.error = None
        self.matches = []


def wordsplit(s):
    """libalpm's _alpm_wordsplit, which splits Exec into the argument
    vector it runs (no shell): words between white space, quotes grouping
    them, and a backslash escaping only a quote character."""
    words, i, n = [], 0, len(s)
    space = " \t\n\v\f\r"
    while True:
        while i < n and s[i] in space:
            i += 1
        if i >= n:
            return words
        word = []
        while i < n and s[i] not in space:
            c = s[i]
            if c in "'\"":
                i += 1
                while i < n and s[i] != c:
                    if s[i] == "\\" and i + 1 < n and s[i + 1] == c:
                        i += 1
                    word.append(s[i])
                    i += 1
                if i >= n:
                    raise ValueError("unbalanced quotes")
                i += 1
            else:
                if c == "\\" and i + 1 < n and s[i + 1] in "'\"":
                    i += 1
                word.append(s[i])
                i += 1
        words.append("".join(word))


def parse_hook(hook, data):
    """_apt-hooks(5): [Trigger] sections (Operation, Type, Target) and an
    [Action] (When, Exec, Description, Depends, NeedsTargets, AbortOnFail).
    A hook pacman would refuse gets hook.error instead. One with no
    [Trigger] at all is valid and never runs (_alpm_hook_validate lets it
    be, as a way to mask a hook of the same name)."""
    section = None
    for no, raw in enumerate(data.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1]
            if section == "Trigger":
                hook.triggers.append({"ops": set(), "type": None, "targets": []})
            elif section != "Action":
                hook.error = f"line {no}: unknown section [{section}]"
                return
            continue
        key, _, value = line.partition("=")
        key, value = key.strip(), value.strip()
        known = True
        if section == "Trigger":
            t = hook.triggers[-1]
            if key == "Operation" and value in ("Install", "Upgrade", "Remove"):
                t["ops"].add(value)
            elif key == "Type" and value in ("Path", "File", "Package"):
                t["type"] = "Path" if value == "File" else value   # File: Path's old name
            elif key == "Target" and value:
                t["targets"].append(value)
            else:
                known = False
        elif section == "Action":
            if key == "When" and value in ("PreTransaction", "PostTransaction"):
                hook.when = value
            elif key == "Description":
                hook.desc = value
            elif key == "Depends" and value:
                hook.depends.append(value)
            elif key == "NeedsTargets":
                hook.needs_targets = True
            elif key == "AbortOnFail":
                pass   # it only lets a PreTransaction hook stop the transaction
            elif key == "Exec":
                try:
                    hook.exec = wordsplit(value) or None
                except ValueError as e:
                    hook.error = f"line {no}: Exec: {e}"
                    return
            else:
                known = False
        else:
            known = False
        if not known:
            hook.error = f"line {no}: invalid {line!r}"
            return
    if not hook.triggers:
        return
    if any(not (t["ops"] and t["type"] and t["targets"]) for t in hook.triggers):
        hook.error = "a [Trigger] without Operation, Type or Target"
    elif not hook.when or not hook.exec:
        hook.error = "no When or Exec"


def hook_dirs(tree):
    """libalpm's hook directories, lowest priority first: the system's,
    then pacman.conf's HookDir (by default /etc/pacman.d/hooks/)."""
    extra, section = [], None
    for line in (regular_text(tree, "etc/pacman.conf") or "").splitlines():
        line = line.strip()
        if line.startswith("[") and line.endswith("]"):
            section = line[1:-1]
        elif section == "options" and not line.startswith("#"):
            key, _, value = line.partition("=")
            if key.strip() == "HookDir":
                extra += value.split()
    return [SYSTEM_HOOKS] + [d.strip("/") for d in extra or [DEFAULT_HOOKDIR]]


def read_hooks(tree):
    """The hooks pacman would use, found as libalpm's _alpm_hook_run finds
    them: the directories from the highest priority down, a name taken by
    the first file of that name that pacman can read and that parses. A
    directory, a dangling link or a file that does not parse leaves the
    name to the next directory down (pacman reports each such file, and so
    does this); a hook with no [Trigger] takes the name and never runs,
    and that is how a symbolic link to /dev/null masks one: it reads as
    an empty file, wherever the link points from. Returns the hooks with
    triggers, sorted as pacman sorts them (by name without .hook; libalpm's
    _alpm_hook_cmp), the names masked, and [(path, why, the hook that has
    the name instead or None)] for the files pacman would skip."""
    taken, skipped = {}, []
    for d in reversed(hook_dirs(tree)):
        node = resolve(tree, d)
        if node is None or node.children is None:
            continue
        for name in sorted(node.children, key=lambda s: s.encode()):
            if len(name) <= len(".hook") or not name.endswith(".hook") or name in taken:
                continue
            hook = Hook(name, f"/{d}/{name}")
            f, where = lookup(tree, f"{d}/{name}")
            # /dev/null, the loader's, reads as an empty file: a mask.
            if f is not DEV_NULL:
                if f is None:
                    skipped.append((hook.path, "a symbolic link to nothing" if where else "a symbolic link loop"))
                    continue
                if f.children is not None:
                    continue   # pacman passes over directories without a word
                if not stat.S_ISREG(f.mode):
                    skipped.append((hook.path, "not a regular file"))
                    continue
                parse_hook(hook, text(f))
                if hook.error:
                    skipped.append((hook.path, hook.error))
                    continue
            taken[name] = hook
    order = sorted(taken.values(), key=lambda h: h.name[:-len(".hook")].encode())
    broken = [(path, why, taken.get(os.path.basename(path))) for path, why in skipped]
    return [h for h in order if h.triggers], [h.name for h in order if not h.triggers], broken


# fnmatch(3)'s character classes, as the inside of a Python set.
CLASSES = {"alpha": "a-zA-Z", "digit": "0-9", "alnum": "a-zA-Z0-9", "upper": "A-Z", "lower": "a-z",
           "space": " \\t\\n\\r\\f\\v", "blank": " \\t", "xdigit": "0-9A-Fa-f", "cntrl": "\\x00-\\x1f\\x7f",
           "punct": "".join("\\" + c for c in "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~"),
           "print": "\\x20-\\x7e", "graph": "\\x21-\\x7e"}
CLASS = re.compile(r"\[:([a-y]*):\]")   # a class only when letters (a to y, as glibc reads them) lead to ":]"
NEVER = re.compile(r"(?!)")


def set_char(c):
    return c if c.isascii() and c.isalnum() else "\\" + c


def bracket(pat, i):
    """A bracket expression from pat[i], just after its '[': (negated, the
    inside of a Python set, the index after its ']'); None when no ']'
    ends it (the '[' is then a plain character), False when glibc finds it
    invalid (the pattern then matches nothing)."""
    n = len(pat)
    neg = i < n and pat[i] in "!^"
    i += neg
    parts, first = [], True
    while i < n:
        c = pat[i]
        if c == "]" and not first:
            return neg, "".join(parts), i + 1
        first = False
        m = CLASS.match(pat, i)   # otherwise the '[' is one of the set's characters
        if m:
            if m.group(1) not in CLASSES:
                return False
            parts.append(CLASSES[m.group(1)])
            i = m.end()
            continue
        m = re.compile(r"\[([.=])(.)\1\]", re.S).match(pat, i)
        if m:   # a collating symbol or equivalence class of one character
            parts.append(set_char(m.group(2)))
            i = m.end()
            continue
        if pat.startswith("[.", i):
            return False   # glibc knows no longer collating symbols ("[=" is then a plain '[')
        if c == "\\" and i + 1 < n:
            i += 1
            c = pat[i]
        i += 1
        if i + 1 == n and pat[i] == "-":
            return False   # a range the pattern's end cuts off
        if i + 1 < n and pat[i] == "-" and pat[i + 1] != "]":
            hi, i = pat[i + 1], i + 2
            if hi == "\\" and i < n:
                hi, i = pat[i], i + 1
            elif hi == "[" and CLASS.match(pat, i - 1):
                return False   # a range that ends in a class
            if c <= hi:        # a reversed range holds nothing
                parts.append(set_char(c) + "-" + set_char(hi))
        else:
            parts.append(set_char(c))
    return None


@functools.lru_cache(maxsize=None)
def glob_re(pat):
    """fnmatch(3) as libalpm calls it, with no flags, as a regular
    expression: '*' and '?' match '/' and a leading '.' too, a backslash
    quotes the next character, and [...] is a bracket expression ('!' or
    '^' first negates it, a ']' first is one of its characters)."""
    out, i, n = [], 0, len(pat)
    while i < n:
        c = pat[i]
        i += 1
        if c == "*":
            out.append(".*")
        elif c == "?":
            out.append(".")
        elif c == "\\":
            if i >= n:
                return NEVER   # glibc: a pattern cannot end in a backslash
            out.append(re.escape(pat[i]))
            i += 1
        elif c == "[":
            b = bracket(pat, i)
            if b is False:
                return NEVER
            if b is None:
                out.append(re.escape(c))
                continue
            neg, inside, i = b
            out.append(f"[{'^' * neg}{inside}]" if inside else "." if neg else "(?!)")
        else:
            out.append(re.escape(c))
    return re.compile("".join(out), re.S)


def alpm_match(patterns, s):
    """_alpm_fnmatch_patterns: the last pattern that matches decides; one
    that starts with '!' excludes."""
    for p in reversed(patterns):
        inverted = p.startswith("!")
        if inverted or p.startswith("\\"):
            p = p[1:]
        if glob_re(p).fullmatch(s):
            return not inverted
    return False


def fires(hook, pkgs):
    """Whether pacman runs hook after installing pkgs into an empty root;
    sets hook.matches (sorted, each once) to what NeedsTargets would feed."""
    matches = set()
    fired = False
    for t in hook.triggers:
        if "Install" not in t["ops"]:
            continue
        if t["type"] == "Package":
            hits = [p.name for p in pkgs if alpm_match(t["targets"], p.name)]
        else:
            hits = [f for p in pkgs for f in p.files if alpm_match(t["targets"], f)]
        fired = fired or bool(hits)
        matches.update(hits)
    hook.matches = sorted(matches, key=lambda s: s.encode())
    return fired


def satisfied(dep, pkgs):
    """Whether an installed package is or provides dep (no hook in Ubuntu's
    packages asks for a version, so none is compared)."""
    name = dep_name(dep)
    return any(p.name == name or name in p.provides for p in pkgs)


def missing_accounts(tree):
    """What sysusers.d asks for that /etc/passwd and /etc/group lack (what
    systemd-sysusers would add)."""
    def names_in(path):
        return {line.split(":", 1)[0] for line in (regular_text(tree, path) or "").splitlines() if line}

    users, groups = names_in("etc/passwd"), names_in("etc/group")
    confs = {}
    for d in ("usr/lib/sysusers.d", "etc/sysusers.d"):   # /etc's override by name
        node = resolve(tree, d)
        for name in node.children if node is not None and node.children is not None else []:
            if name.endswith(".conf"):
                confs[name] = f"{d}/{name}"
    missing = []
    for name in sorted(confs):
        for line in (regular_text(tree, confs[name]) or "").splitlines():
            try:
                f = shlex.split(line, comments=True)
            except ValueError:
                continue
            if len(f) < 2:
                continue
            kind, who = f[0].rstrip("!"), f[1]
            want = []
            if kind == "u":
                want.append(("user", users))
                if len(f) < 3 or ":" not in f[2]:   # uid:group names another group
                    want.append(("group", groups))
            elif kind == "g":
                want.append(("group", groups))
            for what, have in want:
                if who not in have and f"{what} {who}" not in missing:
                    missing.append(f"{what} {who}")
    return missing


# ---- running them in the loader -----------------------------------------------

def read_status(path):
    """The complete lines of the guest's progress file."""
    try:
        with open(path) as f:
            return f.read().split("\n")[:-1]
    except FileNotFoundError:
        return []


def tail(path, lines):
    """The last lines of a file, without terminal colours and without the
    loader's notices of what it set up, which every run starts with."""
    try:
        with open(path, errors="replace") as f:
            out = [re.sub(r"\x1b\[[0-9;:]*m", "", line).rstrip() for line in f]
    except FileNotFoundError:
        return []
    return [line for line in out if line.strip() and not re.match(r"\[ubuntu-ounce\] (hostfs|gfx): ", line)][-lines:]


def run_loader(qemu, loader, image, work, runs, limit, epoch, report, log_path):
    """Runs runs ([(n, hook)]) in one loader, with work/sd at /mnt/sd and
    its output in log_path; the hooks get SOURCE_DATE_EPOCH=epoch unless it
    is None (the loader gives its programs an environment of its own).
    report(n, result) hears of each hook as it ends. Returns (results
    {n: (status, seconds, paths)}, what the guest was doing when the
    loader stopped (a hook's n, "setup", "between" or "capture"; None when
    it got to the end), the capture's exit statuses (tar, the list of
    paths, the choice of what to take, the look elsewhere) or None, the
    loader's exit code, whether the PC had to stop it)."""
    sd = os.path.join(work, "sd")
    shutil.rmtree(sd, ignore_errors=True)
    os.makedirs(sd)
    script = [GUEST_HEAD]
    if epoch is not None:
        script.append(f"export SOURCE_DATE_EPOCH={epoch}\n")
    for n, h in runs:
        stdin = "/dev/null"
        if h.needs_targets:
            with open(os.path.join(sd, f"targets-{n}"), "w") as f:
                f.write("".join(m + "\n" for m in h.matches))
            stdin = f"/mnt/sd/targets-{n}"
        script.append(f"run {n} {limit} {stdin} {' '.join(shlex.quote(a) for a in h.exec)}\n")
    script.append(GUEST_TAIL)
    with open(os.path.join(sd, "hooks.sh"), "w") as f:
        f.write("".join(script))
    # The loader reads AO_* settings (test input, framebuffer dumps, quit
    # timers) that belong to whatever run the caller is part of, not this one.
    env = {k: v for k, v in os.environ.items() if not k.startswith("AO_")}
    # What the guest is doing ("setup" before the first hook, a hook's n,
    # "between" two hooks, "capture", "exit" after it) and since when: each
    # has a time after which the loader counts as stuck.
    allowed = {"setup": 120, "between": 120, "capture": CAPTURE_LIMIT, "exit": EXIT_LIMIT}
    results, running, since, capture, stopped = {}, "setup", time.monotonic(), None, False
    status = os.path.join(sd, "status")
    seen = 0
    with open(log_path, "wb") as lf, subprocess.Popen(
            [qemu, loader, "-d", sd, image, "/usr/bin/bash", "/mnt/sd/hooks.sh"],
            stdin=subprocess.DEVNULL, stdout=lf, stderr=subprocess.STDOUT, env=env) as p:
        try:
            while True:
                code = p.poll()
                lines = read_status(status)
                for line in lines[seen:]:
                    f = line.split() or [""]
                    if f[0] == "start":
                        running = int(f[1])
                    elif f[0] == "end":
                        results[int(f[1])] = (f[2], int(f[3]), int(f[4]))
                        running = "between"
                        report(int(f[1]), results[int(f[1])])
                    elif f[0] == "capture":
                        running = "capture"
                    elif f[0] == "done":
                        capture = tuple(int(x) for x in f[1:])
                        running = "exit"
                    since = time.monotonic()
                seen = len(lines)
                if code is not None:
                    break
                if time.monotonic() - since > allowed.get(running, limit + GRACE):
                    # The hook's own limit did not end it (or the guest's own
                    # work never ends): the loader is stuck.
                    p.kill()
                    code = p.wait()
                    stopped = running != "exit"
                    break
                time.sleep(0.25)
        finally:
            if p.poll() is None:   # an exception or ^C: no loader is left behind
                p.kill()
    return results, None if running == "exit" else running, capture, code, stopped


# ---- what they made, laid over the image --------------------------------------

# find's %y letters, as lximg's types.
KINDS = {"f": stat.S_IFREG, "d": stat.S_IFDIR, "l": stat.S_IFLNK, "c": stat.S_IFCHR, "b": stat.S_IFBLK,
         "p": stat.S_IFIFO}


def read_listing(data):
    """The guest's list of every path left under TREES, from find's
    '%y %#m %U %G %s %T@ %i %p\\0%l\\0': {path: (type letter, mode, uid,
    gid, size, mtime, inode, link target)}."""
    fields = data.split(b"\0")
    if len(fields) % 2 != 1 or fields[-1]:
        raise SystemExit("error: hooks: the guest's list of paths is cut short")
    out = {}
    for rec, link in zip(fields[0:-1:2], fields[1:-1:2]):
        try:
            kind, mode, uid, gid, size, mtime, ino, path = rec.split(b" ", 7)
            out[path.decode("utf-8", "surrogateescape")] = (kind.decode(), int(mode, 8), int(uid), int(gid),
                                                             int(size), int(mtime.split(b".")[0]), int(ino), link)
        except ValueError:
            raise SystemExit(f"error: hooks: a line of the guest's list of paths makes no sense: {rec!r}")
    return out


def read_before(data):
    """The guest's list of the paths under TREES before the hooks ran, from
    find's '%i %p\\0': {path: inode}."""
    if data and not data.endswith(b"\0"):
        raise SystemExit("error: hooks: the guest's list of paths before the hooks is cut short")
    out = {}
    for rec in data.split(b"\0")[:-1]:
        try:
            ino, path = rec.split(b" ", 1)
            out[path.decode("utf-8", "surrogateescape")] = int(ino)
        except ValueError:
            raise SystemExit(f"error: hooks: a line of the guest's list of paths before the hooks makes no "
                             f"sense: {rec!r}")
    return out


def check_lists(tree, before, listing):
    """Why the guest's lists cannot be trusted, or None. The list before
    the hooks must hold exactly the image's paths under TREES (but those
    the loader writes itself): otherwise the loader did not show the hooks
    the whole image, and what they did to the rest is not known. The list
    at the end decides what is taken out of the image, so one that misses
    paths takes them out: past MAX_DELETED of the image's paths gone, each
    counted, it is taken for a broken list. A path is gone when the list
    at the end has neither it nor its inode; a folder a hook moves keeps
    its inodes and those of all it holds, so it is not gone."""
    def shown(paths):
        return names(sorted(("/" + p for p in paths), key=lambda s: s.encode()))

    own, seen = set(tree_paths(tree)) - LOADERS, set(before) - LOADERS
    if own != seen:
        missing, extra = own - seen, seen - own
        return ("the guest's list of the paths before the hooks is not the image's "
                f"({len(missing)} of its paths missing{': ' + shown(missing) if missing else ''}; "
                f"{len(extra)} not in the image{': ' + shown(extra) if extra else ''}): "
                "the loader did not show the hooks the image as it is")
    inodes = {v[6] for v in listing.values()}
    gone = [p for p, ino in before.items() if p not in listing and ino not in inodes and p not in LOADERS]
    if len(gone) > MAX_DELETED:
        return (f"{len(gone)} of the image's paths are gone at the end, inodes and all ({shown(gone)}): "
                f"more than {MAX_DELETED} means that the guest's list of paths is incomplete")
    return None


def lay_over(tree, archive, listing, epoch):
    """Lays the archive's members over tree, with modification times after
    epoch (the SOURCE_DATE_EPOCH main settles on; None: none) brought back
    to it, and takes out what is under TREES in tree but not in listing
    (what the hooks deleted). Returns what to check in the written image,
    [(path, type, mode, uid, gid, contents' SHA-256 or link target or
    device)], the deleted paths, and the set of paths laid over."""
    checks, laid = [], set()
    members = {}   # {path: (Node, its check)} for every member but a folder, for hard links
    with tarfile.open(archive) as t:
        for m in t:
            name = m.name.strip("/")
            parts = name.split("/")
            if m.name.startswith("/") or ".." in parts or "" in parts or parts[0] not in TREES:
                raise SystemExit(f"error: {archive}: unexpected member {m.name!r}")
            try:
                name.encode()
            except UnicodeEncodeError:
                raise SystemExit(f"error: {archive}: {m.name!r} is not UTF-8, which lximg names must be")
            if name not in listing:
                raise SystemExit(f"error: {archive}: /{name} is not in the guest's list of what the hooks left")
            mode, uid, gid, mtime = m.mode & 0o7777, m.uid, m.gid, int(m.mtime)
            if epoch is not None:
                # Reproducible builds: nothing newer than SOURCE_DATE_EPOCH,
                # which main makes no older than anything in the image, so
                # what the hooks made is still no older than what they made
                # it from (GIO's module cache and its modules). Times that
                # were equal stay equal, so a cache is still no older than
                # its folder (GTK's icon caches), and the hooks leave the
                # font folders whose times fontconfig's caches hold as the
                # packages made them.
                mtime = min(mtime, epoch)
            if m.islnk():
                # Another name of something the archive has just given (GNU
                # tar writes these for files and symbolic links): the same
                # Node, so the image keeps one inode.
                first = members.get(m.linkname.strip("/"))
                if first is None:
                    raise SystemExit(f"error: {archive}: hard link {name} -> {m.linkname} has no target")
                node, check = first[0], (name,) + first[1][1:]
            else:
                if m.isdir():
                    node = mklximg.Node(stat.S_IFDIR | mode, uid, gid, mtime)
                    what = None
                elif m.isreg():
                    node = mklximg.Node(stat.S_IFREG | mode, uid, gid, mtime)
                    node.data = t.extractfile(m).read()
                    what = hashlib.sha256(node.data).hexdigest()
                elif m.issym():
                    node = mklximg.Node(stat.S_IFLNK | 0o777, uid, gid, mtime)
                    node.target = m.linkname.encode("utf-8", "surrogateescape")
                    mode, what = 0o777, node.target
                elif m.ischr() or m.isblk() or m.isfifo():
                    kind = stat.S_IFCHR if m.ischr() else stat.S_IFBLK if m.isblk() else stat.S_IFIFO
                    node = mklximg.Node(kind | mode, uid, gid, mtime)
                    node.rdev = what = (m.devmajor << 8) | m.devminor
                else:
                    raise SystemExit(f"error: {archive}: /{name} is of a kind lximg cannot hold")
                check = (name, stat.S_IFMT(node.mode), mode, uid, gid, what)
                if not m.isdir():
                    members[name] = (node, check)
            tree.put(name, node)
            checks.append(check)
            laid.add(name)
    # GNU tar gives hard links among files and symbolic links only: the names
    # of one FIFO or device come back as several. The guest's inode numbers
    # say which names are one inode. (A hook that changes an inode changes
    # its times, which every name of it shows, so all its names are here.)
    inodes = {}
    for name in laid:
        if listing[name][0] != "d":
            inodes.setdefault(listing[name][6], []).append(name)
    for group in inodes.values():
        group.sort(key=lambda s: s.encode())
        for name in group[1:]:
            tree.put(name, tree.get(group[0]))
    # tar keeps no sockets, so the image cannot either: a socket's path
    # counts as gone, whatever was there before.
    present = {path for path, v in listing.items() if v[0] != "s"}
    deleted, stack = [], []
    for top in TREES:
        node = tree.root.children.get(top)
        if node is not None and top not in present:
            deleted.append(top)
        elif node is not None and node.children is not None:
            stack.append((top + "/", node))
    while stack:
        prefix, d = stack.pop()
        for name, n in d.children.items():
            path = prefix + name
            if path not in present:
                deleted.append(path)
            elif n.children is not None:
                stack.append((path + "/", n))
    for path in sorted(deleted):
        del tree.get(os.path.dirname(path)).children[os.path.basename(path)]
    return checks, sorted(deleted), laid


def describe(kind, mode, uid, gid):
    return f"{stat.filemode((kind or 0) | mode)} {uid}:{gid}"


def differences(tree, listing, laid, epoch):
    """How tree differs under TREES from what the guest listed when the
    hooks were done: a path missing or one too many; a path's type, mode,
    owner, link target, size (a file's) or modification time (brought back
    to epoch where the archive gave it); names that are one inode in one
    and not in the other. Sockets (tar keeps none) and what the loader
    writes itself (LOADERS) are left aside, and so is the time of a folder
    of those that no hook changed."""
    out, have = [], set(tree_paths(tree))
    by_inode, by_node = {}, {}   # the names of each guest inode, of each Node
    loaders_dirs = {os.path.dirname(p) for p in LOADERS}
    for path in sorted(have - set(listing) - LOADERS):
        out.append(f"/{path} is there, but the hooks left no such path")
    for path in sorted(listing):
        kind, mode, uid, gid, size, mtime, ino, link = listing[path]
        if kind == "s" or path in LOADERS:
            continue
        n = tree.get(path)
        if n is None:
            out.append(f"/{path} is missing")
            continue
        if kind != "d":
            by_inode.setdefault(ino, []).append(path)
            by_node.setdefault(id(n), []).append(path)
        got = (stat.S_IFMT(n.mode), n.mode & 0o7777, n.uid, n.gid)
        want = (KINDS.get(kind), mode, uid, gid)
        if epoch is not None and path in laid:
            mtime = min(mtime, epoch)
        if got != want:
            out.append(f"/{path} is {describe(*got)}, not {describe(*want)}")
        elif kind == "f" and len(n.data) != size:
            out.append(f"/{path} holds {len(n.data)} bytes, not {size}")
        elif kind == "l" and n.target != link:
            out.append(f"/{path} points to {n.target!r}, not {link!r}")
        elif n.mtime != mtime and not (path in loaders_dirs and path not in laid):
            out.append(f"/{path} has the time {n.mtime}, not {mtime}")
    for group in by_inode.values():
        if len({id(tree.get(p)) for p in group}) > 1:
            out.append(f"{', '.join('/' + p for p in group)} are one inode, but not in the image")
    for group in by_node.values():
        if len({listing[p][6] for p in group}) > 1:
            out.append(f"{', '.join('/' + p for p in group)} are one inode in the image, but not in the guest")
    return out


def check_image(path, checks, listing, laid, epoch):
    """Reads the written image back: everything the archive gave, as it gave
    it (contents too), and under TREES what the guest listed, path for path
    and nothing else."""
    tree = read_image(path)
    for name, kind, mode, uid, gid, what in checks:
        n = tree.get(name)
        if n is None:
            raise SystemExit(f"error: {path}: /{name} is missing")
        got = (stat.S_IFMT(n.mode), n.mode & 0o7777, n.uid, n.gid)
        if got != (kind, mode, uid, gid):
            raise SystemExit(f"error: {path}: /{name} is {got}, not {(kind, mode, uid, gid)}")
        if kind == stat.S_IFREG and hashlib.sha256(n.data).hexdigest() != what:
            raise SystemExit(f"error: {path}: /{name} holds something else")
        if kind == stat.S_IFLNK and n.target != what:
            raise SystemExit(f"error: {path}: /{name} points elsewhere")
        if kind in (stat.S_IFCHR, stat.S_IFBLK) and n.rdev != what:
            raise SystemExit(f"error: {path}: /{name} is another device")
    bad = differences(tree, listing, laid, epoch)
    if bad:
        raise SystemExit(f"error: {path}: {bad[0]}" + (f" (and {len(bad) - 1} more)" if len(bad) > 1 else ""))


def copy_image(src, dst):
    """src copied to dst, through a name of its own: dst is never half
    written."""
    tmp = dst + ".hooks"
    try:
        shutil.copyfile(src, tmp)
        os.replace(tmp, dst)
    finally:
        try:
            os.remove(tmp)
        except FileNotFoundError:
            pass


# ---- the whole step -----------------------------------------------------------

class Lines:
    """A line per hook that fires, in pacman's order, each printed as soon
    as the hooks before it have theirs. When the hooks run again after the
    loader died in one, the lines already printed stay as they are."""

    def __init__(self, entries):
        self.entries = entries   # [(hook, the line, or None while it runs)]
        self.width = max(len(h.name) for h, _ in entries)
        self.done, self.next = {}, 0

    def put(self, n, line):
        self.done[n] = line
        self.flush()

    def flush(self):
        while self.next < len(self.entries):
            hook, line = self.entries[self.next]
            line = line or self.done.get(self.next)
            if line is None:
                return
            log(f"  {hook.name:<{self.width}}  {line}")
            self.next += 1


def plan(hooks, pkgs):
    """[(hook, None to run it, or why not)] for the hooks that fire, in
    order, and the names of those with an Install trigger nothing matches."""
    entries, quiet = [], []
    for h in hooks:
        if h.when != "PostTransaction":
            continue   # PreTransaction: see the notes at the top
        if fires(h, pkgs):
            missing = [d for d in h.depends if not satisfied(d, pkgs)]
            if h.name in SKIP:
                entries.append((h, f"skipped: {SKIP[h.name]}"))
            elif missing:
                entries.append((h, f"not run: Depends = {', '.join(missing)} is not installed"))
            else:
                entries.append((h, None))
        elif any("Install" in t["ops"] for t in h.triggers):
            quiet.append(h.name)
    return entries, quiet


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("image")
    ap.add_argument("-o", "--output", help="write the result here (default: over IMAGE)")
    ap.add_argument("--loader", default=os.environ.get("AO_BIN", DEFAULT_LOADER),
                    help="the PC loader (default: AO_BIN, else build/host/ubuntu-ounce-host)")
    ap.add_argument("--limit", type=int, default=int(os.environ.get("AO_HOOK_LIMIT", "300")),
                    help="seconds each hook may take (default: AO_HOOK_LIMIT, else 300)")
    ap.add_argument("--work", help="keep the hooks' output, the archive and the loader's log here")
    a = ap.parse_args()
    if a.limit < 1:
        ap.error("--limit (AO_HOOK_LIMIT) must be at least 1 second")
    out = a.output or a.image
    sde = source_date_epoch()
    t0 = time.monotonic()

    tree = read_image(a.image)
    # The hooks get SOURCE_DATE_EPOCH, and no time laid over is later, but
    # never older than the newest time in the image. Tools that honour it
    # (fc-cache, p11-kit), and caches that are checked against the times of
    # what they were made from (GIO's module cache), take nothing to be
    # newer than it: fc-cache records min(a font folder's time,
    # SOURCE_DATE_EPOCH) in its cache and then deletes that cache as out of
    # date, and GLib passes over a module cache older than the modules. An
    # epoch older than the packages' own times is the usual case (a
    # project's commit date, packages built later), and mklximg keeps those
    # times as the packages give them. The image's newest time depends only
    # on what the image was built from, so two builds still match.
    epoch = None if sde is None else max(sde, newest_time(tree))
    pkgs = installed(tree)
    hooks, masked, broken = read_hooks(tree)
    entries, quiet = plan(hooks, pkgs)
    runs = [(n, h) for n, (h, line) in enumerate(entries) if line is None]
    log(f"hooks: {len(hooks)} in the image, {len(entries)} fire for its {len(pkgs)} packages; "
        f"{len(runs)} run in the loader, at most {a.limit} s each")
    if epoch is not None and epoch != sde:
        log(f"  (SOURCE_DATE_EPOCH={sde} is older than the newest time in the image: the hooks get {epoch}, "
            "and no time laid over is later)")
    for path, why, instead in broken:
        log(f"  pacman skips {path}: {why}" + (f"; {instead.path} counts instead" if instead else ""))
    if masked:
        log(f"  (masked: {', '.join(masked)})")
    if quiet:
        log(f"  (no file installed matches {', '.join(quiet)})")
    if not runs:
        if entries:
            Lines(entries).flush()
        log("hooks: none of them has anything to run here, so the image stays as it is")
        if out != a.image:
            copy_image(a.image, out)
        return
    qemu = shutil.which("qemu-aarch64")
    lacking = [p for p in GUEST_NEEDS if not is_file(tree, f"usr/bin/{p}")]
    why = ("qemu-aarch64 is not installed" if qemu is None else
           f"no loader at {a.loader}: loader/build-host.sh builds it, AO_BIN names another"
           if not os.path.isfile(a.loader) else
           f"the image has no {', '.join(lacking)}, which running the hooks takes (from the packages bash, "
           "coreutils, findutils, tar and util-linux)" if lacking else None)
    if why:
        Lines([(h, line or f"not run: {why}") for h, line in entries]).flush()
        fail(why)

    work = os.path.abspath(a.work or tempfile.mkdtemp(prefix="ao-hooks-"))
    os.makedirs(work, exist_ok=True)
    sd = os.path.join(work, "sd")
    tmp = out + ".hooks"
    keep = bool(a.work)   # the work folder: kept when asked for, or worth a look
    try:
        lines = Lines(entries)

        def report(n, result):
            st, secs, count = result
            if st == "0":
                line = f"ok ({secs} s, {count} paths)"
            elif st == "timeout":
                line = f"stopped at its time limit, {a.limit} s ({count} paths)"
            else:
                line = f"failed: exit status {st} ({secs} s, {count} paths)"
            lines.put(n, "\n".join([line] + ["      " + s for s in tail(os.path.join(sd, f"out-{n}"), 4)]))

        lost = set()
        for attempt in range(1, len(runs) + 1):
            log_path = os.path.join(work, f"loader-{attempt}.log")
            pending = [(n, h) for n, h in runs if n not in lost]
            results, running, capture, code, stopped = run_loader(qemu, a.loader, a.image, work, pending, a.limit,
                                                                   epoch, report, log_path)
            if capture is not None or not isinstance(running, int):
                break
            # The loader died or hung in a hook: that one is left out, and the
            # others run again from the start in a new loader. One that never
            # makes a system call outlives its limit: SIGKILL from another
            # process takes effect at its next one.
            lost.add(running)
            keep = True
            name = entries[running][0].name
            if stopped:
                log(f"hooks: {name} still ran {GRACE} s past its limit, and the loader could not stop it")
                lines.put(running, f"left out: still running {GRACE} s past its limit")
            else:
                log(f"hooks: the loader died in {name} (exit code {code}); its last lines:")
                for s in tail(log_path, 8):
                    log("      " + s)
                lines.put(running, f"left out: the loader died in it (exit code {code})")
            if len(lost) < len(runs):
                log("hooks: running them again from the start, without it")
        for n, _ in runs:
            if n not in results and n not in lost:
                lines.done[n] = "not run: the loader stopped before it"
        lines.flush()

        if capture is None:
            for s in tail(log_path, 8):
                log("      " + s)
            if isinstance(running, int):
                fail("the loader died or hung in every hook it ran")
            where = {"setup": "before the first hook", "between": "between two hooks",
                     "capture": "while it packed up what the hooks made"}.get(running, running)
            fail(f"the loader {'hung' if stopped else f'stopped (exit code {code})'} {where}")
        if len(capture) != 4:
            fail(f"the guest's last line makes no sense: done {' '.join(map(str, capture))}")
        tar_st, list_st, pick_st, else_st = capture
        if tar_st not in (0, 1) or list_st != 0 or pick_st != 0:
            for s in tail(log_path, 8) + tail(os.path.join(sd, "tar.err"), 4):
                log("      " + s)
            fail(f"what the hooks made could not be packed up (in the guest, exit statuses: the list of "
                 f"paths {list_st}, the choice of what to take {pick_st}, tar {tar_st})")

        with open(os.path.join(sd, "paths"), "rb") as f:
            listing = read_listing(f.read())
        with open(os.path.join(sd, "before"), "rb") as f:
            before = read_before(f.read())
        distrust = check_lists(tree, before, listing)
        if distrust:
            fail(distrust)
        checks, deleted, laid = lay_over(tree, os.path.join(sd, "changes.tar"), listing, epoch)
        bad = differences(tree, listing, laid, epoch)
        if bad:
            for s in bad[:SHOWN]:
                log(f"  {s}")
            fail(f"the image would not hold what the hooks left: {len(bad)} paths differ")
        for s in tail(os.path.join(sd, "tar.err"), 4):
            log(f"  tar: {s}")
        for path in deleted[:20]:
            log(f"  deleted by the hooks: /{path}")
        try:
            with open(os.path.join(sd, "elsewhere"), "rb") as f:
                elsewhere = sorted(p.decode("utf-8", "replace") for p in f.read().split(b"\0") if p)
        except FileNotFoundError:
            elsewhere = []
        if elsewhere:
            log(f"  not kept, outside /usr, /etc and /var: {names(elsewhere)}")
        if else_st != 0:
            log(f"  (what changed outside /usr, /etc and /var is not known: find's exit status {else_st})")
        sockets = sorted("/" + path for path, v in listing.items() if v[0] == "s")
        if sockets:
            log(f"  not kept, sockets (tar keeps none): {names(sockets)}")
        missing = missing_accounts(tree)
        if missing:
            log(f"  sysusers.d wants what /etc/passwd and /etc/group lack: {', '.join(missing)}")
        # fc-cache can end without an error and leave no font cache: it
        # deletes those it finds out of date, as it did those it had just
        # written when the hooks got a SOURCE_DATE_EPOCH older than the font
        # folders. Fonts still work then, but every program scans them all.
        # An image with fontconfig but no fonts rightly has no cache, so the
        # warning needs fonts in the folder fc-cache scans.
        fc = tree.get("var/cache/fontconfig")
        fonts = tree.get("usr/share/fonts")
        if fonts is not None and fonts.children and not any(
                ".cache-" in c for c in (fc.children or {} if fc is not None else {})) and any(
                h.name == "fontconfig.hook" and results.get(n, ("",))[0] == "0" for n, (h, _) in enumerate(entries)):
            log("  warning: fontconfig.hook ran without an error, but /var/cache/fontconfig holds no font cache")

        # Written beside the output and read back before it takes the output's
        # name, so a failed check leaves the image as it was.
        count, total = mklximg.write_image(tree, tmp)
        check_image(tmp, checks, listing, laid, epoch)
        os.replace(tmp, out)
        ok = sum(1 for st, _, _ in results.values() if st == "0")
        log(f"hooks: {ok} of {len(runs)} ran without an error; {len(checks)} paths from them laid over {out}"
            f"{f', {len(deleted)} taken out' if deleted else ''} ({count} inodes, {total / 1e6:.1f} MB; read back "
            f"and checked against the {len(listing)} paths the guest left; {time.monotonic() - t0:.0f} s)")
    except (KeyboardInterrupt, Stop):
        raise
    except BaseException:
        keep = True   # what went wrong is worth a look
        raise
    finally:
        # A whole image each: only a checked one ever takes OUT's name.
        for p in (tmp + ".part", tmp):
            try:
                os.remove(p)
            except FileNotFoundError:
                pass
        if keep:
            log(f"hooks: their output, the guest's lists and the loader's log: {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    for s in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, stop)
    try:
        main()
    except KeyboardInterrupt:
        log("hooks: interrupted")
        sys.exit(130)
    except Stop as e:
        log(f"hooks: stopped by signal {e.args[0]}")
        sys.exit(128 + e.args[0])
