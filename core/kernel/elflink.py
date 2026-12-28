# SPDX-License-Identifier: MIT
"""A small static linker for the AArch64 ELF objects of this repository.

The Xcode command line tools compile and assemble for aarch64-none-elf, but have no ELF linker and no objcopy.
This module links those objects at fixed addresses, with the same linker scripts GNU ld and ld.lld use, and hands
back the bytes of the output sections and the symbols. It writes no ELF file.

It covers what the shim, the EL2 stub, stage 1 and the driver suite need and stops with LinkError at anything else:
no shared objects, no GOT or PLT, no thunks for calls beyond 128 MB, no merging of strings or functions."""
from __future__ import annotations

import bisect
import fnmatch
import re
import struct
from pathlib import Path

SHT_PROGBITS, SHT_SYMTAB, SHT_RELA, SHT_NOBITS, SHT_REL, SHT_GROUP = 1, 2, 4, 8, 9, 17
SHT_INIT_ARRAY, SHT_FINI_ARRAY = 14, 15
SHF_WRITE, SHF_ALLOC, SHF_EXECINSTR = 1, 2, 4
SHN_UNDEF, SHN_ABS, SHN_COMMON = 0, 0xFFF1, 0xFFF2
STB_LOCAL, STB_GLOBAL, STB_WEAK = 0, 1, 2
STT_SECTION, STT_FILE = 3, 4
EM_AARCH64 = 183


class LinkError(Exception):
    pass


class Section:
    """One input section."""

    def __init__(self, file: str, name: str, kind: int, flags: int, align: int, size: int, data: bytes) -> None:
        self.file, self.name, self.kind, self.flags = file, name, kind, flags
        self.align, self.size, self.data = max(align, 1), size, data
        self.relocs: list[tuple[int, int, Symbol, int]] = []  # offset, type, symbol, addend
        self.addr: int | None = None  # set when it is placed
        self.live = True

    def __repr__(self) -> str:
        return f"{self.file}:({self.name})"


class Symbol:
    def __init__(self, name: str, binding: int, kind: int = 0) -> None:
        self.name, self.binding, self.kind = name, binding, kind
        self.section: Section | None = None
        self.value = 0
        self.defined = False
        self.common = 0  # size of a COMMON symbol

    def address(self) -> int:
        if self.section is None:
            return self.value  # absolute, or an undefined weak symbol: 0
        if self.section.addr is None:
            raise LinkError(f"{self.name or self.section} is in {self.section}, which is not in the output")
        return self.section.addr + self.value


class Linked:
    """The result: output sections in address order and all named symbols."""

    def __init__(self) -> None:
        self.sections: dict[str, tuple[int, bytes, int, bool]] = {}  # name: (address, bytes, size, no bits)
        self.symbols: dict[str, int] = {}  # all, as nm lists them; a global one wins over a local one
        self.globals: dict[str, int] = {}
        self.entry: str | None = None

    def data(self, name: str) -> bytes:
        """The bytes of one section, like objcopy -O binary -j NAME; empty if it isn't there."""
        section = self.sections.get(name)
        return b"" if section is None or section[3] else section[1]

    def binary(self, *names: str) -> bytes:
        """The flat image, like objcopy -O binary; with names only of these sections."""
        parts = sorted((addr, data) for name, (addr, data, _, nobits) in self.sections.items()
                       if not nobits and data and (not names or name in names))
        if not parts:
            return b""
        base = parts[0][0]
        out = bytearray()
        for addr, data in parts:
            if addr - base < len(out):
                raise LinkError(f"sections overlap at {addr:#x}")
            out += bytes(addr - base - len(out)) + data
        return bytes(out)


def _cstr(table: bytes, offset: int) -> str:
    return table[offset:table.index(b"\0", offset)].decode()


