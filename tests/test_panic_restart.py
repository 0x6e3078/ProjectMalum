"""What happens after a kernel panic: XNU has to ask for the restart (the packed debug flags), and the EL2 stub waits
before it passes that on (boards/raspberry-pi-5/boot/panic_restart.h)."""

import re
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import source_tree

REPO, XLATE = source_tree.ROOT, source_tree.XLATE
BOOT = REPO / source_tree.PI / "boot"
CC, QEMU = "aarch64-linux-gnu-gcc", "qemu-system-aarch64"
DB_PRT, DB_NMI, DB_KPRT = 0x2, 0x4, 0x8  # XNU, osfmk/kern/debug.h

HOST_TEST = r"""
#undef NDEBUG
#include <assert.h>
#include <string.h>
#include "panic_restart.h"
int main(void) {
    uint32_t note[4];
    for (int fill = 0; fill < 256; ++fill) { /* what RAM holds after power-on */
        memset(note, fill, sizeof note);
        assert(panic_note_read(note) == 0u);
    }
    assert(panic_note_add(note, 30u) == 20u && panic_note_read(note) == 1u && note[3] == 0xffffffffu);
    assert(panic_note_add(note, 599u) == 20u && panic_note_read(note) == 2u);
    for (uint32_t n = 3; n < 50; ++n) assert(panic_note_add(note, 0u) == 300u && panic_note_read(note) == n);
    assert(panic_note_add(note, 600u) == 20u && panic_note_read(note) == 1u); /* that start was good */
    panic_note_write(note, 0u);
    assert(panic_note_read(note) == 0u);
    panic_note_write(note, UINT32_MAX);
    assert(panic_note_add(note, 0u) == 300u && panic_note_read(note) == UINT32_MAX); /* no wrap to 0 */
    for (int word = 0; word < 3; ++word)
        for (int bit = 0; bit < 32; ++bit) { /* a note that did not survive */
            panic_note_write(note, 7u);
            note[word] ^= 1u << bit;
            assert(panic_note_read(note) == 0u);
        }
    /* XNU's PSTATE at the HVC: 0x604013c4 in a panic (27.2.1 in QEMU), interrupts on in reboot(2). */
    assert(panic_masked(0x604013c4u) && !panic_masked(0x60401304u));
    assert(panic_masked(1u << 7) && !panic_masked(~(1u << 7))); /* PSTATE.I and no other bit */
    return 0;
}
"""

# EL1 code in place of XNU. Its starts, counted in RAM that a restart keeps: 4 panics, a restart, a panic, power-off.
PAYLOAD = """
.section .payload, "ax"
    ldr     x9, =0x45000000
    ldr     w10, [x9]
    ldr     w11, [x9, #4]
    ldr     w12, =0x51424344
    cmp     w11, w12
    csel    w10, w10, wzr, eq
    add     w10, w10, #1
    stp     w10, w12, [x9]
    dsb     sy
    movz    x0, #0x0009
    movk    x0, #0x8400, lsl #16
    msr     daifset, #0xf
    cmp     w10, #7
    b.eq    2f
    cmp     w10, #2
    b.ne    3f
    ldr     x9, =0x46000024
    ldr     w11, [x9]
    ldr     w12, =0x5a0f0000
    cmp     w11, w12
    b.ne    2f                      /* not fed: power-off, the test fails */
3:  cmp     w10, #5
    b.ne    1f
    msr     daifclr, #0xf
1:  hvc     #0
    b       .
2:  sub     x0, x0, #1
    b       1b
"""


def debug_flags(text: str) -> list[int]:
    return [int(v, 16) for v in re.findall(r"\bdebug=(0x[0-9a-f]+)", text)]


class TestDebugFlags(unittest.TestCase):
    def test_xnu_restarts_and_still_prints(self) -> None:
        for name in ("malum_pack.py", "boot_vma2_qemu.py", "boot_vma2_pcie.py"):
            flags = debug_flags((BOOT / name).read_text())
            self.assertEqual(len(flags), 1, name)
            self.assertFalse(flags[0] & DB_NMI, f"{name}: XNU would stay in a panic")
            self.assertEqual(flags[0] & (DB_PRT | DB_KPRT), DB_PRT | DB_KPRT, f"{name}: no report without serial=3")


