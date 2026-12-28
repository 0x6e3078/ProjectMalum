#!/usr/bin/env python3
"""Write stubs.s for insncheck: one 3-word stub per instruction under test, with a name for each.

A stub is the instruction, RET and a NOP, or two instructions and RET. run.s loads x0-x15 and
v0-v31 before calling a stub, so those are the only registers the encodings may name. x12 and
x13 point into the data buffer and are the only base registers used for loads and stores;
x14 and x15 point at odd addresses in it.
"""
from __future__ import annotations

import random
import sys

RET = 0xD65F03C0
NOP = 0xD503201F
ROUNDS = 24  # random register choices per instruction kind
SEED = 27  # fixed, so the Mac and the system under test build identical stubs


def build() -> list[tuple[str, tuple[int, ...]]]:
    rng = random.Random(SEED)
    stubs: list[tuple[str, tuple[int, ...]]] = []

    def gpr() -> int:
        return rng.randrange(12)

    def vec() -> int:
        return rng.randrange(32)

    def base() -> int:
        return rng.choice((12, 13))

    def add(name: str, *words: int) -> None:
        stubs.append((name, words))

    for _ in range(ROUNDS):
        # FEAT_PAuth loads. The base is not a signed pointer, so real hardware faults where a
        # translator that drops the authentication loads; see the README.
        add("ldraa", 0xF8200400 | rng.choice((0, 8, 0x1F8)) << 12 | base() << 5 | gpr())
        add("ldrab pre-index", 0xF8A00C00 | rng.randrange(32) << 12 | base() << 5 | gpr())
        add("ldraa pre-index, negative", 0xF8600C00 | rng.randrange(480, 512) << 12 | base() << 5 | gpr())
        # FEAT_JSCVT
        add("fjcvtzs", 0x1E7E0000 | vec() << 5 | gpr())
        # FEAT_LRCPC2: every valid size/opc pair of LDAPUR, STLUR and LDAPURS*
        for size in range(4):
            for opc in range(4):
                if (size == 2 and opc == 3) or (size == 3 and opc >= 2):
                    continue
                imm9 = rng.randrange(-64, 64) & 0x1FF
                add(f"ldapur/stlur size={size} opc={opc}",
                    size << 30 | 0x19000000 | opc << 22 | imm9 << 12 | base() << 5 | gpr())
        # FEAT_SHA3
        add("eor3", 0xCE000000 | vec() << 16 | vec() << 10 | vec() << 5 | vec())
        add("bcax", 0xCE200000 | vec() << 16 | vec() << 10 | vec() << 5 | vec())
        add("rax1", 0xCE608C00 | vec() << 16 | vec() << 5 | vec())
        add("xar", 0xCE800000 | vec() << 16 | rng.randrange(64) << 10 | vec() << 5 | vec())
        # FEAT_FRINTTS, scalar and vector
        for is_double in (0, 1):
            for is_64 in (0, 1):
                for is_x in (0, 1):
                    add(f"frint{(32, 64)[is_64]}{'zx'[is_x]} {'sd'[is_double]}",
                        0x1E284000 | is_double << 22 | is_64 << 16 | is_x << 15 | vec() << 5 | vec())
        for q, size in ((0, 0), (1, 0), (1, 1)):
            for is_64 in (0, 1):
                for is_x in (0, 1):
                    add(f"frint{(32, 64)[is_64]}{'zx'[is_x]} vector q={q} sz={size}",
                        0x0E21E800 | q << 30 | is_x << 29 | size << 22 | is_64 << 12 | vec() << 5 | vec())
        # An FP conversion into a GPR followed by FRINT32Z on the same vector register: a result
        # written by the first emulation must be visible to the second.
        convert = rng.choice((0x1E600000, 0x1E680000, 0x1E700000, 0x1E780000, 0x1E640000))
        shared = vec()
        add("fcvt then frint32z", convert | shared << 5 | gpr(), 0x1E684000 | shared << 5 | vec())
        # FEAT_PAuth strip, FEAT_FlagM
        add("xpaci", 0xDAC143E0 | gpr())
        add("xpacd", 0xDAC147E0 | gpr())
        add("setf8", 0x3A00080D | gpr() << 5)
        add("setf16", 0x3A00480D | gpr() << 5)
        add("rmif", 0xBA000400 | rng.randrange(64) << 15 | gpr() << 5 | rng.randrange(16))
        # FEAT_SHA512
        add("sha512h", 0xCE608000 | vec() << 16 | vec() << 5 | vec())
        add("sha512h2", 0xCE608400 | vec() << 16 | vec() << 5 | vec())
        add("sha512su0", 0xCEC08000 | vec() << 5 | vec())
        add("sha512su1", 0xCE608800 | vec() << 16 | vec() << 5 | vec())
        # FEAT_FCMA: every arrangement, random rotation and index
        for shape, q, size in (("4h", 0, 1), ("8h", 1, 1), ("2s", 0, 2), ("4s", 1, 2), ("2d", 1, 3)):
            kind = 0x2E00C400 | q << 30 | size << 22
            add(f"fcmla {shape}", kind | vec() << 16 | rng.randrange(4) << 11 | vec() << 5 | vec())
            add(f"fcadd {shape}", kind | 1 << 13 | vec() << 16 | rng.randrange(2) << 12 | vec() << 5 | vec())
            if shape not in ("2s", "2d"):
                index = rng.randrange(4) << 11 if q else rng.randrange(2) << 11  # H:L as if side by side
                place = index >> 12 << 11 | (index >> 11 & 1) << 21 if size == 1 else (index >> 11 & 1) << 11
                add(f"fcmla {shape} by element", 0x2F001000 | q << 30 | size << 22 | place | vec() << 16
                    | rng.randrange(4) << 13 | vec() << 5 | vec())
        # The usual pair, a whole complex multiply-add: the shim does both in one trap
        pair = 0x6E80C400 | vec() << 16 | vec() << 5 | vec()
        add("fcmla #0 then #90", pair, pair | 1 << 11)
        # FEAT_FHM: every operation, random width and index
        for name, vector, element in (("fmlal", 0x0E20EC00, 0x0F800000), ("fmlsl", 0x0EA0EC00, 0x0F804000),
                                      ("fmlal2", 0x2E20CC00, 0x2F808000), ("fmlsl2", 0x2EA0CC00, 0x2F80C000)):
            add(name, vector | rng.randrange(2) << 30 | vec() << 16 | vec() << 5 | vec())
            add(f"{name} by element", element | rng.randrange(2) << 30 | rng.randrange(4) << 20 | rng.randrange(2) << 11
                | rng.randrange(16) << 16 | vec() << 5 | vec())
        # Controls that an ARMv8.2 core with the crypto extensions runs natively
        add("udot", 0x6E809400 | vec() << 16 | vec() << 5 | vec())
        add("ldapr", 0xF8BFC000 | base() << 5 | gpr())
        add("ldadd", 0xF8200000 | gpr() << 16 | base() << 5 | gpr())
        add("pmull", 0x4EE0E000 | vec() << 16 | vec() << 5 | vec())
        add("aese", 0x4E284800 | vec() << 5 | vec())
        add("sha256h", 0x5E004000 | vec() << 16 | vec() << 5 | vec())

    # FEAT_FlagM / FlagM2, FEAT_SB, FEAT_BTI, FEAT_DIT, FEAT_SSBS
    add("cfinv", 0xD500401F)
    add("xaflag", 0xD500403F)
    add("axflag", 0xD500405F)
    add("sb", 0xD50330FF)
    add("bti c", 0xD503245F)
    add("msr dit, #1", 0xD503415F)
    add("msr ssbs, #0", 0xD503403F)
    add("msr dit, x3", 0xD51B42A3)
    # FEAT_LSE2: unaligned atomics that stay inside one 16-byte granule (x14 = buffer + 1, x15 = buffer + 5)
    add("ldar x, unaligned", 0xC8DFFDC0)
    add("stlr x, unaligned", 0xC89FFDC1)
    add("ldadd x, unaligned", 0xF82201C3)
    add("ldar w, unaligned", 0x88DFFDE4)
    add("cas x, unaligned", 0xC8A27DC5)
    add("ldapur x, unaligned", 0xD95F31C6)
    add("ldxr x, unaligned", 0xC85F7DC7)
    add("ldapr x, unaligned", 0xF8BFC1C8)
    return stubs


def render(stubs: list[tuple[str, tuple[int, ...]]]) -> str:
    out = [".section __TEXT,__text", ".p2align 14", ".globl _stubs, _names, _count", "_stubs:"]
    for _, words in stubs:
        padded = (*words, RET, NOP)[:3]
        out.extend(f".long 0x{w:08x}" for w in padded)
    out += [".p2align 14", ".section __TEXT,__cstring", "_names:"]
    out.extend(f'.asciz "{name}"' for name, _ in stubs)
    out += [".section __TEXT,__const", ".p2align 2", f"_count: .long {len(stubs)}", ""]
    return "\n".join(out)


def main() -> int:
    sys.stdout.write(render(build()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
