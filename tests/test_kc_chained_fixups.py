#!/usr/bin/env python3
"""A synthetic kernelcache with a DYLD_CHAINED_PTR_64_KERNEL_CACHE chain.

From Sven Guenther's PR #33 (github.com/Cam396/ProjectMalum/pull/33, 1860236). His builder resolved
the chains into a flat file. Main keeps them as they are (extract_ipsw.py writes the Mach-O
unchanged), so his image is checked here against the two places main reads it: gen_vma2_kpi's
chained-pointer decoder and extract_ipsw's Mach-O check.
"""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
sys.path.insert(0, str(REPO_ROOT / "malum-xlate"))

import extract_ipsw  # noqa: E402
import gen_vma2_kpi  # noqa: E402

SEG_OFF = 0x100
PAGE_START = 0x10


def synthetic_kernelcache() -> bytes:
    """Sven's layout: one LC_DYLD_CHAINED_FIXUPS and one page holding a two-pointer chain."""
    cf_off = 0x200
    buf = bytearray(0x400)
    struct.pack_into("<8I", buf, 0, 0xFEEDFACF, 0x0100000C, 0xC0000002, 12, 1, 16, 0, 0)
    struct.pack_into("<4I", buf, 32, 0x80000034, 16, cf_off, 0x80)
    # Two chained pointers at SEG_OFF + 0x10 (next=2 -> +8 bytes) and SEG_OFF + 0x18 (next=0)
    p0 = (0x00123450 & 0x3FFFFFFF) | (2 << 51) | (1 << 63)
    p1 = (0x00654320 & 0x3FFFFFFF) | (0 << 51)
    struct.pack_into("<QQ", buf, SEG_OFF + PAGE_START, p0, p1)
    # dyld_chained_fixups_header -> starts_off=0x1c -> seg_count=1 -> seg_off[0]=8
    struct.pack_into("<7I", buf, cf_off, 0, 0x1C, 0, 0, 0, 1, 0)
    starts = cf_off + 0x1C
    struct.pack_into("<II", buf, starts, 1, 8)
    seg_hdr = starts + 8
    struct.pack_into("<IHHQIH", buf, seg_hdr, 24, 16384, 8, SEG_OFF, 0, 1)
    struct.pack_into("<H", buf, seg_hdr + 22, PAGE_START)
    return bytes(buf)


class TestKernelcacheChains(unittest.TestCase):
    def test_kernel_cache_chain_decodes_to_vma2_addresses(self) -> None:
        img = synthetic_kernelcache()
        fmt = gen_vma2_kpi.chained_pointer_format(img)
        self.assertEqual(fmt, gen_vma2_kpi.DYLD_CHAINED_PTR_64_KERNEL_CACHE)
        first_at = SEG_OFF + PAGE_START
        first = struct.unpack_from("<Q", img, first_at)[0]
        second_at = first_at + ((first >> 51) & 0xFFF) * 4  # this format's stride is 4 bytes
        second = struct.unpack_from("<Q", img, second_at)[0]
        self.assertEqual((second_at - first_at, (second >> 51) & 0xFFF), (8, 0))
        base = 0xFFFFFE0007004000  # Sven's VMA2_VIRT_BASE
        self.assertEqual((gen_vma2_kpi.VIRT_BASE, extract_ipsw.VMA2_VIRT_BASE), (base, base))
        self.assertEqual([gen_vma2_kpi.decode_chained_ptr(v, fmt) for v in (first, second)],
                         [base + 0x00123450, base + 0x00654320])

    def test_extract_ipsw_rejects_what_is_not_the_vma2_kernelcache(self) -> None:
        with self.assertRaises(ValueError):
            extract_ipsw.check_flat_layout(b"NOT_A_MACHO" * 8)
        with self.assertRaisesRegex(ValueError, "__TEXT_EXEC"):
            extract_ipsw.check_flat_layout(synthetic_kernelcache())


if __name__ == "__main__":
    unittest.main()
