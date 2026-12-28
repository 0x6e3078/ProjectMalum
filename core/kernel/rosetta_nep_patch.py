#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Patch your own copy of Rosetta 2's translator so x86 floating point gives an M1's results on the Pi.

Rosetta translates addsd, minss, cmpltsd, sqrtsd, minps, rcpps and similar instructions into single AArch64
instructions. That is only correct in Apple's alternate FP mode, which the Cortex-A76 doesn't have (docs/ROSETTA.md).
This script hooks the translator's code emitter, the one function every translated instruction word passes through.
The hook (rosetta_hook.c, compiled in HOOK_WORDS) appends a few ordinary instructions instead. Where it can't, it
appends an UNALLOCATED variant that keeps every register field: on the Pi that traps to the Malum EL1 shim, which
computes the x86 result (nep_emulate.h).

Rosetta reads the x86 parity flag as bit 26 of NZCV (`mrs xN, nzcv`, then `ubfx wD, wN, #26, #1`), a bit only Apple
cores have; on the A76 it reads 0, so `ucomisd` + `jp` never sees an unordered (NaN) compare. The hook makes such an
extract read bit 28 (V) and leaves V set after an unordered compare.

The inline sequences are from Pectin (github.com/Cosmo/pectin, tools/rosetta/hook.c, MIT).

Patch both translators:
  /Library/Apple/usr/libexec/oah/libRosettaRuntime   (JIT)
  /Library/Apple/usr/lib/libRosettaAot.dylib         (ahead-of-time translator run by oahd)

The patched files must be re-signed (--sign, macOS only, or `codesign -f -s - FILE`) and their CDHashes added to
the boot image's TrustCache (malum_pack.py --extra-bins FILE,...), and the AOT cache /var/db/oah must be cleared
so programs are translated again. Apple ships the x86 shared cache already translated: rosetta_aot_cache.py makes
those translations again. docs/ROSETTA.md has the full procedure.

The emitter and the register allocator are found by the shape of their code, not by address, so the script works on
any Rosetta build in which these are unchanged, and refuses (changing nothing) otherwise.

Usage:
  rosetta_nep_patch.py [--check] [--sign] INPUT [OUTPUT]
Without OUTPUT the file is patched in place and the original kept as INPUT.nep-orig.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

CPU_TYPE_ARM64 = 0x0100000C
MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
LC_SEGMENT_64 = 0x19

# The emitter: append the 32-bit word w1 to a {data, size, capacity} buffer at x0, growing it if needed.
#   stp x20, x19, [sp, #-0x20]! ; stp x29, x30, [sp, #0x10] ; add x29, sp, #0x10 ; mov x20, x1 ; mov x19, x0
#   ldp x8, x9, [x0] ; add x10, x8, #4 ; cmp x10, x9 ; b.lo +12 ; mov x0, x19 ; bl grow
#   ldr x8, [x19, #8] ; ldr x9, [x19] ; str w20, [x9, x8] ; ldr x8, [x19, #8] ; add x8, x8, #4
#   str x8, [x19, #8] ; ldp x29, x30, [sp, #0x10] ; ldp x20, x19, [sp], #0x20 ; ret
EMIT_WORD = [
    0xA9BE4FF4, 0xA9017BFD, 0x910043FD, 0xAA0103F4, 0xAA0003F3, 0xA940A408, 0x9100110A, 0xEB09015F,
    0x54000083, 0xAA1303E0, None, 0xF9400668, 0xF9400269, 0xB8286934, 0xF9400668, 0x91001108,
    0xF9000668, 0xA9417BFD, 0xA8C24FF4, 0xD65F03C0,
]  # fmt: skip
EMIT_WORD_FIRST = EMIT_WORD[0]

# How the allocator takes a free vector register, at ALLOCATOR_MASK in the translator's state:
#   ldr w8, [x19, #532] ; cbz w8, back ; rbit w9, w8 ; clz w0, w9 ; mov w9, #1 ; lsl w9, w9, w0 ; bic w8, w8, w9
#   str w8, [x19, #532]
# rosetta_hook.c reads the mask relative to the code buffer, 16 bytes into the same state.
ALLOCATOR = [0xB9421668, 0x34FFFF28, 0x5AC00109, 0x5AC01120, 0x52800029, 0x1AC02129, 0x0A290108, 0xB9021668]
# ... and its start value: v24 to v31.
ALLOCATOR_ALL = 0x52BFE008  # mov w8, #0xff000000

