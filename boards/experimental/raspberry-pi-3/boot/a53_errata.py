# SPDX-License-Identifier: MIT
"""Work around Cortex-A53 erratum 843419, which affects the Raspberry Pi 3's r0p4 cores, in a linked kernel.

An ADRP in the last two words of a 4 KiB page can give a wrong address to a load or store three or four instructions
on, if a load or store comes in between. Like a linker would, move that last access to a veneer: a branch in its place
breaks the sequence. Offsets are file offsets; the text and the veneers move together, so branches need no VAs."""
from __future__ import annotations

import struct


def _word(buf, a: int) -> int:
    return struct.unpack_from("<I", buf, a)[0]


def _branch(src: int, dst: int) -> int:
    delta = (dst - src) >> 2
    if not -(1 << 25) <= delta < 1 << 25:
        raise RuntimeError(f"erratum veneer out of branch range: {src:#x} -> {dst:#x}")
    return 0x14000000 | (delta & 0x3FFFFFF)


def _branch_target(a: int, w: int) -> int | None:
    if w >> 26 != 5:
        return None
    return a + (((w & 0x3FFFFFF) ^ (1 << 25)) - (1 << 25)) * 4


def _is_ldst(w: int) -> bool:
    return (w >> 25) & 5 == 4


def _is_uimm_ldst(w: int, base: int) -> bool:
    return (w >> 24) & 0x3B == 0x39 and (w >> 5) & 31 == base


def _is_branch(w: int) -> bool:
    return (w >> 26) & 7 == 5


def _ldst_writes(w: int, reg: int) -> bool:
    """Does this load or store overwrite reg, as its target or by writeback?"""
    simd = (w >> 26) & 1
    rt, base = w & 31, (w >> 5) & 31
    if (w >> 24) & 0x3B == 0x18:  # literal
        return not simd and rt == reg
    if (w >> 25) & 0x1D == 0x14:  # pair
        writeback = (w >> 23) & 3 in (1, 3)
        return bool((writeback and base == reg) or (not simd and (w >> 22) & 1 and reg in (rt, (w >> 10) & 31)))
    if (w >> 24) & 0x3F == 0x08:  # exclusive and ordered; a store-exclusive writes its status register
        return bool(((w >> 22) & 1 and reg in (rt, (w >> 10) & 31)) or (w >> 16) & 31 == reg)
    writeback = (w >> 24) & 0x3B == 0x38 and not (w >> 21) & 1 and (w >> 10) & 1
    return bool((writeback and base == reg) or (not simd and (w >> 22) & 3 and rt == reg))


def find_843419(buf, lo: int, hi: int) -> list[int]:
    """Offsets of the accesses that must move, for text in [lo, hi)."""
    sites = []
    for page in range(lo & ~0xFFF, hi, 0x1000):
        for a in (page + 0xFF8, page + 0xFFC):
            if a < lo or a + 16 > hi or _word(buf, a) & 0x9F000000 != 0x90000000:
                continue
            reg = _word(buf, a) & 31
            second, third, fourth = struct.unpack_from("<3I", buf, a + 4)
            if not _is_ldst(second) or _ldst_writes(second, reg):
                continue
            if _is_uimm_ldst(third, reg):
                sites.append(a + 8)
            elif not _is_branch(third) and _is_uimm_ldst(fourth, reg):
                sites.append(a + 12)
    return sites


def fix_843419(buf: bytearray, lo: int, hi: int, veneer_lo: int, veneer_hi: int) -> int:
    """Fill veneers downward from veneer_hi. Returns how many accesses were moved."""
    sites = find_843419(buf, lo, hi)
    at = veneer_hi
    for site in sites:
        at -= 8
        if at < veneer_lo:
            raise RuntimeError(f"no room for {len(sites)} erratum 843419 veneers")
        struct.pack_into("<2I", buf, at, _word(buf, site), _branch(at + 4, site + 4))
        struct.pack_into("<I", buf, site, _branch(site, at))
    if find_843419(buf, lo, hi):
        raise RuntimeError("erratum 843419 sequences remain")
    return len(sites)


def unfix_843419(buf: bytearray, veneer_lo: int, veneer_hi: int) -> None:
    """Put the moved accesses back, before the veneers are overwritten."""
    for at in range(veneer_hi - 8, veneer_lo - 1, -8):
        back = _branch_target(at + 4, _word(buf, at + 4))
        if back is None or veneer_lo <= back < veneer_hi or _branch_target(back - 4, _word(buf, back - 4)) != at:
            return
        struct.pack_into("<I", buf, back - 4, _word(buf, at))


def macho_segment(buf, name: str) -> tuple[int, int]:
    """File range of a 64-bit Mach-O segment."""
    at = 32
    for _ in range(_word(buf, 16)):
        cmd, size = struct.unpack_from("<II", buf, at)
        if cmd == 0x19 and bytes(buf[at + 8:at + 24]).rstrip(b"\0") == name.encode():
            offset, length = struct.unpack_from("<QQ", buf, at + 40)
            return offset, offset + length
        at += size
    raise RuntimeError(f"no {name} segment")
