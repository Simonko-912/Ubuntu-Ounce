#!/usr/bin/env python3
"""Checks that an NRO's code cannot reach an SVC that kaiHEN does not allow.

    python3 -I tools/check_svc.py switch/cordial-probe.elf [more .elf files]
    python3 -I tools/check_svc.py --self-test DIR

Under kaiHEN the process may make only SVCs 0x01-0x29, 0x2c, 0x2d, 0x32-0x36
and 0x80. Any other SVC raises an exception that ends the process (trap.c
emulates svc #0, Linux's system call, and nothing else). libounce links in
wrappers for many disallowed SVCs, so a program is safe only if its code
never reaches them, or reaches them only behind a check made at run time,
such as envIsSyscallHinted.

For each ELF (the .elf beside the .nro) the audit:
- disassembles it with llvm-objdump and finds every svc instruction and its
  function: the nearest function symbol at or before it. A label without a
  type (STT_NOTYPE) does not start a function, so its code counts as part of
  the function before it.
- builds a call graph from direct branches (bl, and b, b.cond, cbz, cbnz,
  tbz and tbnz into another function), and from each function that does not
  end in a branch, a trap or zero padding into the next one, which it falls
  into;
- walks it from these roots: the entry point, main, the exception and thread
  entries, each function in .preinit_array, .init_array and .fini_array, and
  each function holding an address that another function computes, that a
  pointer in data holds or that a PC-relative offset table names. Indirect
  calls are not followed: every function they could reach is a root.
  The addresses computed are those of adr, and of adrp with the add that
  completes it, also when a jump carries the adrp's register to the add
  (into another function, such as a .cold part, or back to an add laid out
  before the adrp). In a position-independent ELF the pointers in data are
  the words its dynamic relocations fill; in any other ELF, every aligned
  word. An offset table is a run of 32-bit words at a computed address in
  data that, read relative to that address or to themselves, each land on a
  function's start. If the ELF was linked with -Wl,-q (--emit-relocs), each
  relocation outside .eh_frame that is not a branch and points into another
  function's code makes that function a root too.

A reachable svc outside the allowed set fails the audit unless
tools/svc_allowlist.txt covers it: its function lists its number, or every
path from a root to it passes through a function that lists its number (the
rules are at the top of that file). The table lists each disallowed svc:
number, address, function, verdict, and one call path from a root when it is
reachable.

Exit status: 0 when the audit passes; 1 when a reachable disallowed svc is
not covered, or when the devkit is not the one the allowlist's devkit: lines
name; 2 when the audit could not run. --self-test writes small ELFs in DIR
(made here, so it needs no devkit) and checks the audit's verdicts on them.
"""
import argparse
import bisect
import collections
import os
import re
import struct
import subprocess
import sys
import threading

# kaiHEN's SVC policy for the process.
ALLOWED = frozenset([*range(0x01, 0x2A), 0x2C, 0x2D, *range(0x32, 0x37), 0x80])
ALLOWED_TEXT = "0x01-0x29, 0x2c, 0x2d, 0x32-0x36 and 0x80"
# Entered from outside the program's own calls, besides the ELF entry point:
# crt0 calls main and, for an exception, __libnx_exception_entry (libnx's own
# entry calls __libnx_exception_handler); new threads start in libnx's
# _EntryWrap (threadCreate) and __thread_entry (pthread_create).
ROOT_NAMES = {"main": "called at start-up", "__libnx_exception_entry": "exception entry",
              "__libnx_exception_handler": "exception entry", "_EntryWrap": "thread entry",
              "__thread_entry": "thread entry"}
OBJDUMP = "/usr/bin/llvm-objdump"
ALLOWLIST = os.path.join(os.path.dirname(os.path.abspath(__file__)), "svc_allowlist.txt")
DEVKIT_VERSION = "ounce-devkit-version.txt"  # in the devkitPro folder

ET_EXEC, ET_DYN = 2, 3
SHT_PROGBITS, SHT_SYMTAB, SHT_STRTAB, SHT_RELA, SHT_NOBITS, SHT_INIT_ARRAY, SHT_RELR = 1, 2, 3, 4, 8, 14, 19
ROOT_ARRAYS = {14: ".init_array", 15: ".fini_array", 16: ".preinit_array"}  # by section type
SHF_WRITE, SHF_ALLOC, SHF_EXECINSTR, SHF_INFO_LINK = 1, 2, 4, 0x40
SHN_UNDEF, SHN_ABS = 0, 0xFFF1
STT_NOTYPE, STT_FUNC, STT_SECTION, STT_TLS, STT_GNU_IFUNC = 0, 2, 3, 6, 10
R_AARCH64_RELATIVE, R_AARCH64_IRELATIVE = 1027, 1032
R_SYMBOL = (257, 1025, 1026)  # ABS64, GLOB_DAT, JUMP_SLOT: the symbol's value plus the addend
R_BRANCH = (279, 280, 282, 283)  # TSTBR14, CONDBR19, JUMP26, CALL26: the call graph has them
R_PREL = (260, 261, 262)  # PREL64, PREL32, PREL16: the addend may hold the place's distance from a table
BRANCHES = ("b", "bl", "cbz", "cbnz", "tbz", "tbnz")  # and b.cond, bc.cond
# After these the next instruction does not run, so a function that ends in
# one does not fall into the next. So do data and words that do not decode.
STOPS = frozenset(("b", "br", "braa", "brab", "braaz", "brabz", "ret", "retaa", "retab", "eret", "eretaa",
                   "eretab", "udf", "brk", "hlt", ".word", ".short", ".byte", "<unknown>"))
# Instructions whose first operand is not a register they set: stores,
# compares, branches, system instructions, and atomics whose first operand is
# the value they store. Any other sets its first operand, and the ldp family
# its second too, so an adrp page the register held is gone. A call (bl, blr)
# sets the registers a callee may change: x0-x18 and x30.
KEEPS = frozenset(("cmp", "cmn", "tst", "ccmp", "ccmn", "fcmp", "fcmpe", "fccmp", "fccmpe", "b", "bl", "br", "blr",
                   "braa", "brab", "braaz", "brabz", "blraa", "blrab", "blraaz", "blrabz", "cbz", "cbnz", "tbz",
                   "tbnz", "nop", "svc", "hvc", "smc", "msr", "sys", "dc", "ic", "tlbi", "at", "dmb", "dsb", "isb",
                   "sb", "bti", "hint", "clrex", "yield", "wfe", "wfi", "sev", "sevl", "csdb")) | STOPS
KEEPS_PREFIXES = ("st", "b.", "bc.", "ret", "prf", "ldadd", "ldclr", "ldeor", "ldset", "ldsmax", "ldsmin",
                  "ldumax", "ldumin", "swp")
PAIRS = ("ldp", "ldnp", "ldxp", "ldaxp")
CALLS = frozenset(("bl", "blr", "blraa", "blrab", "blraaz", "blrabz"))
CALL_CLOBBERED = frozenset([*(f"x{i}" for i in range(19)), "x30"])
# An svc instruction (0xd4000001 | imm16 << 5) as little-endian bytes. A
# lookahead, so that a match at an unaligned offset cannot hide an aligned one.
SVC_BYTES = re.compile(b"(?=[\x01\x21\x41\x61\x81\xa1\xc1\xe1][\x00-\xff][\x00-\x1f]\xd4)")

UNREACHABLE, ALLOWED_BY, FAIL = "unreachable", "allowed", "FAIL: reachable and not allowed"

