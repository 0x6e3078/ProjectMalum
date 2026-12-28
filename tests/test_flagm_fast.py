#!/usr/bin/env python3
"""FEAT_FlagM fast path in the EL0 vector (core/kernel/flagm_fast.S) and how inject_el1_shim.py installs it.

The bare-metal test boots tests/flagm_fast_qemu.{S,c} on qemu-system-aarch64 -cpu cortex-a76 (no FEAT_FlagM,
like the Pi): every FlagM encoding through the fast path and through the XNU stand-in, register
preservation, and each condition that must send a trap on to XNU."""
from __future__ import annotations

import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

TESTS = Path(__file__).resolve().parent
REPO = TESTS.parent
XLATE = source_tree.XLATE

import inject_el1_shim as m  # noqa: E402

HAVE_BINUTILS = bool(shutil.which("aarch64-linux-gnu-as") and shutil.which("aarch64-linux-gnu-ld"))
LINK_LD = """
ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
"""


def _define(text: str, name: str) -> int:
    found = re.search(rf"^#define {name} (0x[0-9a-fA-F]+|\d+)", text, re.M)
    if not found:
        raise AssertionError(f"#define {name} not found")
    return int(found.group(1), 0)


def _equ(text: str, name: str) -> int:
    found = re.search(rf"^\.equ {name}, (0x[0-9a-fA-F]+|\d+)$", text, re.M)
    if not found:
        raise AssertionError(f".equ {name} not found")
    return int(found.group(1), 0)


def image() -> bytearray:
    kc = bytearray(m.off(m.XNU_EL0_SYNC_STUB_VA) + 0x100)
    struct.pack_into("<I", kc, m.off(m.EL0_SYNC_VECTOR_VA), m.enc_b(m.EL0_SYNC_VECTOR_VA, m.XNU_EL0_SYNC_STUB_VA))
    struct.pack_into("<I", kc, m.off(m.XNU_EL0_SYNC_STUB_VA), m.XNU_EL0_SYNC_STUB_HEAD)
    kc[m.off(m.FLAGM_FAST_VA):m.off(m.FLAGM_FAST_VA) + 16] = b"\xa5" * 16
    return kc


