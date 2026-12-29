"""An error that the SD card reports, or a card that stays busy, must never count as a finished request."""

import re
import shutil
import subprocess
import sys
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


class TestSdCardErrors(unittest.TestCase):
    def test_card_errors_reach_macos(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "sdhci_bcm2712.cpp").read_text()
        source = re.sub(r'__asm__ volatile\("[^;]*\);', ";", source)  # yield and dsb are Arm instructions
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", tmp],
                           check=True, capture_output=True)
            (Path(tmp) / "sd_types.inc").write_text(
                cut(source, "inline constexpr uint64_t kBlockSize", "\nstruct PhysSeg {") + "\n    uint64_t phys;\n"
                "    uint32_t len;\n};\n")
            (Path(tmp) / "sd_engine.inc").write_text(
                cut(source, "bool wait_inhibit(") + cut(source, "bool send_cmd(")
                + cut(source, "bool transfer_adma2_once(", "\n/* ====")[:-len("\n/* ====")]
                + "\n" + cut(source, "bool recover_bus(") + cut(source, "void stop_card(")
                + cut(source, "bool transfer(") + cut(source, "bool bus_reads_right("))
            (Path(tmp) / "sd_request.inc").write_text(
                cut(source, "inline constexpr uint32_t kMaxDirectSegs", "\n};\n")
                + cut(source, "void log_first_direct(") + cut(source, "IOReturn blk_doAsyncReadWrite("))
            exe = Path(tmp) / "sd_card_errors_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-I", tmp, *KEXT.includes, "-I", TESTS, TESTS / "sd_card_errors_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=120)


if __name__ == "__main__":
    unittest.main()