Section = collections.namedtuple("Section", "name type flags addr off size link info")
Symbol = collections.namedtuple("Symbol", "name value info shndx size")
Functions = collections.namedtuple("Functions", "starts names by_name")
# An allowlist entry: the SVC numbers a function's check covers, and where the check is.
Entry = collections.namedtuple("Entry", "numbers reason")


class AuditError(Exception):
    pass


def cstr(d, off):
    return d[off:d.index(b"\0", off)].decode("utf-8", "replace")


class Elf:
    """The parts of an arm64 ELF file the audit reads."""

    def __init__(self, path):
        try:
            with open(path, "rb") as f:
                d = f.read()
        except OSError as e:
            raise AuditError(f"{path}: {e.strerror}")
        if d[:4] != b"\x7fELF" or d[4:6] != b"\x02\x01" or struct.unpack_from("<H", d, 18)[0] != 183:
            raise AuditError(f"{path}: not a little-endian arm64 ELF file")
        self.path, self.d = path, d
        self.type, = struct.unpack_from("<H", d, 16)
        self.entry, = struct.unpack_from("<Q", d, 24)
        shoff, = struct.unpack_from("<Q", d, 40)
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", d, 58)
        raw = [struct.unpack_from("<IIQQQQII", d, shoff + i * shentsize) for i in range(shnum)]
        names = raw[shstrndx][4] if raw else 0
        self.sections = [Section(cstr(d, names + r[0]), *r[1:]) for r in raw]
        self.code_index = {i for i, s in enumerate(self.sections)
                           if s.flags & SHF_EXECINSTR and s.type != SHT_NOBITS and s.size}
        self.code = [self.sections[i] for i in sorted(self.code_index)]
        # Allocated sections with contents, by address, to read words at run-time addresses.
        self.mapped = sorted((s.addr, s.addr + s.size, s) for s in self.sections
                             if s.flags & SHF_ALLOC and s.type != SHT_NOBITS and s.size)
        self._symbols = {}

    def section_at(self, addr):
        i = bisect.bisect_right(self.mapped, (addr, float("inf"))) - 1
        if i >= 0 and addr < self.mapped[i][1]:
            return self.mapped[i][2]
        return None

    def in_code(self, addr):
        s = self.section_at(addr)
        return s is not None and bool(s.flags & SHF_EXECINSTR)

    def word(self, addr, size=8):
        """The 64-bit word, or the signed 32-bit one, at addr."""
        s = self.section_at(addr)
        if s is None or addr + size > s.addr + s.size:
            return None
        return struct.unpack_from("<Q" if size == 8 else "<i", self.d, s.off + addr - s.addr)[0]

    def symbols(self, section):
        """The symbols of a symbol table section."""
        out = self._symbols.get(section.off)
        if out is None:
            names, out = self.sections[section.link].off, []
            for i in range(0, section.size, 24):
                st_name, info, _, shndx, value, size = struct.unpack_from("<IBBHQQ", self.d, section.off + i)
                out.append(Symbol(cstr(self.d, names + st_name), value, info, shndx, size))
            self._symbols[section.off] = out
        return out

    def functions(self):
        """Sorted function starts, the names of each (preferred first), and the
        starts each name stands for in the allowlist. The starts are the
        function symbols in code, the entry point and each code section's
        start, so that every instruction belongs to a function. A zero-size
        function symbol at a sized function's start (GCC leaves one for a
        function whose body is empty) is a name of that function, but does
        not stand for it."""
        symtab = next((s for s in self.sections if s.type == SHT_SYMTAB), None)
        if symtab is None:
            raise AuditError(f"{self.path}: no symbol table (stripped?): the audit needs the .elf")
        funcs, others = collections.defaultdict(set), collections.defaultdict(set)
        for sym in self.symbols(symtab):
            if sym.shndx not in self.code_index or not sym.name or sym.name.startswith("$"):
                continue
            rank = {1: 0, 2: 1}.get(sym.info >> 4, 2)  # global, weak, then local
            if sym.info & 0xF in (STT_FUNC, STT_GNU_IFUNC):
                funcs[sym.value].add((sym.size == 0, rank, sym.name))
            else:
                others[sym.value].add((True, rank, sym.name))
        if self.in_code(self.entry) and self.entry not in funcs:
            funcs[self.entry] = others.get(self.entry) or {(True, 0, "<entry>")}
        for s in self.code:
            if s.addr not in funcs:
                funcs[s.addr] = {(True, 3, f"<{s.name}>")}
        starts = sorted(funcs)
        names, by_name = [], collections.defaultdict(set)
        for i, a in enumerate(starts):
            syms = sorted(funcs[a])
            names.append([n for _, _, n in syms])
            sized = not syms[0][0]
            for empty, _, n in syms:
                if not (empty and sized):
                    by_name[n].add(i)
        return Functions(starts, names, by_name)

    def relocated(self):
        """The words the dynamic relocations fill: address -> value less the load base."""
        out = {}
        for s in self.sections:
            if not s.flags & SHF_ALLOC:
                continue
            body = self.d[s.off:s.off + s.size]
            if s.type == SHT_RELR:
                where = 0
                for entry, in struct.iter_unpack("<Q", body):
                    if not entry & 1:
                        out[entry] = self.word(entry)
                        where = entry + 8
                        continue
                    for bit in range(63):
                        if entry >> (bit + 1) & 1:
                            out[where + 8 * bit] = self.word(where + 8 * bit)
                    where += 63 * 8
            elif s.type == SHT_RELA:
                syms = self.symbols(self.sections[s.link]) if s.link else []
                for offset, info, addend in struct.iter_unpack("<QQq", body):
                    rtype, sym = info & 0xFFFFFFFF, info >> 32
                    if rtype in (R_AARCH64_RELATIVE, R_AARCH64_IRELATIVE):
                        out[offset] = addend
                    elif rtype in R_SYMBOL and sym < len(syms) and syms[sym].shndx:
                        out[offset] = syms[sym].value + addend
        return out

    def pointers(self):
        """Words in the image that may hold a code address: address -> value."""
        relocated = self.relocated()
        if self.type == ET_DYN:
            # Loaded at an address unknown at link time, so every pointer it
            # stores is one the relocations fill.
            return relocated
        out = {}
        for start, end, s in self.mapped:
            first = (start + 7) & ~7
            body = self.d[s.off + first - start:s.off + end - start]
            for i, (value,) in enumerate(struct.iter_unpack("<Q", body[:len(body) & ~7])):
                out[first + 8 * i] = value
        out.update(relocated)
        return out

    def link_relocations(self):
        """The relocations a link with -Wl,-q (--emit-relocs) keeps in the ELF:
        (place, target) of each in an allocated section, except branches, which
        the call graph has, and those in .eh_frame, which names each function
        it describes but calls none. None when the ELF has none."""
        out = None
        for s in self.sections:
            if s.type != SHT_RELA or s.flags & SHF_ALLOC or not 0 < s.info < len(self.sections):
                continue
            applies_to = self.sections[s.info]
            if not applies_to.flags & SHF_ALLOC:
                continue  # debug information
            out = out or []
            if applies_to.name == ".eh_frame":
                continue
            syms = self.symbols(self.sections[s.link])
            for offset, info, addend in struct.iter_unpack("<QQq", self.d[s.off:s.off + s.size]):
                rtype, sym = info & 0xFFFFFFFF, info >> 32
                # Below 257: none; from 512: TLS offsets and dynamic relocations.
                if rtype in R_BRANCH or not 257 <= rtype < 512 or sym >= len(syms):
                    continue
                target = syms[sym]
                if target.shndx in (SHN_UNDEF, SHN_ABS) or target.info & 0xF == STT_TLS:
                    continue
                # In a table of offsets (.word handler - table), the addend holds
                # the entry's distance from the table: the symbol is the target.
                named = rtype in R_PREL and target.info & 0xF != STT_SECTION
                out.append((offset, target.value + (0 if named else addend)))
        return out

    def offset_table(self, base, is_start):
        """The entries of a table of 32-bit PC-relative offsets at base, as a
        hand-written dispatch table has (.word handler - table): the words
        from base on, read relative to base or to themselves, while each lands
        on a function start. (address, target) of each."""
        out = []
        if base % 4 or self.in_code(base):
            return out
        for relative_to_self in (False, True):
            at = base
            while True:
                offset = self.word(at, 4)
                target = None if offset is None else (at if relative_to_self else base) + offset
                if target not in is_start:
                    break
                out.append((at, target))
                at += 4
        return out

    def raw_svcs(self):
        """Address -> number of every aligned code word that encodes an svc."""
        out = {}
        for s in self.code:
            body = self.d[s.off:s.off + s.size]
            for m in SVC_BYTES.finditer(body):
                if (s.addr + m.start()) % 4 == 0:
                    out[s.addr + m.start()] = struct.unpack_from("<I", body, m.start())[0] >> 5 & 0xFFFF
        return out


