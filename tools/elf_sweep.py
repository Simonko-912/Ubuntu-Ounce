#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The ELF programs and shared libraries of an lximg image (or of package
files), and whether the loader maps each of them.

    python3 -I tools/elf_sweep.py list IMAGE           # "exe PATH", "lib PATH", "fixed PATH"
    python3 -I tools/elf_sweep.py check IMAGE|PKG...   # image.c's decisions, offline
    python3 -I tools/elf_sweep.py run [options] IMAGE  # every one mapped under the PC loader

`run` is the real test (tests/elf-sweep.sh): several PC loaders in parallel,
each with a guest bash that takes the files one by one. A library is
preloaded into /usr/bin/true (LD_PRELOAD): ld.so maps it and what it needs
(mm.c, image.c), relocates them and runs their constructors. A program is
started as ldd does it (LD_TRACE_LOADED_OBJECTS=1): execve maps it and ld.so
(exec.c), ld.so maps its libraries and ends before any of the program's own
code runs. What the loader says about a mapping it refused (its log lines
"mmap: ...", "exec ...") is a failure, and so is a loader that faults or a
file that takes longer than --timeout; the rest of what ld.so and the
programs say (a library missing from the image, a symbol a plugin expects
from its host program) is counted, not failed.

A fault in the guest's own code ends the PC loader as it ends the console's
(no exception reaches homebrew there). Such a file is run again on Linux:
plain qemu-aarch64 with the image's files as its root (--linux-root, made
from the image when first needed). When Linux ends it with the same signal
the fault is the file's own, not the loader's (iptables' target plugins
fault when preloaded into a program that never set up libxtables), and it
is listed as LINUX, not failed. --no-linux leaves every fault a failure.