class TestLayout(unittest.TestCase):
    def test_slot_sits_below_the_cache_slot(self) -> None:
        self.assertEqual(m.FLAGM_FAST_VA + m.FLAGM_FAST_SLOT, m.CACHE_VA)
        self.assertEqual(m.FLAGM_FAST_VA % 64, 0)
        # The original vector is one branch to XNU's stub.
        self.assertEqual(m.enc_b(m.EL0_SYNC_VECTOR_VA, m.XNU_EL0_SYNC_STUB_VA), 0x140015B7)

    def test_abi_agrees_with_the_shim_and_the_kext(self) -> None:
        asm = (XLATE / "flagm_fast.S").read_text()
        shim = (XLATE / "malum_el1_shim.c").read_text()
        header = (REPO / "core/kext/trap_census.hpp").read_text()
        self.assertEqual(m.FLAGM_DEFSYMS["flagm_trap_abi"], _define(shim, "TRAP_ABI_VA"))
        for sym in ("ptov_table", "real_phys_size", "gphys_base", "gvirt_base"):
            self.assertEqual(m.FLAGM_DEFSYMS[f"flagm_{sym}"], m.CACHE_DEFSYMS[f"a76_{sym}"])
        self.assertIn(f".quad   {_define(shim, 'TRAP_ABI_MAGIC'):#x}", asm)
        self.assertEqual(1 << _equ(asm, "ABI_FLAG_FLAGM_FAST_BIT"), _define(shim, "TRAP_ABI_FLAG_FLAGM_FAST"))
        self.assertEqual(1 << _equ(asm, "ABI_FLAG_FLAGM_NOP_BIT"), _define(shim, "TRAP_ABI_FLAG_FLAGM_NOP"))
        slots = _define(shim, "TRAP_ABI_FLAGM_KEPT_SLOTS")
        self.assertEqual(_equ(asm, "KEPT_SLOT_MASK"), slots - 1)
        self.assertEqual(int(re.search(r"kFlagmKeptSlots = (\d+)u", header).group(1)), slots)
        self.assertEqual(int(re.search(r"kFlagFlagmFast = (\d+)ULL", header).group(1)),
                         _define(shim, "TRAP_ABI_FLAG_FLAGM_FAST"))
        self.assertEqual(int(re.search(r"kFlagFlagmNop = (\d+)ULL", header).group(1)),
                         _define(shim, "TRAP_ABI_FLAG_FLAGM_NOP"))
        self.assertEqual(_equ(asm, "THREAD_TRANSLATED_OFF"), _define(shim, "VMA2_THREAD_TRANSLATED_OFF"))
        self.assertEqual(_equ(asm, "THREAD_BOUND_PROCESSOR_OFF"), _define(shim, "VMA2_THREAD_BOUND_PROCESSOR_OFF"))
        # Abi words: magic, record, flags, flagm_kept (the shim reads abi[3]).
        self.assertEqual([_equ(asm, f"ABI_{n}_OFF") for n in ("MAGIC", "RECORD", "FLAGS", "KEPT", "FRINT")],
                         [0, 8, 16, 24, 8 * _define(shim, "TRAP_ABI_FRINT")])
        self.assertRegex(re.search(r"struct Abi \{(.*?)\n\};", header, re.S).group(1),
                         r"uint64_t flags;[^\n]*\n\s*uint64_t \*flagm_kept;")
        self.assertIn("(volatile uint64_t *)abi[3]", shim)
        # The kept-table hash is the same on both sides.
        self.assertIn("((pa >> 2) ^ (pa >> 16)) & (TRAP_ABI_FLAGM_KEPT_SLOTS - 1u)", shim)
        self.assertRegex(asm, r"lsr\s+x5, x3, #2\n\s+eor\s+x5, x5, x3, lsr #16\n\s+and\s+x5, x5, #KEPT_SLOT_MASK")
        # The FP class masks are fp_fast_regs' (el0_translate.h), and so is the Wd result kind.
        el0 = (XLATE / "el0_translate.h").read_text()
        for mask, match in (("0xfffffc00", "0x1e7e0000"), ("0xffbe7c00", "0x1e284000"), ("0x9fbfec00", "0x0e21e800")):
            self.assertIn(f"(w & {mask}u) == {match}u", el0)
            self.assertTrue(f"{mask}, {match}" in asm or (f"#{mask}" in asm and f"#{match}" in asm), mask)
        nep = (XLATE / "nep_emulate.h").read_text()
        self.assertIn(f".word   0xdffffc00, {_define(nep, 'NEP_ESTIMATE_4S'):#010x}, {_define(nep, 'NEP_ESTIMATE_S'):#010x}", asm)
        self.assertEqual(_equ(asm, "FP_FAST_WREG"), int(re.search(r"#define FP_FAST_WREG (\d+)u", el0).group(1)))