class _Object:
    """One relocatable object."""

    def __init__(self, name: str, data: bytes, table: dict[str, Symbol], groups: set[str]) -> None:
        if data[:6] != b"\x7fELF\x02\x01":
            raise LinkError(f"{name} is not a little-endian ELF64 object")
        kind, machine = struct.unpack_from("<HH", data, 16)
        if (kind, machine) != (1, EM_AARCH64):
            raise LinkError(f"{name} is not a relocatable AArch64 object")
        shoff = struct.unpack_from("<Q", data, 40)[0]
        shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 58)
        first = struct.unpack_from("<IIQQQQIIQQ", data, shoff)
        shnum = shnum or first[5]  # more than 0xff00 sections
        shstrndx = first[6] if shstrndx == 0xFFFF else shstrndx
        headers = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize) for i in range(shnum)]

        def body(i: int) -> bytes:
            return data[headers[i][4]:headers[i][4] + headers[i][5]]

        names = body(shstrndx)
        self.sections: list[Section | None] = []
        for sh_name, sh_type, flags, _, _, size, _, _, align, _ in headers:
            i = len(self.sections)
            nobits = sh_type == SHT_NOBITS
            use = flags & SHF_ALLOC and sh_type in (SHT_PROGBITS, SHT_NOBITS, SHT_INIT_ARRAY, SHT_FINI_ARRAY)
            if flags & SHF_ALLOC and not use and _cstr(names, sh_name)[:5] != ".note":
                raise LinkError(f"{name}: section {_cstr(names, sh_name)} has type {sh_type}")
            self.sections.append(
                Section(name, _cstr(names, sh_name), sh_type, flags, align, size, b"" if nobits else body(i))
                if use else None)

        symtab = next((i for i, h in enumerate(headers) if h[1] == SHT_SYMTAB), None)
        raw = [] if symtab is None else list(struct.iter_unpack("<IBBHQQ", body(symtab)))
        strings = b"\0" if symtab is None else body(headers[symtab][6])

        # A group (an inline function, say) that an earlier object already brought is dropped as a whole.
        dropped: set[int] = set()
        for i, h in enumerate(headers):
            if h[1] != SHT_GROUP:
                continue
            words = struct.unpack(f"<{h[5] // 4}I", body(i))
            signature = _cstr(strings, raw[h[7]][0])
            if words[0] & 1 and signature in groups:
                dropped.update(words[1:])
            groups.add(signature)
        for i in dropped:
            self.sections[i] = None

        symbols: list[Symbol] = []
        for st_name, info, _, shndx, value, size in raw:
            text, binding, kind = _cstr(strings, st_name), info >> 4, info & 15
            if shndx == 0xFFFF:
                raise LinkError(f"{name}: extended section numbers are not supported")
            here = shndx not in (SHN_UNDEF, SHN_ABS, SHN_COMMON)
            section = self.sections[shndx] if here else None
            defined = shndx != SHN_UNDEF and not (here and section is None)
            if binding == STB_LOCAL:
                symbol = Symbol(text, binding, kind)
                symbol.section, symbol.value, symbol.defined = section, value, defined
                symbols.append(symbol)
                continue
            symbol = table.setdefault(text, Symbol(text, STB_WEAK, kind))
            symbols.append(symbol)
            if not defined:
                if binding != STB_WEAK and not symbol.defined:
                    symbol.binding = STB_GLOBAL  # somebody really needs it
                continue
            if shndx == SHN_COMMON:
                if not symbol.defined or symbol.common:
                    symbol.defined, symbol.common = True, max(symbol.common, size)
                    symbol.value, symbol.binding = max(symbol.value if symbol.common else 1, value), STB_GLOBAL
                continue
            if symbol.defined and not symbol.common:
                if binding == STB_WEAK:
                    continue
                if symbol.binding == STB_GLOBAL:
                    raise LinkError(f"{text} is defined twice, the second time in {name}")
            symbol.section, symbol.value, symbol.kind = section, value, kind
            symbol.binding, symbol.defined, symbol.common = binding, True, 0
        self.symbols = symbols

        for i, h in enumerate(headers):
            if h[1] == SHT_REL and h[7] < len(self.sections) and self.sections[h[7]]:
                raise LinkError(f"{name}: REL relocations are not supported")
            if h[1] != SHT_RELA or self.sections[h[7]] is None:
                continue
            self.sections[h[7]].relocs = [(offset, rinfo & 0xFFFFFFFF, symbols[rinfo >> 32], addend)
                                          for offset, rinfo, addend in struct.iter_unpack("<QQq", body(i))]


