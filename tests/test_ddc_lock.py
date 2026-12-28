"""Transfers on an HDMI port's control bus do not get in each other's way."""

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


class TestDdcLock(unittest.TestCase):
    def test_transfers(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "hdmi_ddc.cpp").read_text()
        code = "".join(re.findall(r"inline constexpr uint32_t kBsc.*\n", source))
        code += "".join(cut(source, f) for f in [
            "bool bsc_wait_intrp(",
            "uint32_t bsc_clock_locked(",
            "bool bsc_ddc_read_32(",
            "bool bsc_ddc_read_block(",
            "uint32_t read_more_blocks(",
            "bool scdc_write(",
        ])
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "ddc.inc").write_text(code)
            exe = Path(tmp) / "ddc_lock_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread", "-I", tmp, *KEXT.includes,
                 TESTS / "ddc_lock_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=120)

    def test_no_bus_access_outside(self):
        source = (KEXT / "hdmi_ddc.cpp").read_text()
        for function in ["bool bsc_ddc_read_32(", "bool scdc_write("]:
            source = source.replace(cut(source, function), "")
        self.assertNotIn(".wr32(kBscReg", source, "only a transfer that holds the lock may write to the bus")


if __name__ == "__main__":
    unittest.main()