class TestInstall(unittest.TestCase):
    def fake(self, shift: int = 0) -> tuple[bytes, dict[str, int]]:
        return struct.pack("<I", 0xD503201F) * 64, {"flagm_fast_entry": m.FLAGM_FAST_VA + shift}

    def test_fresh_install(self) -> None:
        kc = image()
        code, syms = self.fake()
        self.assertTrue(m.ensure_flagm_fast(kc, code, syms))
        self.assertEqual(m.rd32(kc, m.EL0_SYNC_VECTOR_VA), m.enc_b(m.EL0_SYNC_VECTOR_VA, m.FLAGM_FAST_VA))
        slot = kc[m.off(m.FLAGM_FAST_VA):m.off(m.FLAGM_FAST_VA) + m.FLAGM_FAST_SLOT]
        self.assertEqual(bytes(slot[:len(code)]), code)
        self.assertEqual(set(struct.unpack(f"<{(m.FLAGM_FAST_SLOT - len(code)) // 4}I", slot[len(code):])),
                         {m.NOP_INSN})

    def test_reinject(self) -> None:
        kc = image()
        m.ensure_flagm_fast(kc, *self.fake())
        with self.assertRaises(RuntimeError):
            m.ensure_flagm_fast(kc, *self.fake())
        self.assertFalse(m.ensure_flagm_fast(kc, *self.fake(0x40), allow_already_patched=True))
        self.assertEqual(m.rd32(kc, m.EL0_SYNC_VECTOR_VA), m.enc_b(m.EL0_SYNC_VECTOR_VA, m.FLAGM_FAST_VA + 0x40))

    def test_refuses_unknown_kernels(self) -> None:
        kc = image()
        m.wr32(kc, m.EL0_SYNC_VECTOR_VA, 0xD503201F)
        with self.assertRaises(RuntimeError):
            m.ensure_flagm_fast(kc, *self.fake(), allow_already_patched=True)
        kc = image()
        m.wr32(kc, m.XNU_EL0_SYNC_STUB_VA, 0xD503201F)
        with self.assertRaises(RuntimeError):
            m.ensure_flagm_fast(kc, *self.fake())
        kc = image()  # a branch elsewhere (not into the slot) is not ours either
        m.wr32(kc, m.EL0_SYNC_VECTOR_VA, m.enc_b(m.EL0_SYNC_VECTOR_VA, m.CACHE_VA))
        with self.assertRaises(RuntimeError):
            m.ensure_flagm_fast(kc, *self.fake(), allow_already_patched=True)

    @unittest.skipUnless(HAVE_BINUTILS and shutil.which("aarch64-linux-gnu-gcc"), "aarch64 gcc/binutils not installed")
    def test_links_inside_the_slot(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            _, shim_syms = m.compile_shim(Path(td))
            code, syms = m.link_flagm_fast(Path(td), shim_syms)
            dis = subprocess.run(
                ["aarch64-linux-gnu-objdump", "-d", str(Path(td) / "flagm_fast.elf")],
                capture_output=True, text=True, check=True,
            ).stdout
            with self.assertRaises(RuntimeError):
                m.link_flagm_fast(Path(td), {})
        self.assertLessEqual(len(code), m.FLAGM_FAST_SLOT)
        self.assertEqual(syms["flagm_fast_entry"], m.FLAGM_FAST_VA)
        words = struct.unpack(f"<{len(code) // 4}I", code)
        self.assertEqual(words[0], 0xA9BC07E0)  # stp x0, x1, [sp, #-64]!: SP_EL1 is restored before XNU's stub
        targets = {m.branch_target(m.FLAGM_FAST_VA + 4 * i, w) for i, w in enumerate(words)} - {None}
        outside = {t for t in targets if not m.FLAGM_FAST_VA <= t < m.FLAGM_FAST_VA + len(code)}
        self.assertEqual(outside, {m.XNU_EL0_SYNC_STUB_VA, shim_syms["flagm_fp_regs"]})
        self.assertIn(0xD69F03E0, words)  # eret
        # Live FP state: only the Vn store and Vd load tables (one q register each) and FPSR/FPCR reads plus
        # the FPSR update, all after reading CPACR_EL1, which is never written.
        insns = [ln.split("\t", 2)[2].split("//")[0].strip() for ln in dis.splitlines()
                 if re.match(r"\s*[0-9a-f]+:\t[0-9a-f]{8} \t", ln)]
        fp = [i for i in insns if re.search(r"\b[qvdsbh]\d{1,2}\b", i)]
        self.assertEqual(sorted({re.sub(r"q\d+", "qN", i) for i in fp}), ["ldr\tqN, [x7]", "str\tqN, [x7]"])
        self.assertEqual(len(fp), 64)
        self.assertEqual({i for i in insns if "cpacr_el1" in i}, {"mrs\tx0, cpacr_el1"})
        self.assertLess(insns.index("mrs\tx0, cpacr_el1"), min(insns.index(i) for i in fp))
        self.assertEqual([i for i in insns if re.search(r"\bmsr\t(fpcr|cpacr_el1)", i)], [])


@unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-system-aarch64"),
                     "needs aarch64-linux-gnu-gcc and qemu-system-aarch64")
class TestFastPathOnCortexA76(unittest.TestCase):
    def test_bare_metal(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            ld, elf = Path(td) / "link.ld", Path(td) / "flagm_fast_qemu.elf"
            ld.write_text(LINK_LD)
            subprocess.run(
                ["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-static", "-O2", "-Wall", "-Wextra",
                 "-Werror", "-mgeneral-regs-only", "-ffixed-x18", "-mstrict-align", "-fno-pic", "-no-pie", "-fno-stack-protector",
                 "-march=armv8.2-a", *XLATE.includes, "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments",
                 f"-Wl,-T,{ld}", str(TESTS / "flagm_fast_qemu.S"), str(TESTS / "flagm_fast_qemu.c"),
                 str(XLATE / "flagm_fast.S"), "-o", str(elf)],
                check=True,
            )
            out = subprocess.run(
                # Memory up to 0x280002000, for code at the borders of the shared cache. Only what is touched is taken.
                ["qemu-system-aarch64", "-M", "virt,memory-backend=ram", "-cpu", "cortex-a76", "-m", "9218M",
                 "-object", "memory-backend-ram,id=ram,size=9218M,reserve=off", "-nographic",
                 "-no-reboot", "-kernel", str(elf)],
                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120,
            )
        self.assertIn("flagm_fast: PASS", out.stdout, out.stdout + out.stderr)
        self.assertRegex(out.stdout, r"\b(\d{4,}) cases, 0 failures")


if __name__ == "__main__":
    unittest.main()