def operands(parts):
    """An instruction's operands, without llvm-objdump's <symbol> and comment."""
    return parts[2].split(" <", 1)[0].split("//", 1)[0].strip() if len(parts) > 2 else ""


def x_register(operand):
    """The x register an operand names (w0 is the low half of x0), or None."""
    operand = operand.strip()
    if operand[:1] in ("x", "w") and operand[1:].isdigit():
        return "x" + operand[1:]
    return None


def set_by(ops, addr, pages, written):
    """Notes that the instruction at addr sets the registers these operands name."""
    for operand in ops:
        reg = x_register(operand)
        if reg:
            written[reg] = addr
            if reg in pages:
                del pages[reg]


def disassemble(elf, objdump, starts):
    """llvm-objdump's reading of the code: svc instructions (address ->
    number), edges between functions (indices into starts: branches, and
    falls from the end of one into the next) and the addresses the code
    computes (address -> {function computing it: where it first does})."""
    try:
        proc = subprocess.Popen([objdump, "-d", "--no-show-raw-insn", elf.path], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True, errors="replace")
    except OSError as e:
        raise AuditError(f"cannot run {objdump}: {e.strerror}")
    errors = []
    drain = threading.Thread(target=lambda: errors.append(proc.stderr.read()))
    drain.start()
    svcs, edges, computed = {}, collections.defaultdict(set), {}
    cur, lo, hi = -1, 0, -1  # the function being read, and its addresses
    pages, written = {}, {}  # adrp pages in its registers; register -> where it was last set in it
    called = -1  # where it last made a call, which sets x0-x18 and x30
    tail, end = None, None  # the last instruction read that is not a nop, and the address after the last
    carried = collections.defaultdict(list)  # function -> adrp pages that jumps into it carry
    loops = collections.defaultdict(list)  # function -> (target, address, adrp pages) of each jump back in it
    unpaired = []  # (address, function, register, immediate, where the register was last set) of adds
    started, done, line = False, False, ""  # whose register held no page

    def take(value, addr, f):
        computed.setdefault(value, {}).setdefault(f, addr)

    try:
        for line in proc.stdout:
            if not started:
                started = line.startswith("Disassembly of section")
                continue
            parts = line.rstrip("\n").split("\t")
            colon = parts[0].find(":")
            if len(parts) < 2 or colon < 0:
                continue  # headers, and the ... of skipped zeros
            addr = int(parts[0][:colon], 16)
            mnemonic = parts[1].strip()
            if not lo <= addr < hi:
                f = bisect.bisect_right(starts, addr) - 1
                lo, hi = (starts[f] if f >= 0 else -1), (starts[f + 1] if f + 1 < len(starts) else float("inf"))
                if f != cur:
                    # The last function falls into this one if it ends right
                    # before it on an instruction that lets the next one run.
                    if tail is not None and tail not in STOPS and addr == end and f == cur + 1 >= 1:
                        edges[cur].add(f)
                        if pages:
                            carried[f].append(dict(pages))
                    cur, pages, written, called, tail = f, {}, {}, -1, None
            if addr != end:
                tail = None  # zeros were skipped
            if mnemonic != "nop":
                tail = mnemonic
            end, f = addr + 4, cur
            if mnemonic == "svc":
                svcs[addr] = int(operands(parts).lstrip("#"), 0)
            elif mnemonic == "adrp":
                reg, page = operands(parts).split(", ")
                set_by([reg], addr, pages, written)
                pages[reg] = int(page, 16)
            elif mnemonic == "adr":
                reg, value = operands(parts).split(", ")
                take(int(value, 16), addr, f)
                set_by([reg], addr, pages, written)
            elif mnemonic == "add":
                fields = operands(parts).split(", ")
                if len(fields) >= 3 and fields[2].startswith("#"):
                    imm = int(fields[2][1:], 0) << (12 if fields[3:] == ["lsl #12"] else 0)
                    if fields[1] in pages:
                        take(pages[fields[1]] + imm, addr, f)
                    elif fields[1][:1] == "x" and x_register(fields[1]):
                        last_set = max(written.get(fields[1], -1), called if fields[1] in CALL_CLOBBERED else -1)
                        unpaired.append((addr, f, fields[1], imm, last_set))
                set_by(fields[:1], addr, pages, written)
            elif mnemonic in BRANCHES or mnemonic.startswith(("b.", "bc.")):
                target = int(operands(parts).rsplit(",", 1)[-1], 16)
                to = bisect.bisect_right(starts, target) - 1 if elf.in_code(target) else None
                if to is not None and to != f:
                    edges[f].add(to)
                    if mnemonic != "bl" and pages:
                        carried[to].append(dict(pages))
                elif to == f and target <= addr and pages:
                    loops[f].append((target, addr, dict(pages)))
            elif mnemonic not in KEEPS and not mnemonic.startswith(KEEPS_PREFIXES) and len(parts) > 2:
                set_by(parts[2].split(", ", 2)[:2 if mnemonic.startswith(PAIRS) else 1], addr, pages, written)
            if mnemonic in CALLS:
                called = addr
                for reg in CALL_CLOBBERED.intersection(pages):
                    del pages[reg]
        done = True
    except (ValueError, IndexError):
        raise AuditError(f"{elf.path}: llvm-objdump's line not understood: {line.strip()}") from None
    finally:
        if not done:
            proc.kill()  # it may be blocked writing the rest
        proc.wait()
        drain.join()
    if proc.returncode:
        raise AuditError(f"{objdump} failed on {elf.path}: {errors[0].strip()}")
    if not edges:
        raise AuditError(f"{elf.path}: no calls found in llvm-objdump's output: its format was not understood")
    # An add whose register held no page in address order may complete an
    # adrp that a jump carries to it, when nothing sets the register on the
    # way: into its function, or back to an earlier address in it.
    for addr, f, reg, imm, last_set in unpaired:
        for state in carried.get(f, ()) if last_set < 0 else ():
            if reg in state:
                take(state[reg] + imm, addr, f)
        for target, at, state in loops.get(f, ()):
            if last_set < target <= addr < at and reg in state:
                take(state[reg] + imm, addr, f)
    return svcs, edges, computed


