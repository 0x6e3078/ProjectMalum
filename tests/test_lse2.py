"""Unaligned atomics inside 16 bytes (core/kernel/lse2_emulate.h, lse2_ops.S) and how they get into the kernel."""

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
XLATE = source_tree.XLATE

import inject_el1_shim as inj  # noqa: E402

CC = "aarch64-linux-gnu-gcc"
QEMU = "qemu-system-aarch64"
CFLAGS = ["-ffreestanding", "-nostdlib", "-static", "-no-pie", "-O2", "-Wall", "-Wextra", "-Werror",
          "-mcpu=cortex-a76", "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-stack-protector",
          "-Wno-unused-function", "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments", "-Wl,-Ttext=0x40080000",
          "-DMALUM_LSE2_TEST"]
SYMS = {"malum_lse2_align_fault": inj.SHIM_VA + 0x5000, "malum_lse2_kernel_fault": inj.SHIM_VA + 0x5980,
        "malum_lse2_start": inj.SHIM_VA + 0x5920, "malum_lse2_end": inj.SHIM_VA + 0x5980}
MOVED = {name: va + 0x40 for name, va in SYMS.items()}


@unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
class TestEmulation(unittest.TestCase):
    def test_on_a_cortex_a76(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "lse2.elf"
            subprocess.run([CC, *CFLAGS, *XLATE.includes, str(TESTS / "lse2_qemu.c"), str(XLATE / "fcma_fp.S"),
                            str(XLATE / "lse2_ops.S"), "-o", str(elf)], check=True)
            res = subprocess.run(
                [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a76", "-smp", "4", "-m", "256", "-display", "none",
                 "-serial", "stdio", "-monitor", "none", "-no-reboot", "-kernel", str(elf)],
                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=600)
        self.assertIn("lse2: PASS", res.stdout, res.stdout + res.stderr)


class TestPatch(unittest.TestCase):
    def setUp(self) -> None:
        self.kc = bytearray(inj.off(0xFFFFFE000A0B0000))
        for va, words in inj.LSE2_CONTEXT:
            struct.pack_into(f"<{len(words)}I", self.kc, inj.off(va), *words)
        inj.wr32(self.kc, inj.LSE2_CALL_VA, inj.enc_bl(inj.LSE2_CALL_VA, inj.LSE2_ALIGN_FAULT_VA))
        inj.wr32(self.kc, inj.LSE2_KFAULT_VA, inj.LSE2_KFAULT_ORIG)
        w = inj.LSE2_COPYOUT_VA
        self.entries(inj.lse2_entries(((w, w + 4), (w + 0x20, w + 0x24))))

    def entries(self, values: tuple[int, ...] | None = None) -> tuple[int, ...]:
        if values:
            struct.pack_into("<6q", self.kc, inj.off(inj.LSE2_ENTRIES_VA), *values)
        return struct.unpack_from("<6q", self.kc, inj.off(inj.LSE2_ENTRIES_VA))

    def refused(self, again: bool) -> None:
        before = bytes(self.kc)
        with self.assertRaises(RuntimeError):
            inj.ensure_lse2(self.kc, SYMS, allow_already_patched=again)
        self.assertEqual(self.kc, before)

    def check_patched(self, syms: dict[str, int]) -> None:
        for site, name in ((inj.LSE2_CALL_VA, "malum_lse2_align_fault"),
                           (inj.LSE2_KFAULT_VA, "malum_lse2_kernel_fault")):
            self.assertEqual(inj.branch_target(site, inj.rd32(self.kc, site)), syms[name])
        w, table = inj.LSE2_COPYOUT_VA, inj.LSE2_TABLE_VA
        self.assertEqual([table + v for v in self.entries()],
                         [w, w + 0x24, inj.LSE2_RECOVERY_VA, syms["malum_lse2_start"], syms["malum_lse2_end"],
                          inj.LSE2_RECOVERY_VA])

    def test_patches_only_its_places(self) -> None:
        before = bytes(self.kc)
        self.assertTrue(inj.ensure_lse2(self.kc, SYMS))
        self.check_patched(SYMS)
        places = [(inj.LSE2_CALL_VA, 4), (inj.LSE2_KFAULT_VA, 4), (inj.LSE2_ENTRIES_VA, 48)]
        for va, size in places:
            self.kc[inj.off(va):inj.off(va) + size] = before[inj.off(va):inj.off(va) + size]
        self.assertEqual(self.kc, before)

    def test_again(self) -> None:
        inj.ensure_lse2(self.kc, SYMS)
        self.refused(False)
        once = bytes(self.kc)
        self.assertFalse(inj.ensure_lse2(self.kc, SYMS, allow_already_patched=True))
        self.assertEqual(self.kc, once)
        self.assertFalse(inj.ensure_lse2(self.kc, MOVED, allow_already_patched=True))
        self.check_patched(MOVED)

    def test_other_code_is_left_alone(self) -> None:
        words = [va + 4 * i for va, code in inj.LSE2_CONTEXT for i in range(len(code))]
        for patched in (False, True):
            if patched:
                inj.ensure_lse2(self.kc, SYMS)
            for va in [*words, inj.LSE2_CALL_VA, inj.LSE2_KFAULT_VA]:
                was = inj.rd32(self.kc, va)
                inj.wr32(self.kc, va, 0xD503201F)
                with self.subTest(va=hex(va), patched=patched):
                    self.refused(patched)
                inj.wr32(self.kc, va, was)
            was = self.entries()
            for i in range(6):
                self.entries((*was[:i], was[i] + 4096 * 64, *was[i + 1:]))
                with self.subTest(entry=i, patched=patched):
                    self.refused(patched)
            self.entries(was)


if __name__ == "__main__":
    unittest.main()