# ---- linker scripts ----

_TOKEN = re.compile(r'\s+|/\*.*?\*/|("[^"]*")|(<<|>>|<=|>=|==|!=|&&|\|\||[{}();:,=<>&|!?])|([^\s{}();:,=<>&|!?"]+)', re.S)
_PRECEDENCE = [("||",), ("&&",), ("|",), ("&",), ("==", "!="), ("<", ">", "<=", ">="), ("<<", ">>"), ("+", "-"),
               ("*", "/", "%")]
_OPERATORS = {
    "||": lambda a, b: int(bool(a or b)), "&&": lambda a, b: int(bool(a and b)), "|": lambda a, b: a | b,
    "&": lambda a, b: a & b, "==": lambda a, b: int(a == b), "!=": lambda a, b: int(a != b),
    "<": lambda a, b: int(a < b), ">": lambda a, b: int(a > b), "<=": lambda a, b: int(a <= b),
    ">=": lambda a, b: int(a >= b), "<<": lambda a, b: a << b, ">>": lambda a, b: a >> b, "+": lambda a, b: a + b,
    "-": lambda a, b: a - b, "*": lambda a, b: a * b, "/": lambda a, b: a // b, "%": lambda a, b: a % b,
}


def _tokens(text: str) -> list[str]:
    out, at = [], 0
    while at < len(text):
        m = _TOKEN.match(text, at)
        if not m:
            raise LinkError(f"linker script: cannot read {text[at:at + 30]!r}")
        at = m.end()
        out += [t for t in m.groups() if t is not None]
    return out


def _align(value: int, to: int) -> int:
    return (value + to - 1) & -to if to > 1 else value