class Row:
    """One disallowed svc and the audit's verdict on it."""

    def __init__(self, addr, number, function, data):
        self.addr, self.number, self.function, self.data = addr, number, function, data
        self.verdict, self.reasons, self.path = UNREACHABLE, [], []


class Result:
    def __init__(self, path, functions, reachable, svcs, relocations):
        self.path, self.functions, self.reachable, self.svcs = path, functions, reachable, svcs
        self.relocations, self.rows = relocations, []


def walk(roots, edges, stop=frozenset()):
    """Breadth-first from the roots, not past the functions in stop (reached,
    but not followed): function -> the one it is first reached from."""
    parent = dict.fromkeys(roots)
    queue = collections.deque(roots)
    while queue:
        f = queue.popleft()
        if f in stop:
            continue
        for g in sorted(edges.get(f, ())):
            if g not in parent:
                parent[g] = f
                queue.append(g)
    return parent


def chain(parent, f):
    out = []
    while f is not None:
        out.append(f)
        f = parent[f]
    return out[::-1]


def audit(path, allowlist, objdump):
    """Audits one ELF file against an allowlist (function name -> Entry)."""
    elf = Elf(path)
    starts, names, by_name = elf.functions()
    svcs, edges, computed = disassemble(elf, objdump, starts)
    raw = elf.raw_svcs()
    wrong = [a for a in svcs if raw.get(a) != svcs[a]]
    if wrong:
        raise AuditError(f"{path}: llvm-objdump's svc at {wrong[0]:#x} does not match the code there")
    # Words with an svc encoding that llvm-objdump shows as data (the mapping
    # symbols say so) are audited too, in case they run after all.
    sites = {a: (n, a not in svcs) for a, n in raw.items()}

    def function(addr):
        """The function whose code holds addr; None outside the code."""
        return bisect.bisect_right(starts, addr) - 1 if addr is not None and elf.in_code(addr) else None

    def callee(addr):
        """The function that a branch to addr runs: None unless addr is an
        instruction's address (aligned) in the code."""
        return function(addr) if addr is not None and addr % 4 == 0 else None

    def where(addr):
        f = function(addr)
        if f is not None:
            return names[f][0]
        s = elf.section_at(addr)
        return s.name if s else "?"

    roots = {}  # function -> why it is a root, in the order the walk starts from them

    def root(f, why):
        if f is not None and f not in roots:
            roots[f] = why

    root(callee(elf.entry), "entry point")
    for i, aliases in enumerate(names):
        for name in aliases:
            if name in ROOT_NAMES:
                root(i, ROOT_NAMES[name])
    pointers = elf.pointers()
    for s in elf.sections:
        if s.type in ROOT_ARRAYS:
            for at in range(s.addr, s.addr + s.size, 8):
                root(callee(pointers.get(at, elf.word(at))), ROOT_ARRAYS[s.type])
    # A function holding an address that another computes or stores may be
    # called, from wherever the address goes.
    taken = sorted((at, f, value) for value, by in computed.items() for f, at in by.items())
    for at, f, value in taken:
        g = callee(value)
        if g is not None and g != f:
            root(g, f"address taken in {names[f][0]}")
    relocations = elf.link_relocations()
    for at, value in relocations or ():
        g = callee(value)
        if g is not None and g != function(at):
            root(g, f"address in a relocation at {at:#x} in {where(at)}")
    for at, value in sorted(pointers.items()):
        g = callee(value)
        if g is not None and g != function(at):
            root(g, f"pointer at {at:#x} in {where(at)}")
    is_start, tables = set(starts), {}
    index = {a: i for i, a in enumerate(starts)}
    for at, f, value in taken:
        if function(value) is None:
            if value not in tables:
                tables[value] = elf.offset_table(value, is_start)
            for entry, target in tables[value]:
                if index[target] != f:
                    root(index[target], f"offset at {entry:#x} in {where(entry)}, in a table {names[f][0]} uses")

    parent = walk(roots, edges)
    callers = collections.defaultdict(list)
    for f in sorted(edges):
        if f in parent:
            for g in edges[f]:
                callers[g].append(f)

    listed = collections.defaultdict(dict)  # function -> {svc number: the allowlist entry listing it}
    for name in sorted(allowlist):
        hits = by_name.get(name, ())
        if len(hits) > 1:
            at = ", ".join(f"{starts[i]:#x}" for i in sorted(hits))
            raise AuditError(f"{path}: the allowlist's {name} names {len(hits)} functions (at {at}); "
                             f"an entry must name one")
        for f in hits:
            for n in allowlist[name].numbers:
                listed[f][n] = name

    walks = {}  # svc number -> what the roots reach without passing a function that lists it

    def unguarded(n):
        if n not in walks:
            walks[n] = walk(roots, edges, {f for f in listed if n in listed[f]})
        return walks[n]

    def guards(f, n):
        """The functions that list n nearest f on the paths to it, and the
        functions on the way."""
        found, seen, todo = set(), {f}, [f]
        while todo:
            for c in callers[todo.pop()]:
                if c not in seen:
                    seen.add(c)
                    if n in listed[c]:
                        found.add(c)
                    else:
                        todo.append(c)
        return found, seen

    def down(b, f, n, seen):
        """A path from b to f through the functions in seen that do not list n."""
        prev, queue = {b: None}, collections.deque([b])
        while queue:
            g = queue.popleft()
            if g == f:
                break
            if g != b and n in listed[g]:
                continue
            for h in sorted(edges.get(g, ())):
                if h in seen and h not in prev:
                    prev[h] = g
                    queue.append(h)
        return chain(prev, f)[1:]

    result = Result(path, len(starts), len(parent), len(sites), relocations is not None)
    for addr in sorted(sites):
        number, data = sites[addr]
        if number in ALLOWED:
            continue
        f = function(addr)
        row = Row(addr, number, names[f][0], data)
        result.rows.append(row)
        if f not in parent:
            continue
        if number in listed[f]:
            row.verdict, row.reasons, path = ALLOWED_BY, [listed[f][number]], chain(parent, f)
        elif f in unguarded(number):
            row.verdict, path = FAIL, chain(unguarded(number), f)
        else:
            # Each path from a root passes a function that lists the number:
            # the check is in the caller, as for libounce's SVC wrappers.
            found, seen = guards(f, number)
            b = min(found, key=lambda c: (len(chain(parent, c)), c))
            row.verdict, row.reasons = ALLOWED_BY, sorted({listed[c][number] for c in found})
            path = chain(parent, b) + down(b, f, number, seen)
        row.path = [names[path[0]][0] + f" ({roots[path[0]]})"] + [names[g][0] for g in path[1:]]
    return result


class Allowlist:
    """tools/svc_allowlist.txt: the entries (function name -> Entry), and the
    devkit their checks were read in (component -> version)."""

    def __init__(self, path, entries, devkit):
        self.path, self.entries, self.devkit = path, entries, devkit


