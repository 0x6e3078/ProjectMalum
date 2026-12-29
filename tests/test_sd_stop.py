"""A failed SD request must stop the controller's DMA before its pages go back to their owner."""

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


class TestSdStop(unittest.TestCase):
    def test_dma_stops_before_the_request_ends(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "sdhci_bcm2712.cpp").read_text()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "sd_stop.inc").write_text(cut(source, "void stop_card(") + cut(source, "bool transfer("))
            exe = Path(tmp) / "sd_stop_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp, *KEXT.includes,
                 TESTS / "sd_stop_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