class _Script:
    """Parses a script into commands. Expressions stay closures, evaluated while the layout is made."""

    def __init__(self, text: str) -> None:
        self.toks, self.at = _tokens(text), 0
        self.entry: str | None = None
        self.regions: dict[str, tuple] = {}
        self.commands: list[tuple] = []  # ("set", name, expr) ("assert", expr, text) ("out", ...) ("discard", specs)
        while self.at < len(self.toks):
            self.top()

    def peek(self, ahead: int = 0) -> str:
        return self.toks[self.at + ahead] if self.at + ahead < len(self.toks) else ""

    def next(self, want: str | None = None) -> str:
        tok = self.peek()
        if not tok or (want is not None and tok != want):
            raise LinkError(f"linker script: expected {want or 'more'}, found {tok or 'the end'}"
                            f" after {' '.join(self.toks[max(0, self.at - 6):self.at])}")
        self.at += 1
        return tok

    def word(self) -> str:
        """The name in parentheses."""
        self.next("(")
        name = self.next()
        self.next(")")
        return name

    def top(self) -> None:
        tok = self.peek()
        if tok == "ENTRY":
            self.next()
            self.entry = self.word()
        elif tok == "INCLUDE":
            self.next()
            path = self.next().strip('"')
            self.toks[self.at:self.at] = _tokens(Path(path).read_text())
        elif tok == "PHDRS":  # segments matter only in an ELF file
            while self.next() != "}":
                pass
        elif tok == "MEMORY":
            self.memory()
        elif tok == "SECTIONS":
            self.next()
            self.next("{")
            while self.peek() != "}":
                self.statement()
            self.next("}")
        elif tok == ";":
            self.next()
        else:
            self.assignment(self.commands)

    def memory(self) -> None:
        self.next()
        self.next("{")
        while self.peek() != "}":
            name = self.next()
            if self.peek() == "(":
                self.word()
            self.next(":")
            values = []
            for key in ("ORIGIN", "LENGTH"):
                self.next(key)
                self.next("=")
                values.append(self.expr())
                if self.peek() == ",":
                    self.next()
            self.regions[name] = tuple(values)
        self.next("}")

    def assignment(self, into: list) -> None:
        if self.peek() == "ASSERT":
            self.next()
            self.next("(")
            test = self.expr()
            self.next(",")
            into.append(("assert", test, self.next().strip('"')))
            self.next(")")
            if self.peek() == ";":
                self.next()
            return
        name = self.next()
        provide = name in ("PROVIDE", "HIDDEN", "PROVIDE_HIDDEN") and self.peek() == "("
        if provide:
            self.next("(")
            name = self.next()
        self.next("=")
        value = self.expr()
        if provide:
            self.next(")")
        self.next(";")
        into.append(("set", name, value))

    def statement(self) -> None:
        if self.peek() == ";":
            self.next()
            return
        if self.peek() == "ASSERT" or self.peek(1) == "=" or self.peek() in ("PROVIDE", "HIDDEN", "PROVIDE_HIDDEN"):
            self.assignment(self.commands)
            return
        name = self.next()
        address = noload = None
        if self.peek() == "(" and self.peek(1) == "NOLOAD":
            self.word()
            noload = True
        elif self.peek() != ":":
            address = self.expr()
            if self.peek() == "(" and self.peek(1) == "NOLOAD":
                self.word()
                noload = True
        self.next(":")
        align = None
        if self.peek() == "ALIGN":
            self.next()
            self.next("(")
            align = self.expr()
            self.next(")")
        self.next("{")
        body: list[tuple] = []
        while self.peek() != "}":
            if self.peek() == ";":
                self.next()
            elif self.peek(1) == "=" or self.peek() == "ASSERT":
                self.assignment(body)
            else:
                body.append(self.inputs())
        self.next("}")
        region = None
        while self.peek() in (">", ":"):
            if self.next() == ">":
                region = self.next()
            else:
                self.next()  # a segment
        if name == "/DISCARD/":
            self.commands.append(("discard", body))
        else:
            self.commands.append(("out", name, address, align, bool(noload), body, region))

    def inputs(self) -> tuple:
        """FILE(patterns), optionally inside KEEP()."""
        keep = self.peek() == "KEEP"
        if keep:
            self.next()
            self.next("(")
        file = self.next()
        self.next("(")
        patterns, exclude = [], ()
        while self.peek() != ")":
            tok = self.next()
            if tok == "EXCLUDE_FILE":
                self.next("(")
                names = []
                while self.peek() != ")":
                    names.append(self.next())
                self.next(")")
                exclude = tuple(names)
            elif self.peek() == "(":
                raise LinkError(f"linker script: {tok} is not supported")
            else:
                patterns.append((tok, exclude))
        self.next(")")
        if keep:
            self.next(")")
        return ("in", file, patterns, keep)

    # expressions: each returns a function of the layout

    def expr(self, level: int = 0):
        if level == len(_PRECEDENCE):
            return self.unary()
        left = self.expr(level + 1)
        while self.peek() in _PRECEDENCE[level]:
            op = _OPERATORS[self.next()]
            left = (lambda a, b, f: lambda s: f(a(s), b(s)))(left, self.expr(level + 1), op)
        return left

    def unary(self):
        tok = self.next()
        if tok == "(":
            inner = self.expr()
            self.next(")")
            return inner
        if tok == "-":
            inner = self.unary()
            return lambda s: -inner(s)
        if tok == ".":
            return lambda s: s.dot
        if re.fullmatch(r"0[xX][0-9a-fA-F]+|[0-9]+", tok):
            number = int(tok, 0) if tok[:2] in ("0x", "0X") else int(tok)
            return lambda s: number
        if tok in ("SIZEOF", "ADDR"):
            name = self.word()
            return lambda s: s.section_info(tok, name)
        if tok == "ALIGN":
            self.next("(")
            first = self.expr()
            second = None
            if self.peek() == ",":
                self.next()
                second = self.expr()
            self.next(")")
            return (lambda s: _align(s.dot, first(s))) if second is None else (lambda s: _align(first(s), second(s)))
        if self.peek() == "(":
            raise LinkError(f"linker script: {tok}() is not supported")
        return lambda s: s.symbol(tok)


