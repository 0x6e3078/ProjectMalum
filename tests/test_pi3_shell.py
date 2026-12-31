# SPDX-License-Identifier: MIT
"""The Raspberry Pi 3 SD card files and the Cortex-A53 erratum 843419 workaround."""
from pathlib import Path
import re
import shutil
import subprocess
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

PI3 = Path(__file__).resolve().parents[1] / "boards/experimental/raspberry-pi-3/boot"
sys.path[:0] = [str(PI3), str(PI3.parent)]

import pi3_el1_shim as shim  # noqa: E402
import a53_errata as errata  # noqa: E402
import build_sd_pi3 as sd  # noqa: E402

ADRP_X8 = 0x90000008
LDR_W9_X10 = 0xB9400149   # ldr w9, [x10]
LDR_X8_X10 = 0xF9400148   # ldr x8, [x10]: replaces the ADRP result
ADD_W9 = 0x11000529
STR_W9_X8 = 0xB9000109    # str w9, [x8]
B_NEXT = 0x14000001
NOP = 0xD503201F


def text(offset, *words):
    buf = bytearray(struct.pack("<I", NOP) * 0x800)
    struct.pack_into(f"<{len(words)}I", buf, offset, *words)
    return buf


class TestErratum843419(unittest.TestCase):
    def test_finds_only_real_sequences(self):
        def find(*a):
            return errata.find_843419(text(*a), 0, 0x2000)
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), [0x1004])
        self.assertEqual(find(0xFFC, ADRP_X8, LDR_W9_X10, STR_W9_X8), [0x1004])
        self.assertEqual(find(0xFF4, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_X8_X10, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, ADD_W9, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_W9_X10, B_NEXT, STR_W9_X8), [])

    def test_fix_and_unfix(self):
        before = text(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8)
        buf = bytearray(before)
        self.assertEqual(errata.fix_843419(buf, 0, 0x2000, 0x1F00, 0x2000), 1)
        veneer = errata._branch_target(0x1004, errata._word(buf, 0x1004))
        self.assertEqual(veneer, 0x1FF8)
        self.assertEqual(errata._word(buf, veneer), STR_W9_X8)
        self.assertEqual(errata._branch_target(veneer + 4, errata._word(buf, veneer + 4)), 0x1008)
        errata.unfix_843419(buf, 0x1F00, 0x2000)
        self.assertEqual(buf[:0x1F00], before[:0x1F00])

    def test_no_room(self):
        with self.assertRaises(RuntimeError):
            errata.fix_843419(text(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), 0, 0x2000, 0x2000, 0x2000)


class TestPi3Shell(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
    def test_console_alphabet(self):
        with tempfile.TemporaryDirectory() as td:
            binary = Path(td, "glyph")
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(sd.base.DRIVER),
                            str(Path(__file__).with_name("pi3_glyph.c")), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)

    @unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
    def test_guest_table_bounds(self):
        source = """
#include "shadow_mmu.h"
int main(void) {
    for (unsigned n = 1; n <= 8; n *= 2) {
        if (!guest_lse_valid(PI3_PHYS_BASE, n) || !guest_lse_valid(PI3_PANIC_PA - n, n)
            || guest_lse_valid(PI3_PHYS_BASE - n, n) || guest_lse_valid(PI3_PANIC_PA, n)
            || !guest_lse_valid(PI3_PHYS_BASE, 0x80100 | n)) return 1;
    }
    if (!guest_lse_valid(PI3_PANIC_PA - 16, 0x208) || !guest_lse_valid(PI3_PHYS_BASE, 0x204)
        || guest_lse_valid(PI3_PANIC_PA - 8, 0x208) || guest_lse_valid(UINT64_MAX - 7, 0x208)
        || guest_lse_valid(PI3_EL2_ARENA_BASE, 8) || guest_lse_valid(PI3_PHYS_BASE + 1, 4)) return 2;
    const unsigned bad[] = {0, 3, 9, 0x202, 0x308, 0x90108, 0x10008};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        if (guest_lse_valid(PI3_PHYS_BASE, bad[i])) return 3;
    return !guest_table_in_ram(PI3_PHYS_BASE) || !guest_table_in_ram(PI3_PANIC_PA - 16384)
        || guest_table_in_ram(PI3_PHYS_BASE - 16384) || guest_table_in_ram(PI3_PHYS_BASE + 4096)
        || guest_table_in_ram(PI3_PANIC_PA) || guest_table_in_ram(PI3_ARM_IO_BASE)
        || guest_table_in_ram(0xaaa8aaa88000ULL) || guest_table_in_ram(UINT64_MAX - 16383);
}
"""
        with tempfile.TemporaryDirectory() as td:
            binary = Path(td, "bounds")
            subprocess.run(["cc", "-Wall", "-Werror", "-I", str(PI3), "-x", "c", "-", "-o", str(binary)],
                           input=source, text=True, check=True)
            subprocess.run([str(binary)], check=True, timeout=5)

    @unittest.skipUnless(shutil.which("qemu-system-aarch64") and shutil.which("clang"),
                         "needs QEMU and clang")
    def test_el1_traps(self):
        with tempfile.TemporaryDirectory() as td, patch.dict("os.environ", MALUM_TOOLS="clang"):
            work = Path(td)
            sd.base.build_el2(work)
            entry = 0x05ED0480  # PI3_KC_ENTRY_PA
            sources = [Path(__file__).with_name("pi3_traps.S"), PI3 / "lse_el1.S", PI3 / "lse_el1.c",
                       PI3 / "crypto_core.c", PI3 / "crypto_vregs.S"]
            linked = shim.clang_tools.build(work, sources, shim.PI3_LSE_CFLAGS,
                                            f"SECTIONS {{ . = {entry:#x}; .text : {{ *(.text*) *(.rodata*) }} }}")
            (work / "guest.bin").write_bytes(linked.data(".text"))
            # Only the synthetic test payload uses semihosting to return its result.
            subprocess.run(["qemu-system-aarch64", "-M", "raspi3b", "-display", "none", "-serial", "stdio",
                            "-semihosting", "-kernel", "vma2_el2_pi3.bin", "-device",
                            f"loader,file=guest.bin,addr={entry:#x},force-raw=on"],
                           cwd=work, check=True, timeout=10)

    def test_slot(self):
        shim.check_handler_slot()
        with patch.object(shim, "PI3_LSE_EL1_VA", shim.kext.KEXT_RX_VA), self.assertRaises(ValueError):
            shim.check_handler_slot()
        end = shim.kext.KEXT_RX2_VA + shim.kext.KEXT_RX2_MAX
        with patch.object(shim, "PI3_LSE_EL1_VA", end - 4), self.assertRaises(ValueError):
            shim.check_handler_slot()

    def test_wrong_kernel(self):
        with self.assertRaisesRegex(ValueError, "26B131"):
            shim.translate(bytes(4096))

    def test_smoke(self):
        output = (b"START42\nDarwin Kernel Version 27.2.0 arm64\nSystem bin usr\n"
                  b"hw.ncpu: 1\nhw.activecpu: 1\nFINISH42\n")
        prompt = sd.base.PROMPT
        self.assertFalse(sd.base.check_shell(prompt + sd.base.CHECK + prompt))
        self.assertFalse(sd.base.check_shell(output))
        self.assertTrue(sd.base.check_shell(output + prompt))
        for field in (b"hw.activecpu: 1", b"hw.ncpu: 1", b"Darwin", b"System"):
            with self.assertRaises(RuntimeError):
                sd.base.check_shell(output.replace(field, b"unexpected") + prompt)