# rosetta_hook.c, compiled by build_rosetta_hook.py. None is the jump back to the emitter's second instruction.
HOOK_WORDS = [
    0x14000023, 0xA9BE4FF4, None, 0xA9BE7BFD, 0x910003FD, 0xA90153F3, 0xAA0003F3, 0x2A0103F4,
    0x32001021, 0x97FFFFF8, 0x529CFFC0, 0x120A0281, 0x72ABC7E0, 0x2A000021, 0xAA1303E0, 0x97FFFFF2,
    0x52807BC1, 0xAA1303E0, 0x72A3C4C1, 0x97FFFFEE, 0x52800BC1, 0xAA1303E0, 0x72A6E001, 0x97FFFFEA,
    0x32011681, 0xAA1303E0, 0xA94153F3, 0xA8C27BFD, 0x17FFFFE5, 0x0B022C42, 0x2A021422, 0x52838001,
    0x72A9D401, 0x2A010041, 0x17FFFFDF, 0xA9B97BFD, 0x53057C22, 0x53107C23, 0x910003FD, 0x52810004,
    0xA90153F3, 0x2A0103F3, 0xAA0003F4, 0xA9025BF5, 0x12001035, 0x72A3C404, 0xA90363F7, 0x120A0038,
    0x52818001, 0x72BFF401, 0x0A010261, 0xA9046BF9, 0xD3452677, 0xA90573FB, 0x6B04003F, 0x54000301,
    0xD34C3E61, 0x7100143F, 0x540002A8, 0xB9420401, 0x531E7C21, 0x71000C3F, 0x54000861, 0x7212067F,
    0x540005A1, 0x121B6A61, 0x97FFFFC1, 0x6B1702BF, 0x540000A0, 0x2A1703E2, 0x2A1503E1, 0xAA1403E0,
    0x97FFFFD5, 0x5280FC01, 0x7100031F, 0x72ADC081, 0x11410020, 0x1A800021, 0x1400001D, 0x528F8000,
    0x52880001, 0x72BFF700, 0x0A000260, 0x72A3C401, 0x6B01001F, 0x54000841, 0xD34F4A76, 0x529BE700,
    0x1AD62400, 0x36001740, 0xF27C027F, 0x7A5702A0, 0x540016E1, 0xB9420680, 0x531E7C00, 0x71000C1F,
    0x54000421, 0x71000EDF, 0x54000501, 0x121B6A61, 0xAA1403E0, 0x97FFFF9E, 0x5280FC01, 0x7100031F,
    0x72ADC101, 0x51410020, 0x1A801021, 0x2A0102A1, 0x14000016, 0x531B1061, 0x121B3E76, 0x121066D6,
    0x12140E73, 0x2A174021, 0x320012C2, 0x7140127F, 0x32001021, 0x1A821021, 0x529C8002, 0x72AFD402,
    0x2A010301, 0x2A020021, 0x97FFFF87, 0x528383E1, 0xAA1403E0, 0x72A5CC01, 0x2A0102C1, 0x97FFFF82,
    0x17FFFFC3, 0x32010261, 0xA9425BF5, 0xAA1403E0, 0xA94363F7, 0xA94153F3, 0xA9446BF9, 0xA94573FB,
    0xA8C77BFD, 0x17FFFF78, 0x32001261, 0xAA1403E0, 0x97FFFF75, 0x710012DF, 0x540000C0, 0x710016DF,
    0x54FFFAC1, 0x5280FC01, 0x72ADC101, 0x17FFFFD8, 0x5280FC01, 0x72ADC081, 0x17FFFFD5, 0x529F8000,
    0x529C8001, 0x72BBE400, 0x0A000264, 0x12001076, 0x72ABC401, 0x6B01009F, 0x54000421, 0x372013B3,
    0x52A41000, 0x0A000260, 0x7160001F, 0x54001320, 0xB9420680, 0x36F80100, 0x32001261, 0xAA1403E0,
    0x97FFFF59, 0x6B1602BF, 0x54FFF3E0, 0x2A1603E2, 0x17FFFF9A, 0x6B1602BF, 0x7A5712A4, 0x540000C0,
    0x331012B3, 0x2A1603E2, 0x2A1503E1, 0xAA1403E0, 0x97FFFF69, 0xD3505260, 0x6B15001F, 0x540000C1,
    0x12027A60, 0x32090261, 0x32150000, 0xF263027F, 0x1A800033, 0x2A1303E1, 0x17FFFFC4, 0x529F8001,
    0x529E8004, 0x72B7E401, 0x0A010261, 0x72A1C404, 0x6B04003F, 0x540005E1, 0xB9420680, 0x36F80080,
    0x528003F8, 0x6B1802BF, 0x540000A1, 0x6B1702BF, 0x7A5612A4, 0x540021A0, 0x2A1503F8, 0x531B6AD6,
    0x121B3E63, 0x2A1742C0, 0x12106463, 0xF269027F, 0x2A180000, 0x2A180063, 0x52A80801, 0x1A800063,
    0x0A010261, 0x529C8000, 0x2A030021, 0x72A5D400, 0x2A000021, 0xAA1403E0, 0x97FFFF23, 0x52838019,
    0x52807C01, 0x72A5CC19, 0x72A803E1, 0x2A190319, 0x0A010261, 0x2A190021, 0xAA1403E0, 0x97FFFF1A,
    0x6B1802BF, 0x54002A60, 0xA9446BF9, 0x2A1803E2, 0xA94573FB, 0x2A1503E1, 0xA94363F7, 0xAA1403E0,
    0xA9425BF5, 0xA94153F3, 0xA8C77BFD, 0x17FFFF2A, 0x1177C000, 0x529B0001, 0x0A000260, 0x72A9D421,
    0x6B01001F, 0x54000341, 0x52A80801, 0x4A010261, 0x528807E0, 0x72BAA000, 0x6B00003F, 0x54002101,
    0x5280FFC1, 0xAA1403E0, 0x72A353E1, 0x97FFFEFE, 0x52800C41, 0xAA1403E0, 0x72AA8001, 0x97FFFEFA,
    0x52837C61, 0xAA1403E0, 0x72AF4821, 0x97FFFEF6, 0x52800041, 0xAA1403E0, 0x72A28001, 0x97FFFEF2,
    0x52807BE1, 0x72AE2001, 0x17FFFF70, 0x12165660, 0x529B0001, 0x12027800, 0x72ABD421, 0x6B01001F,
    0x540003A1, 0x52140661, 0x12164C20, 0x528D0002, 0x12097800, 0x72A26342, 0x6B02001F, 0x54FFEC61,
    0x52884000, 0xD3452422, 0x72BAA760, 0x2A000042, 0xF9400680, 0xD2800084, 0x92800066, 0xF1004C1F,
    0xD342FC05, 0xD2800020, 0x9A8490A4, 0xEB04001F, 0x54FFEAC8, 0xF9400283, 0x9B060C03, 0xB8657863,
    0x6B03005F, 0x540020C1, 0x11408021, 0x11200021, 0x17FFFF4E, 0x528F8000, 0x52880001, 0x72BFF7C0,
    0x0A000260, 0x72A3C501, 0x6B01001F, 0x54000100, 0x529D8000, 0x529D0001, 0x72B3F7E0, 0x0A000260,
    0x72A1C421, 0x6B01001F, 0x54001301, 0xB9420680, 0x531E7C00, 0x71000C1F, 0x54001DE1, 0x529D801B,
    0x529D0000, 0x72B3F7FB, 0x0A1B027B, 0x12001042, 0x72A1C420, 0x6B00037F, 0x54000181, 0x1202027A,
    0x528003B7, 0x1AD72677, 0x120002F7, 0x6B00037F, 0x54000120, 0x35000D97, 0x52980019, 0x72A3C4B9,
    0x2A190319, 0x14000015, 0x5280001A, 0x528001F7, 0x17FFFFF5, 0xD35E7B40, 0xD34C3261, 0x52000000,
    0x7100031F, 0x12001C00, 0x530C7E63, 0x1A800020, 0x35001A20, 0x710002FF, 0x52930000, 0x52930001,
    0x2A1A0319, 0x72A1D420, 0x72A5C421, 0x1A810000, 0x1A950042, 0x2A000339, 0x529D0000, 0x2A037F16,
    0x1200007C, 0x72A1C420, 0x528003E3, 0x6B00037F, 0x72A3C703, 0x1A9F17E4, 0x2A0302C3, 0x34000137,
    0x12002661, 0xAA1403E0, 0x2A190021, 0x290C93E2, 0xB9006FE3, 0x97FFFE84, 0x294C93E2, 0xB9406FE3,
    0x7100031F, 0x531B6842, 0x7A401884, 0x54000860, 0x350008DC, 0x2A030041, 0xAA1403E0, 0xB90067E2,
    0x97FFFE79, 0xB94067E2, 0x528783C1, 0xAA1403E0, 0x72A9C301, 0x2A010041, 0x97FFFE73, 0x52807BE1,
    0xAA1403E0, 0x72B3CCE1, 0x97FFFE6F, 0x52807FE1, 0x72A3C701, 0x2A0102C1, 0xAA1403E0, 0x97FFFE6A,
    0x350000B7, 0x12002661, 0xAA1403E0, 0x2A190021, 0x97FFFE65, 0x7100031F, 0x528783C0, 0x529C03C1,
    0x72BA5F00, 0x72AA5721, 0x0B1C3800, 0x0B1C4421, 0x1A800021, 0xAA1403E0, 0x97FFFE5B, 0x529D0000,
    0x52807BE1, 0x72A1C420, 0x6B00037F, 0x540004A1, 0x52818000, 0x7100031F, 0x72A9C080, 0x11410002,
    0x1A820000, 0x2A010001, 0xAA1403E0, 0x97FFFE4E, 0x529D8000, 0x72A5D400, 0x2A000340, 0x53103EA1,
    0x2A000300, 0x321F2021, 0x2A1A02B5, 0x2A000021, 0xAA1403E0, 0x97FFFE44, 0x5283FC01, 0x72A5DFC1,
    0x17FFFEAB, 0x52880019, 0x2A1503E2, 0x72A3C4F9, 0x2A190319, 0x17FFFFA9, 0x529D0000, 0x72A1C420,
    0x6B00037F, 0x540000A1, 0x2A1A0303, 0x529703E0, 0x72A1D420, 0x2A000063, 0x2A030041, 0x17FFFFC7,
    0x7100031F, 0x52B3CCE2, 0x52A3C4E0, 0x1A820000, 0x2A010001, 0xAA1403E0, 0x97FFFE2B, 0x529D8000,
    0x72AFD400, 0x17FFFFDE, 0x52880BE0, 0x72BAA000, 0x6B00027F, 0x54000341, 0xF9400680, 0xF1000C1F,
    0x54FFDBA9, 0xF9400281, 0x927EF400, 0x8B000020, 0x529F80E1, 0x72BFE401, 0xB85FC000, 0x0A010000,
    0x52840001, 0x72A3C401, 0x6B01001F, 0x54FFDA41, 0x5282FFC1, 0xAA1403E0, 0x72B353E1, 0x97FFFE12,
    0x52967FC1, 0xAA1403E0, 0x72BB53C1, 0x97FFFE0E, 0x528F78A1, 0x72B74841, 0x17FFFE8C, 0x51010000,
    0x6B00027F, 0x54000181, 0x528843C1, 0xAA1403E0, 0x72BAA761, 0x97FFFE04, 0x52807BC1, 0x72BA4C61,
    0xAA1403E0, 0x97FFFE00, 0x528843C1, 0x72BAA361, 0x17FFFE7E, 0x2A1303E1, 0x17FFFEF6, 0x12887C00,
    0x528101A2, 0x0A000020, 0x72A74002, 0x6B02001F, 0x54FFE1C1, 0x528403C0, 0xF272003F, 0x72AA6120,
    0x11420802, 0x1A820000, 0x121B1261, 0x2A000021, 0xAA1403E0, 0x97FFFDEC, 0x52801461, 0xAA1403E0,
    0x72AA8001, 0x97FFFDE8, 0x52807BE1, 0xAA1403E0, 0x72A563C1, 0x97FFFDE4, 0x528843C1, 0xAA1403E0,
    0x72BAA761, 0x97FFFDE0, 0x52807BC1, 0xAA1403E0, 0x72B64C61, 0x97FFFDDC, 0x52800081, 0xAA1403E0,
    0x72A28001, 0x97FFFDD8, 0x52807BE1, 0xAA1403E0, 0x72A563C1, 0x97FFFDD4, 0x528843C1, 0xAA1403E0,
    0x72BAA761, 0x97FFFDD0, 0x529F7BC1, 0x72B24C41, 0x17FFFFCC, 0x2A1303E1, 0x17FFFEE4, 0x4A030043,
    0xF240107F, 0x54FFC920, 0x91000400, 0x17FFFEF0, 0xA94153F3, 0xA9425BF5, 0xA94363F7, 0xA9446BF9,
    0xA94573FB, 0xA8C77BFD, 0xD65F03C0,
]  # fmt: skip

