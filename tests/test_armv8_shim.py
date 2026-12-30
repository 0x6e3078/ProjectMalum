# SPDX-License-Identifier: MIT
"""Build the shared shim for a baseline Armv8-A target and exercise its exclusive operations."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

KERNEL = source_tree.ROOT / "core/kernel"
FLAGS = ["-march=armv8-a", "-mno-outline-atomics", "-ffreestanding", "-mgeneral-regs-only", "-ffixed-x18",
         "-fno-stack-protector", "-fno-pic", "-O2", "-Wall", "-Wextra", "-Werror",
         "-DMALUM_NO_LSE", "-DMALUM_NO_PAN", "-DMALUM_NO_FP16"]


@unittest.skipUnless(shutil.which("clang"), "needs clang")
class TestBaselineShim(unittest.TestCase):
    def test_compile(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("malum_el1_shim.c", "lse2_ops.S", "fcma_fp.S"):
                subprocess.run(["clang", "--target=aarch64-none-elf", *FLAGS, "-c", str(KERNEL / name),
                                "-o", str(Path(td) / (name + ".o"))], check=True)

    @unittest.skipUnless(shutil.which("ld.lld") and shutil.which("qemu-system-aarch64"), "needs ld.lld and QEMU")
    def test_on_cortex_a53(self):
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "shim.elf"
            subprocess.run(["clang", "--target=aarch64-none-elf", *FLAGS, "-DMALUM_LSE2_TEST",
                            "-ffunction-sections", "-nostdlib", "-fuse-ld=lld", "-Wl,--gc-sections,-Ttext=0x40080000",
                            "-I", str(KERNEL), str(Path(__file__).with_name("armv8_shim_qemu.c")),
                            str(KERNEL / "lse2_ops.S"), str(KERNEL / "fcma_fp.S"), "-o", str(elf)], check=True)
            result = subprocess.run(["qemu-system-aarch64", "-M", "virt", "-cpu", "cortex-a53", "-nographic",
                                     "-serial", "none", "-monitor", "none", "-semihosting-config", "enable=on",
                                     "-kernel", str(elf)], stdin=subprocess.DEVNULL, timeout=15)
            self.assertEqual(result.returncode, 0, "failure line in armv8_shim_qemu.c")