# ---- relocations ----

_WORD = struct.Struct("<I")
_LDST_SHIFT = {278: 0, 284: 1, 285: 2, 286: 3, 299: 4}  # LDST8, 16, 32, 64, 128_ABS_LO12_NC
_BRANCH = {282: (26, 0), 283: (26, 0), 280: (19, 5), 279: (14, 5)}  # JUMP26, CALL26, CONDBR19, TSTBR14
_MOVW = {263: (0, True), 264: (0, False), 265: (16, True), 266: (16, False), 267: (32, True), 268: (32, False),
         269: (48, False)}  # MOVW_UABS_G0 ... G3; the plain ones check for overflow


def _relocate(data: bytearray, offset: int, kind: int, place: int, symbol: Symbol, addend: int, where: Section) -> None:
    def fail(why: str) -> None:
        raise LinkError(f"{where}+{offset:#x}: {why} (relocation {kind} to {symbol.name or symbol.section})")

    if not symbol.defined and kind in (282, 283):
        _WORD.pack_into(data, offset, 0xD503201F)  # a call of a missing weak function does nothing
        return
    target = symbol.address() + addend
    if kind == 257:  # ABS64
        struct.pack_into("<Q", data, offset, target & (1 << 64) - 1)
        return
    if kind in (258, 261):  # ABS32, PREL32
        value = target - (place if kind == 261 else 0)
        if not -(1 << 31) <= value < 1 << 32:
            fail("does not fit 32 bits")
        _WORD.pack_into(data, offset, value & 0xFFFFFFFF)
        return
    if kind == 260:  # PREL64
        struct.pack_into("<Q", data, offset, (target - place) & (1 << 64) - 1)
        return
    insn = _WORD.unpack_from(data, offset)[0]
    if kind in _BRANCH:
        bits, shift = _BRANCH[kind]
        delta = target - place
        if delta & 3 or not -(1 << bits + 1) <= delta < 1 << bits + 1:
            fail(f"the target {target:#x} is out of reach of {place:#x}")
        mask = (1 << bits) - 1
        insn = insn & ~(mask << shift) | (delta >> 2 & mask) << shift
    elif kind in (274, 275, 276):  # ADR_PREL_LO21, ADR_PREL_PG_HI21 and its unchecked form
        delta = target - place if kind == 274 else (target >> 12) - (place >> 12)
        if kind != 276 and not -(1 << 20) <= delta < 1 << 20:
            fail(f"the target {target:#x} is out of reach of {place:#x}")
        insn = insn & 0x9F00001F | (delta & 3) << 29 | (delta >> 2 & 0x7FFFF) << 5
    elif kind == 277:  # ADD_ABS_LO12_NC
        insn = insn & ~(0xFFF << 10) | (target & 0xFFF) << 10
    elif kind in _LDST_SHIFT:
        low, scale = target & 0xFFF, _LDST_SHIFT[kind]
        if low & (1 << scale) - 1:
            fail(f"the target {target:#x} is not aligned for this access")
        insn = insn & ~(0xFFF << 10) | low >> scale << 10
    elif kind in _MOVW:
        shift, checked = _MOVW[kind]
        if checked and target >> shift + 16:
            fail(f"{target:#x} does not fit")
        insn = insn & ~(0xFFFF << 5) | (target >> shift & 0xFFFF) << 5
    else:
        fail("unknown relocation")
    _WORD.pack_into(data, offset, insn)


# ---- the link ----