def read_allowlist(path):
    entries, devkit = {}, {}
    try:
        with open(path, encoding="utf-8") as f:
            lines = f.read().splitlines()
    except OSError as e:
        raise AuditError(f"{path}: {e.strerror}")
    for n, line in enumerate(lines, 1):
        fields = line.split(None, 2)
        if not fields or fields[0].startswith("#"):
            continue
        if fields[0] == "devkit:":
            if len(line.split()) != 3:
                raise AuditError(f"{path}:{n}: a devkit: line is 'devkit: COMPONENT VERSION', "
                                 f"as a line of the devkit's {DEVKIT_VERSION}")
            if fields[1] in devkit:
                raise AuditError(f"{path}:{n}: devkit: {fields[1]} is given twice")
            devkit[fields[1]] = fields[2].strip()
            continue
        if len(fields) < 3:
            raise AuditError(f"{path}:{n}: {fields[0]}: an entry is 'FUNCTION NUMBERS REASON'")
        numbers = set()
        for text in fields[1].split(","):
            try:
                number = int(text, 0)
            except ValueError:
                raise AuditError(f"{path}:{n}: {fields[0]}: {fields[1]!r} is not a list of SVC numbers "
                                 f"(such as 0x30,0x31)") from None
            if number in ALLOWED or not 0 <= number <= 0xFFFF or number in numbers:
                raise AuditError(f"{path}:{n}: {fields[0]}: {text} is not an SVC outside {ALLOWED_TEXT}, "
                                 f"or is listed twice")
            numbers.add(number)
        if fields[0] in entries:
            raise AuditError(f"{path}:{n}: {fields[0]} is listed twice")
        entries[fields[0]] = Entry(frozenset(numbers), fields[2].strip())
    return Allowlist(path, entries, devkit)


def devkit_changes(allowlist, devkitpro):
    """The allowlist's devkit: lines that the devkit in devkitpro does not match."""
    if not allowlist.devkit:
        return []
    path = os.path.join(devkitpro, DEVKIT_VERSION)
    try:
        with open(path, encoding="utf-8") as f:
            have = {fields[0]: " ".join(fields[1:]) for fields in map(str.split, f) if len(fields) >= 2}
    except OSError as e:
        raise AuditError(f"{path}: {e.strerror}: the allowlist's devkit: lines are checked against it "
                         f"(set DEVKITPRO, or give --devkit)")
    return [f"{c} {v}, but the devkit has {f'{c} {have[c]}' if c in have else f'no {c}'}"
            for c, v in allowlist.devkit.items() if have.get(c) != v]


def numbers_text(numbers):
    return ",".join(f"{n:#x}" for n in sorted(numbers))


def report(result, allowlist):
    print(f"check_svc: {result.path}: {result.svcs} svc instructions, {len(result.rows)} outside {ALLOWED_TEXT}; "
          f"{result.reachable} of {result.functions} functions reachable, from roots found in the code"
          f"{', data and -Wl,-q relocations' if result.relocations else ' and data'}")
    if not result.rows:
        return
    functions = [r.function + " (data word)" * r.data for r in result.rows]
    width = max(map(len, functions))
    print(f"  {'svc':<7}{'address':<11}{'function':<{width}}  verdict, and a call path from a root")
    for r, function in zip(result.rows, functions):
        verdict = "allowed by " + ", ".join(r.reasons) if r.reasons else r.verdict
        print(f"  {r.number:<#7x}{r.addr:<#11x}{function:<{width}}  {verdict}")
        if r.path:
            print(f"  {'':<18}{' > '.join(r.path)}")
    for name in sorted({n for r in result.rows for n in r.reasons}):
        print(f"  {name} {numbers_text(allowlist[name].numbers)}: {allowlist[name].reason}")


# The self-test's programs, in a small assembly language. A line "name: kind"
# puts a label: kind func makes a sized global function symbol, local a local
# one (named as the word after it, if there is one), func0 a zero-size one,
# notype a global symbol without a type, and nothing no symbol. An indented
# line is an instruction or a data word.
START = """
_start: func
    bl main
    b _start
"""
PLAIN = START + """
main: func
    bl guarded
{main}
    b svcGetInfo
guarded: func
    cbz x0, guarded_done
    b svcCreateCodeMemory
guarded_done:
    ret
unused: func
    b svcMapProcessCodeMemory
by_pointer: func
    svc 0x52
    ret
svcGetInfo: func
    svc 0x29
    ret
svcCreateCodeMemory: func
    svc 0x4b
    ret
svcMapProcessCodeMemory: func
    svc 0x77
    ret
"""
SYSTEM = START + """
main: func
    bl test_system
    ret
test_system: func
    cbz x0, test_system_done
    bl svcGetResourceLimitLimitValue
    bl svcGetResourceLimitPeakValue
test_system_done:
    ret
svcGetResourceLimitLimitValue: func
    svc 0x30
    ret
svcGetResourceLimitPeakValue: func
    svc 0x37
    ret
"""
TMEM = START + """
main: func
    bl tmemClose
{main}
    ret
tmemClose: func
    cbz x1, tmemClose_done
    bl tmemUnmap
tmemClose_done:
    ret
tmemUnmap: func
    bl svcUnmapTransferMemory
    ret
svcUnmapTransferMemory: func
    svc 0x52
    ret
"""
TRAPS = START + """
main: func
    bl test_traps
{main}
    ret
test_traps: func
    svc 0x0
    adrp x0, raw_sleep_thread
    add x0, x0, :lo12:raw_sleep_thread
    svc 0x77
    ret
raw_sleep_thread: func
    bl raw_nanosleep
    ret
raw_nanosleep: func
    svc 0x0
    ret
jit_a: func
    bl svcControlCodeMemory
    ret
jit_b: func
    b svcControlCodeMemory
svcControlCodeMemory: func
    svc 0x4c
    ret
"""
NOTYPE = START + """
main: func
{main}
    adrp x0, raw_entry
    add x0, x0, :lo12:raw_entry
    blr x0
    ret
{before}: func
    ret
raw_entry: notype
    svc 0x77
    ret
"""
SELF = START + """
main: func
    ret
dispatch: func
    adr x1, dispatch_case
    br x1
dispatch_case:
    svc 0x77
    ret
"""
SHARED = START + """
cleanup: func
    adr x1, cleanup
    svc 0x77
    ret
main: func
    adr x0, cleanup
    ret
"""
FALL = START + """
main: func
    bl prologue
    ret
prologue: func
    mov x1, #1
{pad}
do_map: func
    svc 0x77
    ret
"""
HANDLER = """
handler: func
    svc 0x77
    ret
"""
TABLE = START + """
main: func
    adr x1, table
    ldrsw x2, [x1]
    add x2, x1, x2
    br x2
other: func
    ret
""" + HANDLER
SPLIT = START + """
main: func
    adrp x0, handler
    b main_cold
""" + HANDLER + """
main_cold: local main.cold
    add x0, x0, :lo12:handler
    br x0
"""
BACKWARD = START + """
main: func
    b main_2
main_1:
    add x1, x0, :lo12:handler
    br x1
main_2:
    adrp x0, handler
    b main_1
""" + HANDLER
COPIED = START + """
main: func
    adrp x0, handler
    mov x3, x0
    add x3, x3, :lo12:handler
    br x3
""" + HANDLER
ALIAS = START + """
main: func
    bl real
    ret
stub: func0
real: func
    svc 0x77
    ret
"""
TWICE = START + """
main: func
    bl helper_1
    bl helper_2
    ret
helper_1: local helper
    svc 0x77
    ret
helper_2: local helper
    ret
"""