class TestSdFiles(unittest.TestCase):
    def test_layout_matches_header(self):
        header = (PI3 / "pi3_layout.h").read_text()
        for name, value in (("PHYS_BASE", sd.base.PHYS_BASE), ("TC_PA", sd.base.TC_PA), ("KC_PA", sd.base.KC_PA),
                            ("DT_PA", sd.base.DT_PA), ("BA_PA", sd.base.BA_PA), ("RD_PA", sd.base.RD_PA),
                            ("MEM_TOP", sd.base.MEM_TOP)):
            self.assertEqual(int(re.search(rf"#define PI3_{name}\s+(0x[0-9A-Fa-f]+)", header)[1], 16), value, name)

    def test_config(self):
        lines = (sd.CONFIG + sd.CONFIG_SCREEN).splitlines()
        self.assertIn("hdmi_cvt=800 480 60 6 0 0 0", lines)
        self.assertIn(f"initramfs {sd.PAYLOAD} {sd.base.PHYS_BASE:#010x}", lines)
        self.assertIn("gpu_mem=16", lines)
        self.assertLessEqual(max(map(len, lines)), 98)  # the firmware ignores the rest of a longer line

    def test_console(self):
        for serial, option in ((True, b"serial=3"), (False, b"serial=0")):
            args = sd.base.build_boot_args(0x1000, 0, "", serial)
            self.assertIn(option, args)
            self.assertEqual(struct.unpack_from("<Q", args, 48)[0], 0)  # text mode, or XNU draws nothing

    def test_failed_build_does_not_publish(self):
        with tempfile.TemporaryDirectory() as td:
            dest = Path(td, "boot")
            with patch.object(sys, "argv", ["builder", "--test", "--firmware", td, "--out", str(dest)]):
                with self.assertRaisesRegex(SystemExit, "missing or invalid firmware"):
                    sd.main()
                self.assertFalse(dest.exists())
                Path(td, "bootcode.bin").write_bytes(b"bad")
                with self.assertRaisesRegex(SystemExit, "unexpected bootcode.bin"):
                    sd.main()
                self.assertFalse(dest.exists())
                dest.mkdir()
                marker = dest / "config.txt"
                marker.write_bytes(b"existing")
                with patch("sys.stderr"), self.assertRaises(SystemExit):
                    sd.main()
                self.assertEqual(marker.read_bytes(), b"existing")

    def test_payload(self):
        with tempfile.TemporaryDirectory() as td:
            a, b, out = Path(td, "a"), Path(td, "b"), Path(td, "out")
            a.write_bytes(b"first")
            b.write_bytes(b"second")
            start = sd.base.PHYS_BASE
            manifest = sd.write_payload(out, [("a", start, a), ("b", start + 0x100, b)])
            self.assertEqual(manifest[1], ("b", start + 0x100, 6, zlib.crc32(b"second")))
            self.assertEqual(out.read_bytes(), b"first" + bytes(0xFB) + b"second")
            with self.assertRaises(SystemExit):
                sd.write_payload(out, [("a", start, a), ("b", start + 4, b)])
            self.assertEqual(out.read_bytes(), b"first" + bytes(0xFB) + b"second")
            with self.assertRaises(SystemExit):
                sd.write_payload(Path(td, "oversize"), [("a", sd.base.PANIC_PA - 4, a)])
            b.write_bytes(b"")
            with self.assertRaises(SystemExit):
                sd.write_payload(Path(td, "empty"), [("b", start, b)])


if __name__ == "__main__":
    unittest.main()