# Earlier versions of the hook, which only marked: without and with the parity flag. A file patched with one is
# upgraded in place: the hook sits at the same address and the new one only needs zero padding after it.
OLD_WORDS_V1 = [
    0x52818010, 0x72BFF410, 0x0A100031, 0x52810010, 0x72A3C410, 0x6B10023F, 0x540000C1, 0x530C3C31,
    0x7100163F, 0x54000568, 0x32010021, 0x14000029, 0x528F8010, 0x72BFF410, 0x0A100031, 0x52880010,
    0x72A3C410, 0x6B10023F, 0x540001E1, 0x12001030, 0x53052431, 0x6B11021F, 0x540003C1, 0x7100421F,
    0x54000382, 0x530F5031, 0x71003E3F, 0x54000328, 0x529BE710, 0x1AD12610, 0x360002D0, 0x32010021,
    0x14000014, 0x529F8010, 0x72BBE410, 0x0A100031, 0x529C8010, 0x72ABC410, 0x6B10023F, 0x540001A1,
    0x12001030, 0x53105031, 0x6B11021F, 0x54000121, 0x7100421F, 0x540000E2, 0x37E80081, 0x37B800A1,
    0x32090021, 0x14000003, 0x12027821, 0x32150021, EMIT_WORD_FIRST, None,
]  # fmt: skip