def assemble(source, at, labels, symbols):
    """The self-test's assembly laid out from address at: (address, mnemonic,
    operands) of each instruction or data word, and the address after them.
    Adds each label to labels (name -> address), and each symbol to symbols
    ([name, address, kind, size])."""
    items, function = [], None
    for line in source.strip("\n").splitlines():
        if not line.strip():
            continue
        if not line[0].isspace():
            name, kind = line.split(":")
            kind, _, alias = kind.strip().partition(" ")
            labels[name] = at
            if kind:
                symbols.append([alias or name, at, kind, 0])
                if kind in ("func", "local", "func0"):
                    if function and function[2] != "func0":
                        function[3] = at - function[1]
                    function = symbols[-1]
            continue
        mnemonic, _, ops = line.strip().partition(" ")
        if mnemonic == ".quad":
            at = (at + 7) & ~7
        items.append((at, mnemonic, [o.strip() for o in ops.split(",")] if ops else []))
        at += 8 if mnemonic == ".quad" else 4
    if function and function[2] != "func0":
        function[3] = at - function[1]
    return items, at


def encode(mnemonic, ops, at, address):
    """An instruction's code at address at; address(label) is a label's address."""
    def reg(r):
        return 31 if r in ("sp", "xzr") else int(r[1:])

    def offset(bits, target):
        return ((target - at) >> 2) & ((1 << bits) - 1)

    if mnemonic == "svc":
        return 0xD4000001 | int(ops[0].lstrip("#"), 0) << 5
    if mnemonic in ("b", "bl"):
        return (0x94000000 if mnemonic == "bl" else 0x14000000) | offset(26, address(ops[0]))
    if mnemonic.startswith("b."):
        conds = "eq ne cs cc mi pl vs vc hi ls ge lt gt le al nv".split()
        return 0x54000000 | offset(19, address(ops[0])) << 5 | conds.index(mnemonic[2:])
    if mnemonic in ("cbz", "cbnz"):
        return (0xB4000000 if mnemonic == "cbz" else 0xB5000000) | offset(19, address(ops[1])) << 5 | reg(ops[0])
    if mnemonic in ("adrp", "adr"):
        target = address(ops[1])
        imm = (target >> 12) - (at >> 12) if mnemonic == "adrp" else target - at
        return (0x90000000 if mnemonic == "adrp" else 0x10000000) | (imm & 3) << 29 | \
            (imm >> 2 & 0x7FFFF) << 5 | reg(ops[0])
    if mnemonic == "add":
        if ops[2].startswith(":lo12:"):
            return 0x91000000 | (address(ops[2][6:]) & 0xFFF) << 10 | reg(ops[1]) << 5 | reg(ops[0])
        return 0x8B000000 | reg(ops[2]) << 16 | reg(ops[1]) << 5 | reg(ops[0])
    if mnemonic == "mov":
        if ops[1].startswith("#"):
            return 0xD2800000 | int(ops[1][1:], 0) << 5 | reg(ops[0])
        return 0xAA0003E0 | reg(ops[1]) << 16 | reg(ops[0])
    if mnemonic == "ldrsw":
        return 0xB9800000 | reg(ops[1].strip("[]")) << 5 | reg(ops[0])
    simple = {"br": 0xD61F0000, "blr": 0xD63F0000, "ret": 0xD65F03C0, "nop": 0xD503201F, "udf": 0}
    return simple[mnemonic] | (reg(ops[0]) << 5 if ops else 0)


# The relocation a link with -Wl,-q keeps for each instruction that names a label.
LINK_RELOCATION = {"bl": 283, "b": 282, "b.": 280, "cbz": 280, "cbnz": 280, "adrp": 275, "adr": 274, "add": 277}


