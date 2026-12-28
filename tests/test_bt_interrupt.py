"""The Bluetooth serial port's waits must end when the waiting thread is interrupted."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start, end="\n}\n"):
    """The text of a definition: from start, skipping declarations, up to and including the next end."""
    at = re.search(re.escape(start) + r"[^;{]*\{", source).start()
    return source[at:source.index(end, at) + len(end)]


class TestBtInterrupt(unittest.TestCase):
    def test_interrupted_read(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        kpi = (KEXT / "vma2_kpi.hpp").read_text()
        bluetooth = (KEXT / "bluetooth_cyw43455.cpp").read_text()
        self.assertIsNone(re.search(r"kThreadInterrupted\s*=[^=]", bluetooth), "use the one in vma2_kpi.hpp")
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "bt_interrupt.inc").write_text(
                re.search(r"^inline constexpr int32_t kThreadInterrupted = .*\n", kpi, re.M)[0]
                + cut(bluetooth, "IOReturn bt_dequeue_data("))
            exe = Path(tmp) / "bt_interrupt_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp,
                 TESTS / "bt_interrupt_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
