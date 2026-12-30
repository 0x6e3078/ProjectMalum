#!/usr/bin/env python3
"""Deterministic unit tests for core/kernel/malum_xlate.py."""
from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import malum_xlate  # noqa: E402


class TestTranslateInsn(unittest.TestCase):
    def test_without_rcpc(self) -> None:
        # LDAPRB, LDAPRH, LDAPR W/X including SP, ZR, and an aliased destination.
        for src, dst in ((0x38BFC020, 0x08DFFC20), (0x78BFC062, 0x48DFFC62),
                         (0xB8BFC0A4, 0x88DFFCA4), (0xF8BFC3FF, 0xC8DFFFFF), (0xF8BFC0C6, 0xC8DFFCC6)):
            self.assertEqual(malum_xlate.translate_insn(src), (src, None))
            self.assertEqual(malum_xlate.translate_insn(src, no_rcpc=True), (dst, "rcpc"))
        # Different Rs, opcode, and existing LDAR must all stay untouched.
        for word in (0xF8BEC020, 0xF8BFC420, 0xC8DFFC20):
            self.assertEqual(malum_xlate.translate_insn(word, no_rcpc=True), (word, None))
        buf = bytearray(struct.pack("<3I", *([0x38BFC020] * 3)))
        counts = malum_xlate.translate_buffer(buf, 4, 4, False, no_rcpc=True)
        self.assertEqual(counts["rcpc"], 1)
        self.assertEqual(struct.unpack("<3I", buf), (0x38BFC020, 0x08DFFC20, 0x38BFC020))

    def test_ret_pac_variants(self) -> None:
        self.assertEqual(malum_xlate.translate_insn(0xD65F0BFF), (0xD65F03C0, "ret"))  # RETAA -> RET
        self.assertEqual(malum_xlate.translate_insn(0xD65F0FFF), (0xD65F03C0, "ret"))  # RETAB -> RET
        self.assertEqual(malum_xlate.translate_insn(0xD65F03C0), (0xD65F03C0, None))   # plain RET unchanged

    def test_eret_pac_variants(self) -> None:
        self.assertEqual(malum_xlate.translate_insn(0xD69F0BFF), (0xD69F03E0, "eret"))  # ERETAA -> ERET
        self.assertEqual(malum_xlate.translate_insn(0xD69F0FFF), (0xD69F03E0, "eret"))  # ERETAB -> ERET
        self.assertEqual(malum_xlate.translate_insn(0xD69F03E0), (0xD69F03E0, None))    # plain ERET unchanged

    def test_br_pac_preserves_target_register(self) -> None:
        for rn in (0, 5, 16, 30):
            # BRAAZ Xn, BRABZ Xn, BRAA Xn, X7, BRAB Xn, X19
            for insn in (
                0xD61F081F | (rn << 5),
                0xD61F0C1F | (rn << 5),
                0xD71F0800 | (rn << 5) | 7,
                0xD71F0C00 | (rn << 5) | 19,
            ):
                self.assertEqual(malum_xlate.translate_insn(insn), (0xD61F0000 | (rn << 5), "br"))
            # Plain BR Xn must not be rewritten
            plain_br = 0xD61F0000 | (rn << 5)
            self.assertEqual(malum_xlate.translate_insn(plain_br), (plain_br, None))

    def test_blr_pac_preserves_target_register(self) -> None:
        for rn in (0, 1, 12, 30):
            for insn in (
                0xD63F081F | (rn << 5),
                0xD63F0C1F | (rn << 5),
                0xD73F0800 | (rn << 5) | 2,
                0xD73F0C00 | (rn << 5) | 17,
            ):
                self.assertEqual(malum_xlate.translate_insn(insn), (0xD63F0000 | (rn << 5), "blr"))
            plain_blr = 0xD63F0000 | (rn << 5)
            self.assertEqual(malum_xlate.translate_insn(plain_blr), (plain_blr, None))

    def test_pac_aut_xpac_to_nop(self) -> None:
        # PACIA X0, X1 / AUTIB X16, X17 / PACIZA X8 / XPACI X30 / XPACD X0
        for insn in (0xDAC10020, 0xDAC11630, 0xDAC123E8, 0xDAC143FE, 0xDAC147E0):
            self.assertEqual(malum_xlate.translate_insn(insn), (0xD503201F, "nop"))

    def test_pacga_to_mov_xzr(self) -> None:
        for rd in (0, 3, 29, 30):
            insn = 0x9AC03000 | (2 << 16) | (1 << 5) | rd
            self.assertEqual(malum_xlate.translate_insn(insn), (0xAA1F03E0 | rd, "pacga"))

    def test_sb_tlbi_and_sysreg_rewrites(self) -> None:
        # SB -> ISB
        self.assertEqual(malum_xlate.translate_insn(0xD50330FF), (0xD5033FDF, "sb"))
        # ARMv8.4 TLBI outer-shareable / range -> ARMv8.2 TLBI VMALLE1IS
        self.assertEqual(malum_xlate.translate_insn(0xD508811F), (0xD508831F, "sb"))
        # ARMv8.2 TLBI VMALLE1IS (CRm=3) and TLBI VMALLE1 (CRm=7) remain untouched
        self.assertEqual(malum_xlate.translate_insn(0xD508831F), (0xD508831F, None))
        self.assertEqual(malum_xlate.translate_insn(0xD508871F), (0xD508871F, None))
        # MSR DIT/SSBS/TCO, Xt and MSR DIT/TCO, #imm -> NOP (encodings from llvm-mc)
        for msr in (0xD51B42A0, 0xD51B42C1, 0xD51B42E2, 0xD503415F, 0xD503405F, 0xD503419F):
            self.assertEqual(malum_xlate.translate_insn(msr), (0xD503201F, "sb"))
        # Untouched: MSR SSBS, #1 (native on A76), XAFLAG, AXFLAG, MSR DAIFSet, #2
        for keep in (0xD503413F, 0xD500403F, 0xD500405F, 0xD50342DF):
            self.assertEqual(malum_xlate.translate_insn(keep), (keep, None))
        # MRS Xt, DIT/SSBS/TCO -> MOV Xt, XZR
        for mrs, rd in ((0xD53B42A5, 5), (0xD53B42CA, 10), (0xD53B42EF, 15)):
            self.assertEqual(malum_xlate.translate_insn(mrs), (0xAA1F03E0 | rd, "sb"))

    def test_ordinary_arm64_instructions_untouched(self) -> None:
        ordinary = (
            0xD503201F,  # NOP
            0x91000400,  # ADD X0, X0, #1
            0xD10043FF,  # SUB SP, SP, #16
            0xF9400020,  # LDR X0, [X1]
            0xF9000020,  # STR X0, [X1]
            0x14000004,  # B +16
            0x94000008,  # BL +32
            0xD4000001,  # SVC #0
            0xD538D080,  # MRS X0, TPIDR_EL1
        )
        for insn in ordinary:
            self.assertEqual(malum_xlate.translate_insn(insn), (insn, None))