OLD_WORDS_V2 = [
    0x52818010, 0x72BFF410, 0x0A100031, 0x52810010, 0x72A3C410, 0x6B10023F, 0x540000C1, 0x530C3C31,
    0x7100163F, 0x540008A8, 0x32010021, 0x14000043, 0x528F8010, 0x72BFF410, 0x0A100031, 0x52880010,
    0x72A3C410, 0x6B10023F, 0x540001E1, 0x12001030, 0x53052431, 0x6B11021F, 0x54000701, 0x7100421F,
    0x540006C2, 0x530F5031, 0x71003E3F, 0x54000668, 0x529BE710, 0x1AD12610, 0x36000610, 0x32010021,
    0x1400002E, 0x529F8010, 0x72BBE410, 0x0A100031, 0x529C8010, 0x72ABC410, 0x6B10023F, 0x540001C1,
    0x12001030, 0x53105031, 0x6B11021F, 0x54000461, 0x7100421F, 0x54000422, 0x37E80081, 0x37B803E1,
    0x32090021, 0x1400001D, 0x12027821, 0x32150021, 0x1400001A, 0x12164C31, 0x12097A31, 0x528D0010,
    0x72A26350, 0x6B10023F, 0x54000281, 0xA9402408, 0x5305242A, 0x52884010, 0x72BAA770, 0x2A10014A,
    0x52800090, 0xB40001A9, 0xD1001129, 0xB8696911, 0x4A0A0231, 0x340000D1, 0x7200123F, 0x540000E0,
    0x71000610, 0x54FFFF01, 0x14000004, 0x52810010, 0x72A00050, 0x0B100021, EMIT_WORD_FIRST, None,
]  # fmt: skip