class _Layout:
    def __init__(self, script: _Script, objects: list[_Object], table: dict[str, Symbol]) -> None:
        self.script, self.table, self.dot = script, table, 0
        self.sections = [s for o in objects for s in o.sections if s is not None]
        common = [s for s in table.values() if s.common and s.section is None]
        for symbol in sorted(common, key=lambda s: -s.value):
            section = Section("COMMON", "COMMON", SHT_NOBITS, SHF_ALLOC | SHF_WRITE, symbol.value, symbol.common, b"")
            symbol.section, symbol.value = section, 0
            self.sections.append(section)
        self.done: dict[str, tuple[int, int]] = {}
        self.assign()

    def symbol(self, name: str) -> int:
        symbol = self.table.get(name)
        if symbol is None or not symbol.defined:
            raise LinkError(f"linker script: {name} has no value yet")
        return symbol.address()

    def section_info(self, what: str, name: str) -> int:
        if name not in self.done:
            if what == "SIZEOF":
                return 0
            raise LinkError(f"linker script: {what}({name}) before the section is placed")
        return self.done[name][what == "SIZEOF"]

    def assign(self) -> None:
        """Give every input section its place: the first pattern that matches takes it."""
        free = dict.fromkeys(self.sections)
        self.members: dict[int, list[Section]] = {}
        self.kept: set[Section] = set()
        for command in self.script.commands:
            body = command[5] if command[0] == "out" else command[1] if command[0] == "discard" else ()
            for spec in body:
                if spec[0] != "in":
                    continue
                _, file, patterns, keep = spec
                taken = [s for s in free if self.matches(s, file, patterns)]
                for s in taken:
                    del free[s]
                self.members[id(spec)] = [] if command[0] == "discard" else taken
                if command[0] == "discard":
                    for s in taken:
                        s.live = False
                elif keep:
                    self.kept.update(taken)
        self.orphans = list(free)

    @staticmethod
    def matches(section: Section, file: str, patterns: list) -> bool:
        if not (file == "*" or fnmatch.fnmatchcase(section.file, file)):
            return False
        return any(fnmatch.fnmatchcase(section.name, pattern)
                   and not any(fnmatch.fnmatchcase(section.file, name) for name in exclude)
                   for pattern, exclude in patterns)

    def collect(self, roots: list[str]) -> None:
        """Keep only sections that a root needs."""
        discarded = {s for s in self.sections if not s.live}
        todo = [s for s in self.sections if s in self.kept or s.kind in (SHT_INIT_ARRAY, SHT_FINI_ARRAY)]
        for name in roots:
            symbol = self.table.get(name)
            if symbol is not None and symbol.section is not None:
                todo.append(symbol.section)
        for s in self.sections:
            s.live = False
        while todo:
            section = todo.pop()
            if section.live or section in discarded:
                continue
            section.live = True
            todo += [symbol.section for _, _, symbol, _ in section.relocs if symbol.section is not None]

    def set(self, name: str, value: int) -> None:
        if name == ".":
            if value < self.dot:
                raise LinkError(f"linker script: the address goes back from {self.dot:#x} to {value:#x}")
            self.dot = value
            return
        symbol = self.table.setdefault(name, Symbol(name, STB_GLOBAL))
        if symbol.section is not None:
            raise LinkError(f"{name} is defined in the linker script and in {symbol.section}")
        symbol.binding, symbol.value, symbol.defined = STB_GLOBAL, value, True

    def check(self, command: tuple) -> None:
        if not command[1](self):
            raise LinkError(command[2])

    def place(self, out: Linked) -> list[tuple]:
        """Run the script; returns what has to be filled in."""
        placed = []
        ends: dict[str, int] = {}
        for command in self.script.commands:
            if command[0] == "set":
                self.set(command[1], command[2](self))
            elif command[0] == "assert":
                self.check(command)
            elif command[0] == "out":
                placed.append(self.output(command, ends, out))
        return [p for p in placed if p is not None]

    def output(self, command: tuple, ends: dict, out: Linked) -> tuple | None:
        _, name, address, align, noload, body, region = command
        inputs = [s for spec in body if spec[0] == "in" for s in self.members[id(spec)] if s.live and s.size]
        limit = None
        if region is not None:
            origin, length = (v(self) for v in self.script.regions[region])
            limit = origin + length
            self.dot = max(ends.get(region, origin), origin)
        if address is not None:
            self.dot = address(self)
        if inputs or any(b[0] == "set" for b in body):
            self.dot = _align(self.dot, max([align(self) if align else 1] + [s.align for s in inputs]))
        start = self.dot
        for item in body:
            if item[0] == "set":
                self.set(item[1], item[2](self))
            elif item[0] == "assert":
                self.check(item)
            else:
                for s in self.members[id(item)]:
                    if s.live:
                        self.dot = _align(self.dot, s.align)
                        s.addr = self.dot
                        self.dot += s.size
        if region is not None:
            ends[region] = self.dot
            if self.dot > limit:
                raise LinkError(f"{name} ends {self.dot - limit} bytes behind the region {region}")
        size = self.dot - start
        self.done[name] = (start, size)
        if size == 0:
            return None
        nobits = noload or all(s.kind == SHT_NOBITS for s in inputs)
        return name, start, size, nobits, inputs


