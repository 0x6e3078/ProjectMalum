#!/usr/bin/env python3
"""ensure_rosetta_aot_supplement (core/kernel/inject_el1_shim.py) on a synthetic kernelcache."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import inject_el1_shim as ij  # noqa: E402


def adrp_add(pc: int, target: int, rd: int = 0) -> tuple[int, int]:
    imm = ((target & ~0xFFF) - (pc & ~0xFFF)) >> 12
    adrp = 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd
    add = 0x91000000 | ((target & 0xFFF) << 10) | (rd << 5) | rd
    return adrp, add


class TestAotSupplement(unittest.TestCase):
    fn = ij.AMFI_SUPPL_FN_VA
    site = ij.AMFI_SUPPL_POLICY_CALL_VA
    text_off = ij.off(ij.AMFI_SUPPL_FN_VA) & ~0xFFF

    def image(self, fn_va: int | None = None) -> bytearray:
        fn = self.fn if fn_va is None else fn_va
        kc = bytearray(ij.off(self.site) + 0x1000)
        s1, s2 = ij.AMFI_SUPPL_STRINGS
        kc[0x1000 : 0x1000 + len(s1)] = s1
        kc[0x1100 : 0x1100 + len(s2)] = s2
        base = ij.VIRT_BASE
        words = [0xD503237F, *adrp_add(fn + 4, base + 0x1000), *adrp_add(fn + 12, base + 0x1100, rd=8)]
        struct.pack_into(f"<{len(words)}I", kc, ij.off(fn), *words)
        struct.pack_into("<2I", kc, ij.off(self.site), ij.enc_bl(self.site, ij.AMFI_SUPPL_POLICY_FN),
                         ij.AMFI_SUPPL_POLICY_NEXT)
        return kc

    def run_patch(self, kc: bytearray, **kw: bool) -> bool:
        return ij.ensure_rosetta_aot_supplement(kc, text_off=self.text_off, text_size=0x2000, **kw)

    def test_patches_once_and_reinject_accepts_it(self) -> None:
        kc = self.image()
        before = bytes(kc)
        self.assertTrue(self.run_patch(kc))
        self.assertEqual(ij.rd32(kc, self.site), ij.MOV_W0_0)
        self.assertEqual([i for i in range(len(kc)) if kc[i] != before[i]],
                         list(range(ij.off(self.site), ij.off(self.site) + 4)))
        self.assertFalse(self.run_patch(kc, allow_already_patched=True))
        with self.assertRaises(RuntimeError):
            self.run_patch(kc)  # a fresh inject must see the original call

    def test_rejects_other_code(self) -> None:
        kc = self.image()
        ij.wr32(kc, self.site, ij.enc_bl(self.site, ij.AMFI_SUPPL_POLICY_FN + 4))
        with self.assertRaisesRegex(RuntimeError, "unexpected instruction"):
            self.run_patch(kc)
        kc = self.image()
        ij.wr32(kc, self.site + 4, 0xD503201F)
        with self.assertRaisesRegex(RuntimeError, "not the 26B131"):
            self.run_patch(kc)
        kc = self.image(fn_va=self.fn + 0x40)  # the strings are used by a function somewhere else
        with self.assertRaisesRegex(RuntimeError, "not the 26B131"):
            self.run_patch(kc)


if __name__ == "__main__":
    unittest.main()