class PatchError(Exception):
    pass


def branch(src: int, dst: int) -> int:
    off = dst - src
    if off % 4 or not -(1 << 27) <= off < (1 << 27):
        raise PatchError(f"branch from {src:#x} to {dst:#x} out of range")
    return 0x14000000 | ((off >> 2) & 0x3FFFFFF)


@dataclass
class Text:
    slice_off: int  # file offset of the arm64 slice
    vmaddr: int
    fileoff: int  # of __TEXT, relative to the slice
    filesize: int
    text_start: int  # __text section, relative to the slice
    text_end: int
    sections_end: int  # end of the last section in __TEXT, relative to the slice


def arm64_slice(data: bytes) -> tuple[int, int]:
    """(offset, size) of the arm64 Mach-O in a thin or universal file."""
    if len(data) < 32:
        raise PatchError("file too short for Mach-O")
    (be_magic,) = struct.unpack_from(">I", data, 0)
    if be_magic in (FAT_MAGIC, FAT_MAGIC_64):
        (nfat,) = struct.unpack_from(">I", data, 4)
        for i in range(nfat):
            if be_magic == FAT_MAGIC:
                cputype, _sub, off, size, _al = struct.unpack_from(">iiIII", data, 8 + 20 * i)
            else:
                cputype, _sub, off, size, _al, _r = struct.unpack_from(">iiQQII", data, 8 + 32 * i)
            if cputype == CPU_TYPE_ARM64:
                return off, size
        raise PatchError("universal file has no arm64 slice")
    magic, cputype = struct.unpack_from("<Ii", data, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise PatchError("not an arm64 Mach-O")
    return 0, len(data)


def parse_text(data: bytes) -> Text:
    base, size = arm64_slice(data)
    magic, cputype, _sub, _ft, ncmds, sizeofcmds = struct.unpack_from("<IiiIII", data, base)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise PatchError("arm64 slice is not a 64-bit Mach-O")
    off = base + 32
    end_cmds = off + sizeofcmds
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end_cmds:
            raise PatchError("malformed load commands")
        if cmd == LC_SEGMENT_64:
            segname = data[off + 8 : off + 24].rstrip(b"\0")
            vmaddr, _vmsize, fileoff, filesize, _maxp, _initp, nsects, _fl = struct.unpack_from("<QQQQiiII", data, off + 24)
            if segname == b"__TEXT":
                text_start = text_end = None
                sections_end = 0
                for s in range(nsects):
                    so = off + 72 + 80 * s
                    sectname = data[so : so + 16].rstrip(b"\0")
                    _addr, ssize, soff = struct.unpack_from("<QQI", data, so + 32)
                    if soff:
                        sections_end = max(sections_end, soff + ssize)
                    if sectname == b"__text":
                        text_start, text_end = soff, soff + ssize
                if text_start is None:
                    raise PatchError("no __TEXT,__text section")
                if fileoff + filesize > size:
                    raise PatchError("__TEXT extends past the end of the file")
                return Text(base, vmaddr, fileoff, filesize, text_start, text_end, sections_end)
        off += cmdsize
    raise PatchError("no __TEXT segment")


def _word_regex(words: list[int | None]) -> re.Pattern[bytes]:
    parts = []
    for w in words:
        if w is None:  # bl: 0x94000000 | imm26
            parts.append(b"[\\x00-\\xff]{3}[\\x94-\\x97]")
        else:
            parts.append(re.escape(struct.pack("<I", w)))
    return re.compile(b"".join(parts), re.DOTALL)


def find_emitter(data: bytes, t: Text) -> int:
    """Slice-relative offset of the emitter. Matches its body after the first word, which the patch replaces."""
    rx = _word_regex(EMIT_WORD[1:])
    lo, hi = t.slice_off + t.text_start, t.slice_off + t.text_end
    hits = [m.start() - 4 - t.slice_off for m in rx.finditer(data, lo, hi) if (m.start() - lo) % 4 == 0]
    hits = [h for h in hits if h >= t.text_start]
    if len(hits) != 1:
        raise PatchError(f"expected exactly one code emitter, found {len(hits)}: unsupported Rosetta build")
    return hits[0]


def check_allocator(data: bytes, t: Text) -> None:
    text = data[t.slice_off + t.text_start : t.slice_off + t.text_end]
    if len(_word_regex(ALLOCATOR).findall(text)) != 1 or not _word_regex([ALLOCATOR_ALL]).search(text):
        raise PatchError("the translator's register allocator is not the known one: unsupported Rosetta build")


def cave_bytes(cave: int, emitter: int, words: list[int | None] = HOOK_WORDS) -> bytes:
    words = list(words)
    back = words.index(None)
    words[back] = branch(cave + 4 * back, emitter + 4)
    return struct.pack(f"<{len(words)}I", *words)


def plan(data: bytes) -> tuple[str, Text, int, int]:
    """('unpatched' | 'patched' | 'patched-v1' | 'patched-v2', text, emitter, cave), all offsets slice-relative."""
    t = parse_text(data)
    emitter = find_emitter(data, t)
    check_allocator(data, t)
    (first,) = struct.unpack_from("<I", data, t.slice_off + emitter)
    need = 4 * len(HOOK_WORDS)
    if first == EMIT_WORD_FIRST:
        cave = (t.sections_end + 15) & ~15
        if cave + need > t.fileoff + t.filesize:
            raise PatchError(f"no room after the last __TEXT section ({t.fileoff + t.filesize - cave} bytes)")
        if any(data[t.slice_off + cave : t.slice_off + cave + need]):
            raise PatchError(f"the space after the last __TEXT section at {cave:#x} is not empty")
        return "unpatched", t, emitter, cave
    if (first & 0xFC000000) == 0x14000000:
        off = (first & 0x3FFFFFF) << 2
        if off & (1 << 27):
            off -= 1 << 28
        cave = emitter + off
        at = t.slice_off + cave
        if 0 <= cave and at + need <= len(data) and data[at : at + need] == cave_bytes(cave, emitter):
            return "patched", t, emitter, cave
        for name, words in (("patched-v2", OLD_WORDS_V2), ("patched-v1", OLD_WORDS_V1)):
            old = cave_bytes(cave, emitter, words)
            if 0 <= cave and data[at : at + len(old)] == old:
                if cave + need > t.fileoff + t.filesize or any(data[at + len(old) : at + need]):
                    raise PatchError("patched by an earlier version of this script, and the new hook does not fit: "
                                     "start again from the .nep-orig file")
                return name, t, emitter, cave
    raise PatchError("the emitter's first instruction is neither the original nor this patch: unknown file")


def patch_bytes(data: bytes) -> tuple[bytes, str, int, int]:
    """Patch (or upgrade an earlier patch); returns (data, state before, emitter, cave)."""
    state, t, emitter, cave = plan(data)
    if state == "patched":
        return data, state, emitter, cave
    out = bytearray(data)
    out[t.slice_off + cave : t.slice_off + cave + 4 * len(HOOK_WORDS)] = cave_bytes(cave, emitter)
    struct.pack_into("<I", out, t.slice_off + emitter, branch(emitter, cave))
    return bytes(out), state, emitter, cave


def write_atomic(path: Path, data: bytes, mode: int) -> None:
    tmp = path.with_name(path.name + ".nep-tmp")
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def sign(path: Path) -> str:
    subprocess.run(["codesign", "-f", "-s", "-", "--preserve-metadata=identifier", str(path)], check=True)
    info = subprocess.run(["codesign", "-dvvv", str(path)], capture_output=True, text=True, check=True)
    for line in (info.stderr + info.stdout).splitlines():
        if line.startswith("CDHash="):
            return line.split("=", 1)[1].strip()
    raise PatchError("codesign printed no CDHash")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path, nargs="?", help="default: patch INPUT in place, keep INPUT.nep-orig")
    ap.add_argument("--check", action="store_true", help="only report whether INPUT is patched (exit 0 if it is)")
    ap.add_argument("--sign", action="store_true", help="ad-hoc sign the result and print its CDHash (macOS)")
    args = ap.parse_args(argv)

    data = args.input.read_bytes()
    try:
        new, state, emitter, cave = patch_bytes(data)
    except PatchError as e:
        print(f"{args.input}: {e}", file=sys.stderr)
        return 1
    print(f"{args.input}: {state} (emitter at {emitter:#x}, hook at {cave:#x})")
    if args.check:
        return 0 if state == "patched" else 2
    out = args.output or args.input
    if state != "patched":
        if args.output is None and state == "unpatched":
            backup = args.input.with_name(args.input.name + ".nep-orig")
            if not backup.exists():
                shutil.copy2(args.input, backup)
                print(f"original kept as {backup}")
        write_atomic(out, new, args.input.stat().st_mode & 0o7777)
        print(f"wrote {out}")
    elif args.output is not None and args.output != args.input:
        write_atomic(out, new, args.input.stat().st_mode & 0o7777)
        print(f"copied to {out}")
    if args.sign:
        if sys.platform != "darwin":
            print("--sign needs macOS codesign", file=sys.stderr)
            return 1
        print(f"CDHash {sign(out)}")
    elif state != "patched":
        print("the old signature is now invalid: run `codesign -f -s - FILE`, then add FILE to the TrustCache")
    return 0


if __name__ == "__main__":
    sys.exit(main())