def link(objects: list[tuple[str, bytes]], script: str, defsyms: dict[str, int] | None = None,
         keep: tuple[str, ...] = (), gc: bool = False) -> Linked:
    """Link (name, bytes) pairs with a linker script. keep: symbols that gc must not drop, like ld's -u."""
    table: dict[str, Symbol] = {}
    for name, value in (defsyms or {}).items():
        symbol = table[name] = Symbol(name, STB_GLOBAL)
        symbol.value, symbol.defined = value, True
    parsed = _Script(script)
    groups: set[str] = set()
    objs = [_Object(name, data, table, groups) for name, data in objects]
    layout = _Layout(parsed, objs, table)
    out = Linked()
    out.entry = parsed.entry
    if gc:
        layout.collect([*([parsed.entry] if parsed.entry else []), *keep])
    lost = [s for s in layout.orphans if s.live and s.size]
    if lost:
        raise LinkError(f"the linker script has no place for {', '.join(map(str, lost[:5]))}")
    placed = layout.place(out)

    placed.sort(key=lambda p: p[1])
    for (one, start, size, *_), (other, begin, *_) in zip(placed, placed[1:]):
        if start + size > begin:
            raise LinkError(f"{one} ({start:#x}+{size:#x}) runs into {other} ({begin:#x})")

    missing: dict[str, Section] = {}
    for name, start, size, nobits, inputs in placed:
        data = bytearray()
        if not nobits:
            data = bytearray(size)
            for s in inputs:
                at = s.addr - start
                if s.kind != SHT_NOBITS:
                    data[at:at + s.size] = s.data
                for offset, kind, symbol, addend in s.relocs:
                    if kind in (0, 256):
                        continue
                    if not symbol.defined and symbol.binding != STB_WEAK:
                        missing.setdefault(symbol.name, s)
                        continue
                    _relocate(data, at + offset, kind, s.addr + offset, symbol, addend, s)
        out.sections[name] = (start, bytes(data), size, nobits)
    if missing:
        raise LinkError("undefined: " + ", ".join(f"{n} (from {s})" for n, s in sorted(missing.items())[:12]))
    for name in [parsed.entry, *keep]:
        if name and not (name in table and table[name].defined):
            raise LinkError(f"{name} is not defined")

    for obj in objs:
        for symbol in obj.symbols:
            if (symbol.binding == STB_LOCAL and symbol.name and symbol.defined and symbol.name[0] != "$"
                    and symbol.kind not in (STT_SECTION, STT_FILE)
                    and (symbol.section is None or symbol.section.addr is not None)):
                out.symbols[symbol.name] = symbol.address()
    for name, symbol in table.items():
        if symbol.defined and (symbol.section is None or symbol.section.addr is not None):
            out.symbols[name] = out.globals[name] = symbol.address()
    return out


def nearest(linked: Linked, address: int) -> str:
    """The symbol an address belongs to, for messages."""
    pairs = sorted((a, n) for n, a in linked.symbols.items())
    i = bisect.bisect_right(pairs, (address, "\x7f")) - 1
    return f"{pairs[i][1]}+{address - pairs[i][0]:#x}" if i >= 0 else hex(address)