class TestTranslateBufferAndCli(unittest.TestCase):
    def test_translate_buffer_respects_bounds_and_untouched_margins(self) -> None:
        # 4-byte prefix + 4 translated instructions + 4-byte suffix
        words = [
            0xD65F0BFF,  # prefix (outside text_exec): must stay untouched
            0xD65F0BFF,  # RETAA -> RET
            0xD69F0FFF,  # ERETAB -> ERET
            0xD50330FF,  # SB -> ISB
            0x91000400,  # ADD X0, X0, #1 (unchanged)
            0xD65F0FFF,  # suffix (outside text_exec): must stay untouched
        ]
        buf = bytearray(struct.pack("<6I", *words))
        counts = malum_xlate.translate_buffer(
            buf,
            text_exec_off=4,
            text_exec_sz=16,
            apply_vma2_patches=False,
        )
        out = struct.unpack("<6I", buf)
        self.assertEqual(out[0], 0xD65F0BFF)
        self.assertEqual(out[1], 0xD65F03C0)
        self.assertEqual(out[2], 0xD69F03E0)
        self.assertEqual(out[3], 0xD5033FDF)
        self.assertEqual(out[4], 0x91000400)
        self.assertEqual(out[5], 0xD65F0FFF)
        self.assertEqual(counts["ret"], 1)
        self.assertEqual(counts["eret"], 1)
        self.assertEqual(counts["sb"], 1)

    def test_translate_buffer_rejects_invalid_ranges_without_mutation(self) -> None:
        orig = struct.pack("<2I", 0xD65F0BFF, 0xD65F0FFF)
        for off, sz in ((-4, 4), (0, -4), (2, 4), (0, 6), (4, 8)):
            buf = bytearray(orig)
            with self.assertRaises(ValueError):
                malum_xlate.translate_buffer(buf, text_exec_off=off, text_exec_sz=sz, apply_vma2_patches=False)
            self.assertEqual(bytes(buf), orig)

    def test_cli_end_to_end_atomic_write(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            inp = d / "in.img"
            out = d / "out.img"
            raw = struct.pack("<3I", 0xD65F0BFF, 0xDAC143FE, 0x91000400)
            inp.write_bytes(raw)

            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "core/kernel/malum_xlate.py"),
                    "--in",
                    str(inp),
                    "--out",
                    str(out),
                    "--text-exec-off",
                    "0",
                    "--text-exec-size",
                    str(len(raw)),
                    "--no-vma2-patches",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual(inp.read_bytes(), raw)
            self.assertEqual(
                struct.unpack("<3I", out.read_bytes()),
                (0xD65F03C0, 0xD503201F, 0x91000400),
            )
            self.assertFalse(out.with_suffix(".img.tmp").exists())


if __name__ == "__main__":
    unittest.main()
