"""Page-sized TLB flushes (boards/raspberry-pi-5/boot/tlb_pages.h): the boot-time patch, and the patched kernel routine.

The second test needs a local kernelcache.release.vma2.macho of 26B131 (MALUM_KC_MACHO) and qemu-aarch64.
"""

import os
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
XLATE = source_tree.XLATE
from malum_xlate import translate_insn  # noqa: E402

KC_VA = 0xFFFFFE0007004000
ROUTINE = 0xFFFFFE000A082594
ROUTINE_END = 0xFFFFFE000A082770


def sites():
    """The table in tlb_pages.h: {address: (from, to)}."""
    rows = re.findall(r"\{(0x[0-9a-f]+)ULL, (0x[0-9a-f]+)u, (0x[0-9a-f]+)u\}", (XLATE / "tlb_pages.h").read_text())
    return {int(va, 16): (int(old, 16), int(new, 16)) for va, old, new in rows}


def log_tlbi(word):
    """A TLBI becomes str Xt, [x15 or x17], #8: x15 for last-level flushes."""
    if word & 0xFFFFFF00 != 0xD5088300:
        return word
    log = 15 if (word >> 5) & 7 in (5, 7) else 17
    return 0xF8008400 | log << 5 | word & 31


class TestTlbPages(unittest.TestCase):
    def test_patch(self):
        cc = shutil.which("clang") or shutil.which("gcc")
        if not cc:
            raise unittest.SkipTest("no host C compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "tlb_pages_driver"
            subprocess.run([cc, "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror", *XLATE.includes,
                            TESTS / "tlb_pages_driver.c", "-o", exe], check=True)
            subprocess.run([exe], check=True)

    def test_kernel_routine(self):
        kernel = os.environ.get("MALUM_KC_MACHO")
        qemu, gcc = shutil.which("qemu-aarch64"), shutil.which("aarch64-linux-gnu-gcc")
        if not (kernel and qemu and gcc):
            raise unittest.SkipTest("needs MALUM_KC_MACHO, qemu-aarch64 and aarch64-linux-gnu-gcc")
        kc = Path(kernel).read_bytes()

        def word(va):
            return translate_insn(struct.unpack_from("<I", kc, va - KC_VA)[0])[0]

        for va, (old, _) in sites().items():
            self.assertEqual(word(va), old, hex(va))
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "tlb_pages_qemu"
            subprocess.run([gcc, "-O1", "-static", "-Wall", "-Wextra", "-Werror", TESTS / "tlb_pages_qemu.c", "-o", exe],
                           check=True)
            for patched in (0, 1):
                words = [sites()[va][1] if patched and va in sites() else word(va)
                         for va in range(ROUTINE, ROUTINE_END, 4)]
                blob = Path(tmp) / f"routine{patched}"
                blob.write_bytes(b"".join(struct.pack("<I", log_tlbi(w)) for w in words))
                with self.subTest(patched=patched):
                    subprocess.run([qemu, exe, blob, str(patched)], check=True)


if __name__ == "__main__":
    unittest.main()
