"""Host test for the SD driver's interrupt wait (core/kext/irq_wait.hpp)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start, end="\n}\n"):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestIrqWait(unittest.TestCase):
    def test_wait(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "irq_wait_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread", *KEXT.includes,
                 TESTS / "irq_wait_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=120)

    def test_sd_driver(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        sd = (KEXT / "sdhci_bcm2712.cpp").read_text()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "sd_wait.inc").write_text(
                cut(sd, "inline constexpr uint32_t kIrqTransferDone", "\n\n") + cut(sd, "void sd_interrupt(")
                + cut(sd, "bool wait_transfer("))
            exe = Path(tmp) / "sd_wait_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 *KEXT.includes, "-I", tmp, TESTS / "sd_wait_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=60)

    def test_numbers_match_the_device_tree(self):
        pack = (TESTS.parent / "boards/raspberry-pi-5/boot/malum_pack.py").read_text()
        sd = (KEXT / "sdhci_bcm2712.cpp").read_text()
        self.assertIn("kIntId = 305u", sd)
        self.assertIn('struct.pack("<II", 273 + 32, 1)', pack)


if __name__ == "__main__":
    unittest.main()
