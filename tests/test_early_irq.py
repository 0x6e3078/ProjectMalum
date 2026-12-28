"""An interrupt that arrives after IOKit creates its interrupt controller and before AppleARMGIC registers with it
must not be dispatched: PassthruInterruptController::externalInterrupt would call a null handler."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
XLATE = source_tree.XLATE
CC = "aarch64-linux-gnu-gcc"
QEMU = "qemu-system-aarch64"
CFLAGS = ["-ffreestanding", "-nostdlib", "-static", "-no-pie", "-O2", "-Wall", "-Wextra", "-Werror",
          "-mcpu=cortex-a76", "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-stack-protector",
          "-Wno-unused-function", "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments", "-Wl,-Ttext=0x40080000"]


@unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
class TestEarlyIrq(unittest.TestCase):
    def test_hook_before_and_after_the_gic_driver(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "early_irq.elf"
            subprocess.run([CC, *CFLAGS, *XLATE.includes, str(TESTS / "early_irq_qemu.c"), str(XLATE / "fcma_fp.S"),
                            "-DMALUM_LSE2_TEST", str(XLATE / "lse2_ops.S"),
                            "-o", str(elf)], check=True)
            res = subprocess.run(
                [QEMU, "-M", "virt,gic-version=2", "-cpu", "cortex-a76", "-m", "256", "-display", "none", "-serial",
                 "stdio", "-monitor", "none", "-no-reboot", "-kernel", str(elf)],
                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
        self.assertIn("early_irq: PASS", res.stdout, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