class TestNote(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "needs cc")
    def test_waits(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "t.c").write_text(HOST_TEST)
            subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", f"-I{BOOT}", f"{td}/t.c", "-o", f"{td}/t"],
                           check=True)
            subprocess.run([f"{td}/t"], check=True)

    def test_note_is_in_ram_nobody_else_uses(self) -> None:
        address = int(re.search(r"PANIC_NOTE_PA (0x[0-9a-f]+)ULL", (BOOT / "panic_restart.h").read_text())[1], 16)
        pack = (BOOT / "malum_pack.py").read_text()
        said = {n: int(v, 16) for n, v in re.findall(r"^(\w+)\s*= (0x[0-9a-fA-F]+)", pack, re.M)}
        self.assertEqual(said["PANIC_NOTE_PA"], address)  # what the packer keeps the ramdisk away from
        self.assertGreater(address, 0x06800000)  # the image, the mailbox and the GPU's page table (v3d71_hw.cpp)
        self.assertGreaterEqual(address, said["INITRD_STAGE_PA"] + 358 * 2**20)
        self.assertLess(address + 12, 0x2EFEC400)  # the firmware's device tree, then the screen's buffer
        self.assertLess(address, said["PHYS_BASE"])


@unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
class TestStub(unittest.TestCase):
    def test_panics_in_a_row(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            for path in BOOT.glob("*.h"):  # QEMU has no power manager: its registers become RAM
                (tmp / path.name).write_text(path.read_text().replace("0x107d2000", "0x460000"))
            header = (BOOT / "panic_restart.h").read_text()
            for name, seconds in (("PANIC_WAIT_S", 1), ("PANIC_LONG_WAIT_S", 2)):
                header, n = re.subn(rf"#define {name} \d+u", f"#define {name} {seconds}u", header)
                self.assertEqual(n, 1)
            (tmp / "panic_restart.h").write_text(header)
            (tmp / "malum_el2_c.c").write_text((BOOT / "malum_el2.c").read_text())
            (tmp / "payload.S").write_text(PAYLOAD)
            (tmp / "link.ld").write_text("""ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text.boot) *(.text* .rodata*) }
  .data : { *(.data*) }
  .bss (NOLOAD) : ALIGN(16) { __bss_start = .; *(.bss* COMMON) . = ALIGN(16); __bss_end = .; }
  . = 0x44000000;
  .payload : { *(.payload) }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
""")
            subprocess.run(
                [CC, "-ffreestanding", "-nostdlib", "-static", "-no-pie", "-Os", "-Wall", "-Wextra", "-Werror",
                 "-mcpu=cortex-a76", "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-stack-protector",
                 "-DTARGET_PI5", "-DMALUM_UART_BASE=0x09000000ULL", "-DGICD_BASE=0x08000000ULL",
                 "-DPANIC_NOTE_PA=0x400f0000ULL",
                 "-DGICC_BASE=0x08010000ULL", "-DMALUM_PSCI_AFF_SHIFT=0", "-DKERNEL_ENTRY_PA=0x44000000ULL",
                 f"-I{tmp}", *XLATE.includes, "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments", f"-Wl,-T,{tmp}/link.ld",
                 f"{tmp}/malum_el2_c.c", str(BOOT / "malum_el2.S"), f"{tmp}/payload.S", "-o", f"{tmp}/stub.elf"], check=True)
            begin = time.monotonic()
            out = subprocess.run(
                [QEMU, "-M", "virt,gic-version=2,virtualization=on", "-cpu", "cortex-a76,cntfrq=24000000", "-smp", "4", "-m", "512",
                 "-display", "none", "-serial", "stdio", "-monitor", "none", "-kernel", f"{tmp}/stub.elf"],
                stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120).stdout
        said = [(int(n, 16), wait) for n, wait in re.findall(r"kernel panic, in a row: (0x\w+)\. Restart in (.*)", out)]
        short, long = "20 seconds", "5 minutes"
        self.assertEqual(said, [(1, short), (2, short), (3, long), (4, long), (1, short)], out)
        # Every start says how the last one ended; the ones after power-on and after a normal restart have nothing to say.
        starts = re.findall(r"Online!.*?(?=Online!|\Z)", out, re.S)
        ended = [re.search(r"The last start ended in a kernel panic, in a row: (0x\w+)", s) for s in starts]
        self.assertEqual([m and int(m[1], 16) for m in ended], [None, 1, 2, 3, 4, None, 1], out)
        # QEMU counts 41 ns instead of 41.67, so its seconds are 1.6 % short.
        self.assertGreaterEqual(time.monotonic() - begin, 0.97 * (1 + 1 + 2 + 2 + 1))
        self.assertEqual(out.count("PSCI SYSTEM_RESET"), 6)
        self.assertEqual(out.count("PSCI SYSTEM_OFF"), 1)
        self.assertNotIn("PSCI rc=", out)


if __name__ == "__main__":
    unittest.main()
