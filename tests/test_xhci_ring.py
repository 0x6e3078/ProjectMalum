"""The transfer rings of the xHCI driver never hand the controller an old or an empty entry."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_xhci_commands import KEXT, TESTS, cut


class TestXhciRing(unittest.TestCase):
    def test_ring(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "xhci_rp1.cpp").read_text()
        code = "".join(cut(source, f) for f in ["void ring_wrap(", "void ring_reserve(", "uint64_t ring_push("])
        code = re.sub(r"__asm__ volatile\([^;]*\);", "", code)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "xhci_ring.inc").write_text(code)
            exe = Path(tmp) / "xhci_ring_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp, TESTS / "xhci_ring_driver.cpp",
                 "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
