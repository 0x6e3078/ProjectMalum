"""EL2's interrupt modes (boards/raspberry-pi-5/boot/malum_el2.c) on QEMU: native delivery, malum_native_irq=0, and the automatic
fallback when a pending interrupt does not reach the core.

QEMU's GIC always raises nIRQ, so the broken-delivery case builds EL2 with ISR_EL1 reads that return 0: the state
the Pi was in while the vma2 IOSurface mapper silenced nIRQ, as far as EL2 can see. EL1's WFI then only ends
through the relay's virtual interrupt."""

import re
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

LINK_LD = """
ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text.boot) *malum_el2*.o(.text* .rodata*) }
  .data : { *malum_el2*.o(.data*) }
  .bss (NOLOAD) : ALIGN(16) { __bss_start = .; *malum_el2*.o(.bss* COMMON) . = ALIGN(16); __bss_end = .; }
  . = 0x44000000;
  .payload : { *(.payload) *(.text* .rodata* .data*) }
  .payload_bss : { *(.bss*) *(.payload_bss) }
  . = 0x46d1e000;
  .abi : { *(.abi) }
  . = 0x4828006c;
  .cmdline : { *(.cmdline) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
"""
CFLAGS = ["-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror", "-mcpu=cortex-a76",
          "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-stack-protector"]


@unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
class TestEl2Interrupts(unittest.TestCase):
    def boot(self, cmdline: str, native: int, deaf: bool = False) -> str:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            (tmp / "link.ld").write_text(LINK_LD)
            source = (XLATE / "malum_el2.c").read_text()
            if deaf:
                source, n = re.subn(r'__asm__ volatile\("mrs %0, isr_el1" : "=r"\(v\)\);', "", source)
                self.assertEqual(n, 1)
            (tmp / "malum_el2_c.c").write_text(source)
            el2 = ["-DTARGET_PI5", "-DMALUM_UART_BASE=0x09000000ULL", "-DGICD_BASE=0x08000000ULL", "-DPANIC_NOTE_PA=0x400f0000ULL",
                   "-DGICC_BASE=0x08010000ULL", "-DMALUM_PSCI_AFF_SHIFT=0", "-DKERNEL_ENTRY_PA=0x44000000ULL"]
            payload = [f'-DCMDLINE="{cmdline}"', f"-DEXPECT_NATIVE={native}", f"-DDEAF={int(deaf)}"]
            jobs = [(tmp / "malum_el2_c.c", el2), (XLATE / "malum_el2.S", el2), (TESTS / "el2_irq_qemu.c", payload)]
            objects = []
            for i, (src, defines) in enumerate(jobs):
                objects.append(str(tmp / (f"malum_el2_{i}.o" if i < 2 else "payload.o")))
                subprocess.run([CC, *CFLAGS, *defines, *XLATE.includes, "-c", str(src), "-o", objects[-1]], check=True)
            elf = tmp / "el2_irq.elf"
            subprocess.run([CC, "-nostdlib", "-static", "-no-pie", "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments",
                            f"-Wl,-T,{tmp / 'link.ld'}", *objects, "-o", str(elf)], check=True)
            res = subprocess.run(
                [QEMU, "-M", "virt,gic-version=2,virtualization=on", "-cpu", "cortex-a76,cntfrq=24000000", "-smp", "4",
                 "-m", "512", "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot", "-kernel",
                 str(elf)], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
        self.assertIn("el2_irq: PASS", res.stdout, res.stdout + res.stderr)
        return res.stdout

    def test_native(self) -> None:
        out = self.boot("serial=3 malum_native_irq=1 -v", 1)
        self.assertIn("[EL2 IRQ] cpu=0 ppi=1 sgi=1 spi=1 -> native", out)
        for cpu in (1, 2, 3):
            self.assertIn(f"[EL2 IRQ] cpu={cpu} ppi=1 sgi=1 spi=- -> native", out)

    def test_native_is_the_default(self) -> None:
        self.assertEqual(self.boot("xmalum_native_irq=0 malum_native_irq=00", 1).count("-> native"), 4)

    def test_forced_relay(self) -> None:
        self.assertEqual(self.boot("-v malum_native_irq=0", 0).count("malum_native_irq=0 -> relay"), 4)

    def test_falls_back_when_the_core_sees_no_interrupt(self) -> None:
        out = self.boot("malum_native_irq=1", 0, deaf=True)
        self.assertIn("[EL2 IRQ] cpu=0 ppi=0 sgi=0 spi=0 -> relay", out)
        self.assertEqual(out.count("-> relay"), 4)


if __name__ == "__main__":
    unittest.main()