def write_test_elf(path, text, rodata="", data="", init_array="", pie=False, relr=True, relocs=False):
    """Writes a small arm64 ELF for the self-test, laid out as the devkit
    links an NRO: text assembled from a few instructions (svc, b, bl, b.cond,
    cbz, cbnz, adrp, add, adr, mov, ldrsw, br, blr, ret, nop, udf), data
    words (.quad LABEL, .prel32 LABEL - BASE, where BASE is a label or ., and
    .word VALUE), a symbol table, in a PIE the dynamic relocations (RELR or
    RELA) that fill its pointers, and with relocs the link's own relocations,
    as -Wl,-q keeps them."""
    labels, symbols, layout = {}, [], []
    at = 0 if pie else 0x400000
    for name, stype, flags, source in [
            (".text", SHT_PROGBITS, SHF_ALLOC | SHF_EXECINSTR, text), (".rodata", SHT_PROGBITS, SHF_ALLOC, rodata),
            (".data", SHT_PROGBITS, SHF_ALLOC | SHF_WRITE, data),
            (".init_array", SHT_INIT_ARRAY, SHF_ALLOC | SHF_WRITE, init_array)]:
        if source.strip() or name == ".text":
            start = at = (at + 0xFFF) & ~0xFFF
            items, at = assemble(source, at, labels, symbols)
            layout.append((name, stype, flags, start, at, items))

    def address(label):
        return int(label, 0) if label[0].isdigit() else labels[label]

    def section_of(addr):
        return next(i for i, s in enumerate(layout) if s[3] <= addr <= s[4])

    # Symbols: the null one, a section symbol for each section, $x, the local
    # functions, then the global symbols.
    symtab = [("", 0, 0, 0, 0)] + [("", STT_SECTION, 1 + i, s[3], 0) for i, s in enumerate(layout)]
    symtab.append(("$x", STT_NOTYPE, 1, layout[0][3], 0))
    kinds = {"func": (1, STT_FUNC), "func0": (1, STT_FUNC), "local": (0, STT_FUNC), "notype": (1, STT_NOTYPE)}
    ordered = sorted(symbols, key=lambda s: kinds[s[2]][0])
    first_global = len(symtab) + sum(1 for s in ordered if not kinds[s[2]][0])
    by_label = {}
    for name, value, kind, size in ordered:
        bind, stype = kinds[kind]
        by_label.setdefault((name, value), len(symtab))
        symtab.append((name, bind << 4 | stype, 1 + section_of(value), value, size))

    def link_symbol(label):
        """The symbol and addend a relocation to a label uses: the label's
        own symbol if it has one, else its section's."""
        if (label, labels[label]) in by_label:
            return by_label[label, labels[label]], 0
        i = section_of(labels[label])
        return 1 + i, labels[label] - layout[i][3]

    link, dynamic, contents = collections.defaultdict(list), [], []
    for i, (name, stype, flags, start, end, items) in enumerate(layout):
        body = bytearray(end - start)
        for a, mnemonic, ops in items:
            if mnemonic == ".quad":
                target, pointer = address(ops[0]), ops[0] in labels
                struct.pack_into("<Q", body, a - start, 0 if pie and pointer and not relr else target)
                if pie and pointer:
                    dynamic.append((a, target))
                if relocs and pointer:
                    link[i].append((a, 257, *link_symbol(ops[0])))
            elif mnemonic == ".prel32":
                label, base = (t.strip() for t in ops[0].split(" - "))
                base_at = a if base == "." else address(base)
                struct.pack_into("<i", body, a - start, address(label) - base_at)
                if relocs:
                    sym, addend = link_symbol(label)
                    link[i].append((a, 261, sym, addend + a - base_at))
            elif mnemonic == ".word":
                struct.pack_into("<I", body, a - start, int(ops[0], 0))
            else:
                struct.pack_into("<I", body, a - start, encode(mnemonic, ops, a, address))
                rtype = LINK_RELOCATION.get("b." if mnemonic.startswith("b.") else mnemonic)
                label = ops[2][6:] if mnemonic == "add" and ops[2].startswith(":lo12:") else ops[-1] if ops else ""
                if relocs and rtype and label in labels:
                    link[i].append((a, rtype, *link_symbol(label)))
        contents.append(bytes(body))

    # Section headers: (name, type, flags, address, contents, link, info, alignment, entry size).
    headers = [("", 0, 0, 0, b"", 0, 0, 0, 0)]
    headers += [(s[0], s[1], s[2], s[3], contents[i], 0, 0, 16, 0) for i, s in enumerate(layout)]
    if dynamic:
        dyn_at = (layout[-1][4] + 0xFFF) & ~0xFFF
        if relr:
            words, todo = [], sorted(a for a, _ in dynamic)
            while todo:
                words.append(todo.pop(0))
                where = words[-1] + 8
                while todo and todo[0] - where < 63 * 8:
                    bits = 1
                    while todo and todo[0] - where < 63 * 8:
                        bits |= 1 << ((todo.pop(0) - where) // 8 + 1)
                    words.append(bits)
                    where += 63 * 8
            headers.append((".relr.dyn", SHT_RELR, SHF_ALLOC, dyn_at, struct.pack(f"<{len(words)}Q", *words),
                            0, 0, 8, 8))
        else:
            body = b"".join(struct.pack("<QQq", a, R_AARCH64_RELATIVE, t) for a, t in dynamic)
            headers.append((".rela.dyn", SHT_RELA, SHF_ALLOC, dyn_at, body, 0, 0, 8, 24))
    symtab_index = len(headers) + len(link)
    for i, entries in sorted(link.items()):
        body = b"".join(struct.pack("<QQq", a, sym << 32 | rtype, addend) for a, rtype, sym, addend in entries)
        headers.append((".rela" + layout[i][0], SHT_RELA, SHF_INFO_LINK, 0, body, symtab_index, 1 + i, 8, 24))
    strtab, body = bytearray(b"\0"), bytearray()
    for name, info, shndx, value, size in symtab:
        body += struct.pack("<IBBHQQ", len(strtab) if name else 0, info, 0, shndx, value, size)
        if name:
            strtab += name.encode() + b"\0"
    headers.append((".symtab", SHT_SYMTAB, 0, 0, bytes(body), symtab_index + 1, first_global, 8, 24))
    headers.append((".strtab", SHT_STRTAB, 0, 0, bytes(strtab), 0, 0, 1, 0))
    shstrtab, names = bytearray(b"\0"), []
    for header in headers[1:] + [(".shstrtab",)]:
        names.append(len(shstrtab))
        shstrtab += header[0].encode() + b"\0"
    headers.append((".shstrtab", SHT_STRTAB, 0, 0, bytes(shstrtab), 0, 0, 1, 0))
    out, table = bytearray(64), bytearray(64)  # room for the ELF header; the null section header
    for i, (name, stype, flags, addr, body, link_to, info, align, entsize) in enumerate(headers[1:]):
        out += b"\0" * (-len(out) % 16)
        table += struct.pack("<IIQQQQIIQQ", names[i], stype, flags, addr, len(out), len(body), link_to, info,
                             align, entsize)
        out += body
    out += b"\0" * (-len(out) % 8)
    struct.pack_into("<4sBBBBB7sHHIQQQIHHHHHH", out, 0, b"\x7fELF", 2, 1, 1, 0, 0, b"", ET_DYN if pie else ET_EXEC,
                     183, 1, labels["_start"], 0, len(out), 0, 64, 56, 0, 64, len(headers), len(headers) - 1)
    with open(path, "wb") as f:
        f.write(out + table)


def self_test(workdir, objdump):
    """Writes the programs above in their variants and checks the audit's verdicts."""
    os.makedirs(workdir, exist_ok=True)
    plain = {"guarded": [0x4B]}
    passed = {0x4B: ALLOWED_BY, 0x52: UNREACHABLE, 0x77: UNREACHABLE}
    rooted = {0x4B: ALLOWED_BY, 0x52: FAIL, 0x77: UNREACHABLE}
    traps = {"test_traps": [0x0], "raw_sleep_thread": [0x0], "jit_a": [0x4C], "jit_b": [0x4C]}
    start = "main (called at start-up)"
    # (what, (text, write_test_elf's options), allowlist (name -> numbers), the verdicts by svc number
    # or (function, number), as a verdict or (verdict, reasons), or the error the audit gives, call paths)
    cases = [
        ("unreachable disallowed svcs pass; a listed caller covers its call", (PLAIN.format(main=""),), plain,
         passed, {}),
        ("a disallowed svc that main reaches fails", (PLAIN.format(main="    bl svcMapProcessCodeMemory"),), plain,
         {**passed, 0x77: FAIL}, {0x77: [start, "svcMapProcessCodeMemory"]}),
        ("a call behind a check fails until its caller is listed", (PLAIN.format(main=""),), {},
         {**passed, 0x4B: FAIL}, {0x4B: [start, "guarded", "svcCreateCodeMemory"]}),
        ("a function whose address adrp and add compute is a root",
         (PLAIN.format(main="    adrp x0, by_pointer\n    add x0, x0, :lo12:by_pointer"),), plain, rooted,
         {0x52: ["by_pointer (address taken in main)"]}),
        ("a function whose address adr computes is a root", (PLAIN.format(main="    adr x0, by_pointer"),), plain,
         rooted, {}),
        ("a function whose address is in data is a root",
         (PLAIN.format(main=""), {"data": "    .quad by_pointer"}), plain, rooted, {}),
        ("in a PIE, a function in a pointer a RELR relocation fills is a root",
         (PLAIN.format(main=""), {"data": "    .quad svcGetInfo\n    .quad by_pointer", "pie": True}), plain,
         rooted, {}),
        ("in a PIE, a function in a pointer a RELA relocation fills is a root",
         (PLAIN.format(main=""), {"data": "    .quad by_pointer", "pie": True, "relr": False}), plain, rooted, {}),
        ("a function in .init_array is a root",
         (PLAIN.format(main=""), {"init_array": "    .quad by_pointer", "pie": True}), plain, rooted,
         {0x52: ["by_pointer (.init_array)"]}),
        # An entry covers only the numbers it lists.
        ("a listed function covers only the numbers it lists", (SYSTEM,), {"test_system": [0x30, 0x31]},
         {0x30: ALLOWED_BY, 0x37: FAIL}, {0x37: [start, "test_system", "svcGetResourceLimitPeakValue"]}),
        ("a check two calls above a wrapper covers it", (TMEM.format(main=""),), {"tmemClose": [0x52]},
         {0x52: (ALLOWED_BY, ["tmemClose"])}, {0x52: [start, "tmemClose", "tmemUnmap", "svcUnmapTransferMemory"]}),
        ("a new caller of a function below a listed one fails", (TMEM.format(main="    bl tmemUnmap"),),
         {"tmemClose": [0x52]}, {0x52: FAIL}, {0x52: [start, "tmemUnmap", "svcUnmapTransferMemory"]}),
        ("an entry for another number does not cover it", (TMEM.format(main=""),), {"tmemClose": [0x51]},
         {0x52: FAIL}, {}),
        ("a listed function's own svc of another number fails; a listed root covers what it calls",
         (TRAPS.format(main=""),), traps,
         {("test_traps", 0x0): ALLOWED_BY, ("test_traps", 0x77): FAIL,
          ("raw_nanosleep", 0x0): (ALLOWED_BY, ["raw_sleep_thread"]), 0x4C: UNREACHABLE},
         {("raw_nanosleep", 0x0): ["raw_sleep_thread (address taken in test_traps)", "raw_nanosleep"]}),
        ("a function is covered when each caller lists the number",
         (TRAPS.format(main="    bl jit_a\n    bl jit_b"),), {**traps, "test_traps": [0x0, 0x77]},
         {("test_traps", 0x0): ALLOWED_BY, 0x77: ALLOWED_BY, ("raw_nanosleep", 0x0): ALLOWED_BY,
          0x4C: (ALLOWED_BY, ["jit_a", "jit_b"])}, {}),
        # Roots and edges.
        ("code at a label without a type is the function's before it, which its address makes a root",
         (NOTYPE.format(main="", before="preceding"),), {}, {0x77: FAIL},
         {0x77: ["preceding (address taken in main)"]}),
        ("so the entry of a listed function before it does not cover it",
         (NOTYPE.format(main="    bl test_system", before="test_system"),), {"test_system": [0x30, 0x31]},
         {0x77: FAIL}, {}),
        ("an address a function computes in its own code does not make it a root", (SELF,), {},
         {0x77: UNREACHABLE}, {}),
        ("but another function computing it too does", (SHARED,), {}, {0x77: FAIL},
         {0x77: ["cleanup (address taken in main)"]}),
        ("a function that ends without a branch falls into the next", (FALL.format(pad=""),), {}, {0x77: FAIL},
         {0x77: [start, "prologue", "do_map"]}),
        ("nops do not stop the fall", (FALL.format(pad="    nop\n    nop"),), {}, {0x77: FAIL}, {}),
        ("a zero word stops it", (FALL.format(pad="    udf"),), {}, {0x77: UNREACHABLE}, {}),
        ("zero padding stops it", (FALL.format(pad="    udf\n" * 16),), {}, {0x77: UNREACHABLE}, {}),
        ("a function an offset table in data names is a root",
         (TABLE, {"rodata": "table:\n    .prel32 handler - table"}), {}, {0x77: FAIL},
         {0x77: ["handler (offset at 0x401000 in .rodata, in a table main uses)"]}),
        ("in a PIE too, and for offsets relative to themselves",
         (TABLE, {"rodata": "table:\n    .prel32 other - .\n    .prel32 handler - .", "pie": True}), {},
         {0x77: FAIL}, {}),
        ("and with -Wl,-q's relocations",
         (TABLE, {"rodata": "table:\n    .prel32 other - table\n    .prel32 handler - table", "pie": True,
                  "relocs": True}), {}, {0x77: FAIL}, {}),
        ("an adrp whose add is in the part of the function it jumps to", (SPLIT,), {}, {0x77: FAIL},
         {0x77: ["handler (address taken in main.cold)"]}),
        ("an add laid out before its adrp, reached by a jump back", (BACKWARD,), {}, {0x77: FAIL}, {}),
        ("-Wl,-q's relocations give the address an add computes", (COPIED, {"pie": True, "relocs": True}), {},
         {0x77: FAIL}, {}),
        # Names.
        ("a zero-size symbol at a function's start does not stand for it", (ALIAS,), {"stub": [0x77]},
         {0x77: FAIL}, {}),
        ("the function's own symbol does", (ALIAS,), {"real": [0x77]}, {0x77: (ALLOWED_BY, ["real"])}, {}),
        ("a name that two functions have cannot be listed", (TWICE,), {"helper": [0x77]}, "names 2 functions", {}),
    ]
    good = True
    for n, (what, (text, *options), allowlist, expect, paths) in enumerate(cases):
        options = options[0] if options else {}
        elf = os.path.join(workdir, f"svc_selftest{n}.elf")
        write_test_elf(elf, text, **options)
        allowlist = {name: Entry(frozenset(numbers), "the self-test's check")
                     for name, numbers in allowlist.items()}
        try:
            result = audit(elf, allowlist, objdump)
        except AuditError as e:
            if not isinstance(expect, str):
                raise
            ok = expect in str(e)
            print(f"self-test {'ok' if ok else 'WRONG'}: {what}")
            if not ok:
                print(f"  check_svc: {e}")
            good = good and ok
            continue
        got = collections.defaultdict(list)
        for r in result.rows:
            got[r.number].append(r)
            got[r.function, r.number].append(r)
        ok, seen = not isinstance(expect, str), set()
        for key, want in expect.items() if ok else ():
            verdict, reasons = want if isinstance(want, tuple) else (want, None)
            rows = got[key]
            ok = ok and len(rows) == 1 and rows[0].verdict == verdict and reasons in (None, rows[0].reasons)
            seen.update(id(r) for r in rows)
        ok = ok and seen == {id(r) for r in result.rows}
        for key, want in paths.items():
            ok = ok and [r.path for r in got[key]] == [want]
        ok = ok and Elf(elf).type == (ET_DYN if options.get("pie") else ET_EXEC)
        ok = ok and result.relocations == bool(options.get("relocs"))
        print(f"self-test {'ok' if ok else 'WRONG'}: {what}")
        if not ok:
            report(result, allowlist)
        good = good and ok
    return 0 if good else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf", nargs="*", help="ELF files to audit (the .elf next to each .nro)")
    ap.add_argument("--allowlist", default=ALLOWLIST, help="default: svc_allowlist.txt beside this script")
    ap.add_argument("--objdump", default=OBJDUMP, help=f"llvm-objdump to use (default {OBJDUMP})")
    ap.add_argument("--devkit", metavar="DIR",
                    default=os.environ.get("DEVKITPRO") or os.path.expanduser("~/devkitpro"),
                    help=f"the devkitPro folder, whose {DEVKIT_VERSION} the allowlist's devkit: lines must match "
                         "(default: $DEVKITPRO, else ~/devkitpro)")
    ap.add_argument("--self-test", metavar="DIR", help="check the audit on small ELFs written in DIR")
    a = ap.parse_args()
    if not a.elf and not a.self_test:
        ap.error("give ELF files to audit, or --self-test DIR")
    try:
        if a.self_test:
            return self_test(a.self_test, a.objdump)
        allowlist = read_allowlist(a.allowlist)
        changed = devkit_changes(allowlist, a.devkit)
        results = [audit(path, allowlist.entries, a.objdump) for path in a.elf]
    except AuditError as e:
        print(f"check_svc: {e}", file=sys.stderr)
        return 2
    for result in results:
        report(result, allowlist.entries)
    shown = os.path.relpath(a.allowlist)
    used = {(name, r.number) for result in results for r in result.rows for name in r.reasons}
    unused = [f"{name} {numbers_text(n for n in entry.numbers if (name, n) not in used)}"
              for name, entry in sorted(allowlist.entries.items())
              if any((name, n) not in used for n in entry.numbers)]
    if unused:
        print(f"check_svc: entries in {shown} that covered nothing here: {'; '.join(unused)}")
    status = 0
    if changed:
        print(f"check_svc: FAILED: the checks in {shown} were read in another devkit than the one in {a.devkit}: "
              f"{'; '.join(changed)}. Read them again in the new code, then update the devkit: lines.")
        status = 1
    failed = sum(r.verdict == FAIL for result in results for r in result.rows)
    if failed:
        print(f"check_svc: FAILED: {failed} reachable svc outside {ALLOWED_TEXT} without a reason in {shown}")
        status = 1
    if not status:
        print(f"check_svc: OK: every reachable svc outside {ALLOWED_TEXT} has a reason in {shown}")
    return status


if __name__ == "__main__":
    sys.exit(main())