`check` follows loader/src/image.c's rules for each file, as the three ways
an image is mapped place it (exec.c for a program, mm.c for ld.so's
libraries with and without its reservation), and prints the ones that would
fail, with the reason image.c gives. It reads the files straight from the
image or the packages, so it covers thousands of them in seconds; keep it in
step with image.c and mm.c (the constants below).
"""
import mmap
import os
import stat
import struct
import sys
import tarfile

PG = 0x1000
STUB = 48                   # AO_STUB_SIZE (ao_ctx.h)
B_RANGE = 128 << 20         # a branch's reach
MAX_LOAD = 16
MAX_CHUNKS = 8              # AO_IMG_MAX_CHUNKS (image.h)
PT_LOAD, PT_INTERP = 1, 3
PF_X, PF_W = 1, 2
SHT_PROGBITS = 1
SHF_ALLOC, SHF_EXECINSTR = 2, 4
ET_EXEC, ET_DYN = 2, 3
EM_AARCH64 = 183


def pgdown(x):
    return x & ~(PG - 1)


def pgup(x):
    return (x + PG - 1) & ~(PG - 1)


def island_slack(span, align):
    """mm.c's mm_island_slack."""
    align = max(align, 0x10000)
    s = min(max(span // 16, 256 << 10), 16 << 20)
    return (s + align - 1) & ~(align - 1)


class Elf:
    def __init__(self, data):
        self.d = data
        if len(data) < 64 or bytes(data[:4]) != b"\x7fELF" or data[4] != 2 or data[5] != 1:
            raise ValueError("not a 64-bit little-endian ELF")
        (self.type, self.machine, _, self.entry, self.phoff, self.shoff, _, _, self.phentsize, self.phnum,
         self.shentsize, self.shnum, _) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)
        self.ph = []
        if self.phentsize == 56 and self.phoff + 56 * self.phnum <= len(data):
            for i in range(self.phnum):
                self.ph.append(struct.unpack_from("<IIQQQQQQ", data, self.phoff + 56 * i))
        self.interp = any(p[0] == PT_INTERP for p in self.ph)


def model(e, size):
    """image.c's ao_image_map up to the mapping, for each way the image may be
    placed: a list of (way, error) for the ways that fail."""
    d = e.d
    # parse()
    loads = []
    last_end = 0
    for (t, flags, off, vaddr, paddr, filesz, memsz, align) in e.ph:
        if t != PT_LOAD or not memsz:
            continue
        if len(loads) == MAX_LOAD:
            return [("all", "more than %d PT_LOAD segments" % MAX_LOAD)]
        if filesz > memsz or off > size or filesz > size - off:
            return [("all", "PT_LOAD lies outside the file")]
        if (off & (PG - 1)) != (vaddr & (PG - 1)):
            return [("all", "PT_LOAD: offset and address disagree within a page")]
        if vaddr < last_end:
            return [("all", "PT_LOAD segments are not in ascending order")]
        last_end = vaddr + memsz
        loads.append((flags, off, vaddr, filesz, memsz, align))
    if not loads:
        return [("all", "no PT_LOAD segment")]
    vlo = pgdown(loads[0][2])
    vhi = max(pgup(l[2] + l[4]) for l in loads)
    lalign = PG
    for l in loads:
        if l[5] > lalign and not (l[5] & (l[5] - 1)):
            lalign = l[5]
    lalign = min(lalign, 0x200000)
    npages = (vhi - vlo) // PG
    cls = bytearray(npages + 1)
    for (flags, off, vaddr, filesz, memsz, align) in loads:
        c = 2 if flags & PF_W else 1
        for p in range(pgdown(vaddr), pgup(vaddr + memsz), PG):
            k = (p - vlo) // PG
            if cls[k] and cls[k] != c:
                return [("all", "page %#x is both code and data" % p)]
            cls[k] = c
    # exec_ranges()
    xr = []
    if e.shoff and e.shnum and e.shentsize == 64 and e.shoff + 64 * e.shnum <= size:
        for i in range(e.shnum):
            (_, stype, sflags, saddr, soff, ssize, _, _, _, _) = struct.unpack_from("<IIQQQQIIQQ", d, e.shoff + 64 * i)
            if stype != SHT_PROGBITS or not ssize or (sflags & (SHF_ALLOC | SHF_EXECINSTR)) != (SHF_ALLOC | SHF_EXECINSTR):
                continue
            if soff > size or ssize > size - soff:
                continue
            xr.append((saddr, ssize, soff))
    if not xr:
        xr = [(l[2], l[3], l[1]) for l in loads if l[0] & PF_X]
    # The sites, as (vaddr, kind): 1 svc, 2 trap with SIGTRAP (brk), 3 trap
    # with SIGILL (hlt, hvc, smc); mrs CNTVCT needs no stub.
    sites = []
    import array
    for (vaddr, sz, off) in xr:
        start = (4 - (vaddr & 3)) & 3
        n = (sz - start) // 4
        if n <= 0:
            continue
        a = array.array("I")
        a.frombytes(bytes(d[off + start:off + start + 4 * n]))
        for i, w in enumerate(a):
            m = w & 0xffe0001f
            if m == 0xd4000001:
                sites.append((vaddr + start + 4 * i, 1))
            elif m == 0xd4200000:
                sites.append((vaddr + start + 4 * i, 2))
            elif m in (0xd4400000, 0xd4000002, 0xd4000003):
                sites.append((vaddr + start + 4 * i, 3))
    span = vhi - vlo
    # The ways an image is placed, as (name, image start, before lo, before hi, after lo, after hi),
    # relative to an address 1 TiB up (alignment as the loader gives it).
    base = 1 << 40
    ways = []
    al = max(lalign, PG)
    sl = island_slack(span, al)
    ways.append(("exec", base, base - sl, base, base + span, base + span + sl))
    if lalign <= PG:
        sl = island_slack(span, max(lalign, 0x10000))
        ways.append(("ld.so", base, base - sl, base, base + span, base + span + sl))
    else:
        # glibc's _dl_map_segment: a PROT_NONE reservation of maplength +
        # mapalign, which mm.c gives slack on both sides, the image at its
        # first mapalign boundary.
        maplen = span + lalign if span >= lalign else 2 * lalign
        sl = island_slack(maplen, 0x10000)
        s = base
        lo = (s + lalign - 1) & ~(lalign - 1)
        ways.append(("ld.so", lo, s - sl, s, s + maplen, s + maplen + sl))
    out = []
    for (name, lo, b_lo, b_hi, a_lo, a_hi) in ways:
        bias = lo - vlo
        c2 = bytearray(cls)
        isl = [0, 0]
        if sites:
            r = plan_own(sites, c2, npages, vlo, bias, (b_lo, b_hi, a_lo, a_hi))
            if r is None:
                c2 = bytearray(cls)
                r = plan_shared(sites, c2, npages, vlo, bias, (b_lo, b_hi, a_lo, a_hi))
                if isinstance(r, str):
                    out.append((name, r))
                    continue
            isl = r
        runs, i = 0, 0
        while i < npages:
            if not c2[i]:
                i += 1
                continue
            j = i
            while j < npages and c2[j] == c2[i]:
                j += 1
            runs += 1
            i = j
        if runs + (1 if isl[0] else 0) + (1 if isl[1] else 0) > MAX_CHUNKS:
            out.append((name, "more than %d runs of code and data" % MAX_CHUNKS))
    return out


def gaps(cls, npages):
    """image.c's gaps: runs of unmapped pages after a code page, as (first, end)."""
    i = 1
    while i < npages:
        if cls[i] or cls[i - 1] != 1:
            i += 1
            continue
        j = i
        while j < npages and not cls[j]:
            j += 1
        yield i, j
        i = j + 1


def plan_own(sites, cls, npages, vlo, bias, space):
    """image.c's plan_own: the islands' pages [before, after], or None when
    the stubs do not fit or reach (cls gets the gap's pages)."""
    b_lo, b_hi, a_lo, a_hi = space
    n = len(sites)
    needp = pgup(n * STUB) // PG
    for i, j in gaps(cls, npages):
        if j - i < needp:
            continue
        stub0 = bias + vlo + i * PG
        if all(abs(stub0 + k * STUB - (bias + v)) < B_RANGE for k, (v, _) in enumerate(sites)):
            for k in range(i, i + needp):
                cls[k] = 1
            return [0, 0]
    allb = needp * PG
    cnt = [0, 0]
    for v, _ in sites:
        at = bias + v
        after = a_hi > a_lo and a_lo > at and a_lo + allb - at < B_RANGE
        before = b_hi > b_lo and b_hi <= at and at - (b_hi - allb) < B_RANGE
        if not after and not before:
            return None
        cnt[1 if after else 0] += 1
    p = [pgup(cnt[0] * STUB) // PG, pgup(cnt[1] * STUB) // PG]
    if p[0] * PG > b_hi - b_lo or p[1] * PG > a_hi - a_lo:
        return None
    return p


def plan_shared(sites, cls, npages, vlo, bias, space):
    """image.c's plan_shared: the islands' pages [before, after], or the
    error (cls gets the used gaps' pages)."""
    import bisect
    b_lo, b_hi, a_lo, a_hi = space
    has = [any(k == 2 for _, k in sites), any(k == 3 for _, k in sites)]
    nk = has[0] + has[1]
    svc = [v for v, k in sites if k == 1]
    traps = [(v, k) for v, k in sites if k != 1]
    areas = []  # [at, isl, page, cap, n]
    for i, j in gaps(cls, npages):
        if len(areas) == 8:
            break
        areas.append([bias + vlo + i * PG, -1, i, (j - i) * PG // STUB, nk])
    ngaps = len(areas)
    bound = pgup((len(svc) + nk) * STUB)
    have = [b_hi > b_lo and bound <= b_hi - b_lo, a_hi > a_lo and bound <= a_hi - a_lo]
    in_isl = [0, 0]
    for v in svc:
        at = bias + v
        best = None
        for g in range(ngaps):
            st = areas[g][0] + areas[g][4] * STUB
            if areas[g][4] < areas[g][3] and abs(st - at) < B_RANGE and (best is None or abs(st - at) < best[1]):
                best = (g, abs(st - at))
        if best:
            areas[best[0]][4] += 1
        elif have[1] and a_lo > at and a_lo + bound - at < B_RANGE:
            in_isl[1] += 1
        elif have[0] and b_hi <= at and at - (b_hi - bound) < B_RANGE:
            in_isl[0] += 1
        else:
            return "no room for the stub of the svc at %#x within a branch's reach (%d svc in all)" % (v, len(svc))
    left = None
    for pss in (0, 1):
        use = [in_isl[0] > 0 or (pss and have[0]), in_isl[1] > 0 or (pss and have[1])]
        if pss and use == [in_isl[0] > 0, in_isl[1] > 0]:
            break
        ar = [list(x) for x in areas]
        pages = [0, 0]
        for k in (0, 1):
            if use[k]:
                pages[k] = pgup((in_isl[k] + nk) * STUB) // PG
                at = a_lo if k else b_hi - pages[k] * PG
                ar.append([at, k, 0, pages[k] * PG // STUB, nk + in_isl[k]])
        shared = {2: [], 3: []}
        for x in ar:
            slot = 0
            for c in (2, 3):
                if has[c - 2]:
                    shared[c].append((x[0] + slot * STUB, x))
                    slot += 1
        used = set(id(x) for x in ar if x[4] > nk)
        target = {}
        todo = []
        for c in (2, 3):
            shared[c].sort(key=lambda t: t[0])
        keys = {c: [t[0] for t in shared[c]] for c in (2, 3)}

        def near(vs, x):
            i = bisect.bisect_left(vs, x)
            best = None
            for j in (i - 1, i):
                if 0 <= j < len(vs) and abs(vs[j] - x) < B_RANGE and (best is None or abs(vs[j] - x) < abs(best - x)):
                    best = vs[j]
            return best
        for v, c in traps:
            t = near(keys[c], bias + v)
            if t is None:
                todo.append((v, c))
            else:
                for st, x in shared[c]:
                    if st == t:
                        used.add(id(x))
                        break
                target[v] = t
        res = {c: sorted(bias + v for v, k in traps if k == c and v in target) for c in (2, 3)}
        while todo:
            got, rest = [], []
            for v, c in todo:
                t = near(res[c], bias + v)
                (got if t is not None else rest).append((v, c))
            if not got:
                break
            for v, c in got:
                bisect.insort(res[c], bias + v)
            todo = rest
        left = todo
        if not left:
            for x in ar:
                if x[1] < 0 and id(x) in used:
                    for k in range(x[2], x[2] + pgup(x[4] * STUB) // PG):
                        cls[k] = 1
            return [pages[k] if any(x[1] == k and id(x) in used for x in ar) else 0 for k in (0, 1)]
    return "the trap at %#x has no stub, and no other trap of its kind, within a branch's reach" % left[0][0]


def image_files(path):
    """(path, data) of every regular file in an lximg image, once per inode."""
    with open(path, "rb") as f:
        img = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if img[:8] != b"LXIMG\0\0\1":
        raise SystemExit(f"{path}: not an lximg image")
    _, count, ioff, doff, soff, _, _, root, _ = struct.unpack_from("<IIQQQQQII", img, 8)
    view = memoryview(img)
    seen = set()
    stack = [("", root)]
    while stack:
        prefix, ino = stack.pop()
        mode, _, _, _, size, _, w, _ = struct.unpack_from("<IIIIQqQQ", img, ioff + (ino - 1) * 48)
        for k in range(size):
            no, nl, _, child, _ = struct.unpack_from("<IHHII", img, doff + (w + k) * 16)
            name = img[soff + no:soff + no + nl].decode(errors="replace")
            cmode, _, _, _, csize, _, cw, _ = struct.unpack_from("<IIIIQqQQ", img, ioff + (child - 1) * 48)
            p = prefix + "/" + name
            if stat.S_ISDIR(cmode):
                stack.append((p, child))
            elif stat.S_ISREG(cmode) and child not in seen and csize >= 64:
                seen.add(child)
                yield p, cmode, view[cw:cw + csize]


def extract(image, dest):
    """Every directory, file and symlink of an lximg image under DEST, for
    plain qemu-aarch64 -L DEST (run's comparison with Linux). Hard links
    stay links; set-id bits are dropped and every file is the owner's to
    read and remove; devices, fifos and sockets are left out."""
    with open(image, "rb") as f:
        img = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if img[:8] != b"LXIMG\0\0\1":
        raise SystemExit(f"{image}: not an lximg image")
    _, count, ioff, doff, soff, _, _, root, _ = struct.unpack_from("<IIQQQQQII", img, 8)
    first = {}              # inode -> the path its data was written to
    os.makedirs(dest, exist_ok=True)
    stack = [(dest, root)]
    while stack:
        prefix, ino = stack.pop()
        mode, _, _, _, size, _, w, _ = struct.unpack_from("<IIIIQqQQ", img, ioff + (ino - 1) * 48)
        for k in range(size):
            no, nl, _, child, _ = struct.unpack_from("<IHHII", img, doff + (w + k) * 16)
            name = img[soff + no:soff + no + nl].decode(errors="surrogateescape")
            if not name or name in (".", "..") or "/" in name:
                continue
            cmode, _, _, _, csize, _, cw, _ = struct.unpack_from("<IIIIQqQQ", img, ioff + (child - 1) * 48)
            p = os.path.join(prefix, name)
            if stat.S_ISDIR(cmode):
                os.makedirs(p, exist_ok=True)
                stack.append((p, child))
            elif stat.S_ISLNK(cmode):
                os.symlink(img[soff + cw:soff + cw + csize].decode(errors="surrogateescape"), p)
            elif stat.S_ISREG(cmode):
                if child in first:
                    os.link(first[child], p)
                    continue
                first[child] = p
                with open(p, "wb") as out:
                    out.write(img[cw:cw + csize])
                os.chmod(p, (cmode & 0o777) | 0o600)
    img.close()


def linux_status(root, kind, path, timeout):
    """How plain Linux ends the same file, run as GUEST runs it, with ROOT
    as the guest's /: the signal that ended it, 0 for a normal exit, None
    for a timeout."""
    import subprocess
    if kind == "lib":
        cmd = ["qemu-aarch64", "-L", root, "-E", "LD_PRELOAD=" + path, os.path.join(root, "usr/bin/true")]
    else:
        cmd = ["qemu-aarch64", "-L", root, "-E", "LD_TRACE_LOADED_OBJECTS=1", root + path]
    try:
        p = subprocess.run(cmd, env={"PATH": "/usr/bin:/bin"}, stdin=subprocess.DEVNULL,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout)
    except subprocess.TimeoutExpired:
        return None
    return end_signal(p.returncode)


def end_signal(rc):
    """The signal in a process's end (-SIG from subprocess, or 128 + SIG
    from a process that exits with a shell's status for it), else 0."""
    if rc is None:
        return None
    if rc < 0:
        return -rc
    return rc - 128 if 128 < rc < 160 else 0


def package_files(path):
    with tarfile.open(path) as t:
        for m in t.getmembers():
            if m.isfile() and m.size >= 64 and not m.name.startswith("."):
                f = t.extractfile(m)
                head = f.read(4)
                if head != b"\x7fELF":
                    continue
                yield "/" + m.name, m.mode | stat.S_IFREG, memoryview(head + f.read())


def elfs(sources):
    for src in sources:
        files = image_files(src) if src.endswith(".lximg") else package_files(src)
        for p, mode, data in files:
            if bytes(data[:4]) != b"\x7fELF":
                continue
            try:
                e = Elf(data)
            except ValueError:
                continue
            if e.machine != EM_AARCH64 or e.type not in (ET_EXEC, ET_DYN):
                continue
            yield src, p, mode, e, len(data)


# ---- run: the files mapped under the PC loader --------------------------------

# The guest's side: "kind path" lines on stdin, markers and every word the
# programs say on stderr, where the loader's own log lines go too, in order.
GUEST = r"""
i=0
while IFS= read -r line; do
    kind=${line%% *}
    path=${line#* }
    printf '\n@@B %d\n' "$i" >&2
    case $kind in
    lib) LD_PRELOAD=$path /usr/bin/true </dev/null 1>&2; st=$? ;;
    exe) LD_TRACE_LOADED_OBJECTS=1 "$path" </dev/null 1>&2; st=$? ;;
    *) st=255 ;;
    esac
    printf '\n@@E %d %d\n' "$i" "$st" >&2
    i=$((i + 1))
done
"""

# The loader's words for a mapping it refused (mm.c, exec.c, image.c).
REFUSED = ("mmap: ", "exec ", "image at ", "mm: ")
NOT_REFUSED = (": interpreter ",)   # a program for an interpreter the image lacks


def strip_ansi(line):
    import re
    return re.sub(r"\x1b\[[0-9;]*m", "", line)


class Sweep:
    def __init__(self, args, items):
        import collections
        import threading
        self.a = args
        self.todo = collections.deque(items)
        self.lock = threading.Lock()
        self.results = {}       # index -> (verdict, status, lines)
        self.guest_fault = set()  # indexes whose crash was a fault in guest code
        self.items = items
        self.done = 0
        self.started = __import__("time").time()

    def take(self):
        with self.lock:
            batch = []
            while self.todo and len(batch) < self.a.batch:
                batch.append(self.todo.popleft())
            return batch

    def give_back(self, batch):
        with self.lock:
            self.todo.extendleft(reversed(batch))

    def record(self, idx, verdict, status, lines):
        with self.lock:
            self.results[idx] = (verdict, status, lines)
            self.done += 1
            if self.a.progress and self.done % 100 == 0:
                print("  %d of %d (%.0f s)" % (self.done, len(self.items), __import__("time").time() - self.started),
                      file=sys.stderr, flush=True)

    def classify(self, lines, status):
        refused = [l for l in lines if l.startswith("[ubuntu-ounce] ") and
                   l[13:].startswith(REFUSED) and not any(n in l for n in NOT_REFUSED)]
        return ("FAIL", refused) if refused else ("ok", [])

    def run_batch(self, batch):
        """One loader for the batch; what it did not finish goes back."""
        import queue
        import subprocess
        import threading
        import time
        cmd = ["qemu-aarch64", self.a.bin, self.a.image, "/usr/bin/bash", "-c", GUEST]
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                             start_new_session=True)
        lines = queue.Queue()

        def reader():
            for raw in p.stderr:
                lines.put(strip_ansi(raw.decode("utf-8", "replace").rstrip("\n")))
            lines.put(None)

        def writer():
            try:
                for idx, (kind, path) in batch:
                    p.stdin.write(("%s %s\n" % (kind, path)).encode())
                p.stdin.close()
            except OSError:
                pass

        threading.Thread(target=reader, daemon=True).start()
        threading.Thread(target=writer, daemon=True).start()
        pos = 0             # batch[pos] is the file being mapped, once begun
        cur = None          # its output so far
        deadline = time.time() + self.a.timeout
        ended = False
        while pos < len(batch):
            try:
                line = lines.get(timeout=max(0.1, deadline - time.time()))
            except queue.Empty:
                line = ""
                if time.time() < deadline:
                    continue
                idx = batch[pos][0]
                self.record(idx, "TIMEOUT", None, (cur or [])[-20:])
                pos += 1
                break
            if line is None:
                ended = True
                break
            if line.startswith("@@B "):
                cur = []
                deadline = time.time() + self.a.timeout
                continue
            if line.startswith("@@E "):
                st = int(line.split()[2])
                verdict, why = self.classify(cur or [], st)
                self.record(batch[pos][0], verdict, st, why if why else (cur or [])[-12:])
                pos += 1
                cur = None
                deadline = time.time() + self.a.timeout
                continue
            if line == "":
                continue
            if cur is None:
                cur = []
            cur.append(line)
        if ended and pos < len(batch):
            # The loader ended in the middle of a file: a fault (the flight
            # recorder's report is in its last lines) or a quit.
            p.wait()
            if any("in its own code)" in l or l.startswith("[ubuntu-ounce] the pc is in /") for l in cur or []):
                with self.lock:
                    self.guest_fault.add(batch[pos][0])
            self.record(batch[pos][0], "CRASH", p.returncode, (cur or [])[-40:])
            pos += 1
        try:
            os.killpg(p.pid, 9)
        except OSError:
            pass
        p.wait()
        if pos < len(batch):
            self.give_back(batch[pos:])

    def worker(self):
        while True:
            batch = self.take()
            if not batch:
                return
            self.run_batch(batch)


def cmd_run(argv):
    import argparse
    import threading
    ap = argparse.ArgumentParser(prog="elf_sweep.py run", description="every ELF file of IMAGE mapped under the PC loader")
    ap.add_argument("image")
    ap.add_argument("--bin", default="build/host/ubuntu-ounce-host", help="the PC loader")
    ap.add_argument("--jobs", type=int, default=8, help="loaders at once")
    ap.add_argument("--timeout", type=float, default=180, help="seconds one file may take")
    ap.add_argument("--batch", type=int, default=40, help="files per loader run")
    ap.add_argument("--only", help="a file of 'kind path' lines to map instead of the whole image")
    ap.add_argument("--verbose", action="store_true", help="also list what ld.so said about files it mapped")
    ap.add_argument("--progress", action="store_true")
    ap.add_argument("--linux-root", help="the image's files for the comparison with Linux (made here when "
                    "first needed, and kept; by default a temporary directory under TMPDIR, removed)")
    ap.add_argument("--no-linux", action="store_true", help="no comparison with Linux: every fault fails")
    a = ap.parse_args(argv)
    items, fixed, odd = [], [], []
    if a.only:
        for line in open(a.only):
            kind, _, path = line.rstrip("\n").partition(" ")
            if kind in ("exe", "lib") and path:
                items.append((kind, path))
    else:
        for src, p, mode, e, size in elfs([a.image]):
            kind = list_kind(e, mode)
            if kind == "fixed":
                fixed.append(p)
            elif kind == "lib" and os.path.basename(p).startswith("ld-linux-"):
                continue        # ld.so itself: mapped for every file anyway (a second copy crashes on Linux too)
            elif kind == "lib" and (" " in p or ":" in p):
                odd.append(p)   # LD_PRELOAD splits its list at spaces and colons
            else:
                items.append((kind, p))
    items = list(enumerate(items))
    nexe = sum(1 for _, (k, _) in items if k == "exe")
    print("== %s: %d ELF files to map (%d programs, %d libraries), %d loaders at once" %
          (a.image, len(items), nexe, len(items) - nexe, a.jobs), flush=True)
    sw = Sweep(a, items)
    ts = [threading.Thread(target=sw.worker) for _ in range(max(1, a.jobs))]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    # A fault in the guest's own code: the same file on Linux. The same
    # signal there makes it the file's own fault (LINUX); anything else
    # leaves it a crash, with what Linux did.
    linux = {}
    faults = [(idx, kind, path) for idx, (kind, path) in items
              if idx in sw.guest_fault and sw.results.get(idx, ("",))[0] == "CRASH"]
    if faults and not a.no_linux:
        import shutil
        import tempfile
        root, made = a.linux_root, False
        if not root:
            root = tempfile.mkdtemp(prefix="elf-sweep-linux.", dir=os.environ.get("TMPDIR"))
            made = True
        try:
            if not os.path.exists(os.path.join(root, ".elf-sweep-extracted")):
                print("== %d fault(s) in guest code: the image's files under %s, to run them on Linux" %
                      (len(faults), root), flush=True)
                extract(a.image, root)
                open(os.path.join(root, ".elf-sweep-extracted"), "w").close()
            for idx, kind, path in faults:
                linux[idx] = linux_status(root, kind, path, a.timeout)
        finally:
            if made:
                shutil.rmtree(root, ignore_errors=True)
    counts = {}
    for idx, (kind, path) in items:
        verdict, st, lines = sw.results.get(idx, ("LOST", None, []))
        note = ""
        if idx in linux:
            ls = linux[idx]
            if ls and ls == end_signal(st):
                verdict = "LINUX"
                note = "        plain Linux (qemu-aarch64 -L) ends it with the same signal %d: the file's own fault" % ls
            else:
                note = "        plain Linux (qemu-aarch64 -L) %s" % (
                    "did not finish" if ls is None else "ends it with signal %d" % ls if ls else "runs it to the end")
        counts[verdict] = counts.get(verdict, 0) + 1
        if verdict != "ok" or (a.verbose and lines and st):
            print("%-7s %s %s%s" % (verdict, kind, path, "" if st is None else " (status %s)" % st))
            for l in lines[-12:]:
                print("        " + l)
            if note:
                print(note)
    for p in fixed:
        print("ET_EXEC %s: a fixed-address program, which the loader cannot place (only PIE programs run)" % p)
    for p in odd:
        print("skipped %s: LD_PRELOAD cannot name it (a space or colon)" % p)
    bad = sum(v for k, v in counts.items() if k not in ("ok", "LINUX"))
    print("== %d mapped, %d failed (%s); %d fault on Linux too; %d fixed-address programs; %.0f s" %
          (counts.get("ok", 0), bad, ", ".join("%s %d" % (k, v) for k, v in sorted(counts.items())
                                                if k not in ("ok", "LINUX")) or "none",
           counts.get("LINUX", 0), len(fixed), __import__("time").time() - sw.started))
    return 1 if bad else 0


def list_kind(e, mode):
    """A program the loader can run itself (exec.c); a fixed-address one,
    which it cannot place; or anything else, which ld.so maps (mm.c):
    libraries, plugins, static PIEs."""
    if e.type == ET_EXEC:
        return "fixed"
    return "exe" if e.interp and mode & 0o111 else "lib"


def main():
    if len(sys.argv) >= 2 and sys.argv[1] == "run":
        sys.exit(cmd_run(sys.argv[2:]))
    if len(sys.argv) < 3 or sys.argv[1] not in ("list", "check"):
        raise SystemExit(__doc__)
    what, sources = sys.argv[1], sys.argv[2:]
    n = bad = 0
    for src, p, mode, e, size in elfs(sources):
        n += 1
        if what == "list":
            print("%s %s" % (list_kind(e, mode), p))
            continue
        if e.type == ET_EXEC:
            print("%s: %s: not position-independent (ET_EXEC): the loader runs PIE programs only" % (src, p))
            continue
        for way, err in model(e, size):
            bad += 1
            print("%s: %s: %s: %s" % (os.path.basename(src), p, way, err))
    if what == "check":
        print("%d ELF files, %d failures" % (n, bad), file=sys.stderr)
        sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
