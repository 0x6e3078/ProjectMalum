#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Workloop owner-guess patch in filt_wlupdate() (core/kernel/inject_el1_shim.py)."""
from __future__ import annotations

import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import inject_el1_shim as m  # noqa: E402

WL_VA = 0xFFFFFE000A49EFB0
WL_ORIG = (0x3942CE88, 0x7100151F, 0x54000721, 0xF8498288, 0xF100011F)
WL_NEW = (0x3942DA8A, 0x2A0A0108, 0x35FFFCA8, 0x14000039)
HALT_VA = m.VIRT_BASE + 0x1000
OTHER_PATCHES = (
    (0xFFFFFE0007FB0574, 0x35000242), (0xFFFFFE0008AACA64, 0x36F80468), (0xFFFFFE000952D1B8, 0xB40002C9),
    (m.CSR_BOOTSTRAP_ZERO_VA, m.CSR_BOOTSTRAP_ZERO_ORIG), (0xFFFFFE0009BCC3EC, 0xD503237F),
    (0xFFFFFE0009BD431C, 0x360016C0), (0xFFFFFE000844C74C, 0xD503237F), (0xFFFFFE000A52FE20, 0x340003C0),
    (0xFFFFFE000A7BD7C0, 0x92800001), (0xFFFFFE000A7E811C, 0xD2958001), (0xFFFFFE000A474EDC, 0x940D1D9F),
    (0xFFFFFE000A475128, 0x35004168), (0xFFFFFE00089AE00C, 0xD503237F), (0xFFFFFE00089A86A8, 0xF0FF52A0),
    (0xFFFFFE0008AAE410, 0x97FFFC78), (0xFFFFFE0008AAE428, 0x97FFFCD0), (0xFFFFFE0008AAE4C8, 0x97FFFD7D),
    (m.HW_CRYPT_VA, 0xD503245F), (HALT_VA, 0xD503237F),
    *((va, 0x52800022) for va in (0xFFFFFE00089A8B48, 0xFFFFFE00089A8BDC,
                                  0xFFFFFE00089A8C70, 0xFFFFFE00089A8D04)),
)


def adrp_add(pc: int, target: int, rd: int = 0) -> tuple[int, int]:
    imm = ((target & ~0xFFF) - (pc & ~0xFFF)) >> 12
    return (0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd,
            0x91000000 | ((target & 0xFFF) << 10) | (rd << 5) | rd)


class TestFiltWlupdatePatch(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        kc = bytearray(m.TEXT_EXEC_OFF + m.TEXT_EXEC_SIZE)
        for va, word in (*OTHER_PATCHES, *((va, orig) for va, orig, _ in m.TRANSLATED_IMPDEF_SITES)):
            m.wr32(kc, va, word)
        struct.pack_into("<5I", kc, m.off(WL_VA), *WL_ORIG)
        struct.pack_into("<3I", kc, m.off(m.TEXT_CRYPTER_START_VA), *m.TEXT_CRYPTER_START_ORIG)
        m.wr32(kc, m.TEXT_CRYPTER_START_VA + m.TEXT_CRYPTER_TIMEOUT_OFF, m.TEXT_CRYPTER_TIMEOUT_ORIG)
        for pos, s in ((0x2000, m.AMFI_SUPPL_STRINGS[0]), (0x2100, m.AMFI_SUPPL_STRINGS[1])):
            kc[pos:pos + len(s)] = s
        fn, site = m.AMFI_SUPPL_FN_VA, m.AMFI_SUPPL_POLICY_CALL_VA
        struct.pack_into("<5I", kc, m.off(fn), 0xD503237F, *adrp_add(fn + 4, m.VIRT_BASE + 0x2000),
                         *adrp_add(fn + 12, m.VIRT_BASE + 0x2100, rd=8))
        bl = m.enc_bl(site, m.AMFI_SUPPL_POLICY_FN)
        struct.pack_into("<2I", kc, m.off(site), bl, m.AMFI_SUPPL_POLICY_NEXT)
        cls.base = bytes(kc)

    def test_writes_and_decodes_instructions(self) -> None:
        kc = bytearray(self.base)
        m.one_time_patches(kc, HALT_VA, b"\x00" * m.HW_CRYPT_SIZE)
        got = struct.unpack_from("<5I", kc, m.off(WL_VA))
        self.assertEqual(got, (WL_ORIG[0], *WL_NEW))
        w0, w1, w2, w3 = got[1:]
        self.assertEqual((w0 >> 22, (w0 >> 10) & 0xFFF, (w0 >> 5) & 0x1F, w0 & 0x1F), (0xE5, 0xB6, 20, 10))
        self.assertEqual((w1 & 0xFFE0FC00, (w1 >> 16) & 0x1F, (w1 >> 5) & 0x1F, w1 & 0x1F),
                         (0x2A000000, 10, 8, 8))
        self.assertEqual((w2 >> 24, w2 & 0x1F, w3 >> 26), (0x35, 8, 0x05))
        imm19 = ((w2 >> 5) & 0x7FFFF) - ((w2 >> 23 & 1) << 19)
        imm26 = (w3 & 0x3FFFFFF) - ((w3 >> 25 & 1) << 26)
        self.assertEqual((WL_VA + 12 + imm19 * 4, WL_VA + 16 + imm26 * 4),
                         (0xFFFFFE000A49EF50, 0xFFFFFE000A49F0A4))

    def test_refuses_wrong_original_word(self) -> None:
        for i in range(5):
            kc = bytearray(self.base)
            m.wr32(kc, WL_VA + i * 4, m.NOP_INSN)
            before = struct.unpack_from("<5I", kc, m.off(WL_VA))
            with self.subTest(word=i), self.assertRaises(RuntimeError):
                m.one_time_patches(kc, HALT_VA, b"\x00" * m.HW_CRYPT_SIZE)
            self.assertEqual(struct.unpack_from("<5I", kc, m.off(WL_VA)), before)


if __name__ == "__main__":
    unittest.main()
