"""The storage drivers must take every type of request buffer that IOKit can send, and never panic on one."""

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


class TestRequestMemory(unittest.TestCase):
    def run_driver(self, name, inc, text):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", tmp],
                           check=True, capture_output=True)
            (Path(tmp) / inc).write_text(text)
            exe = Path(tmp) / name
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp, *KEXT.includes, "-I", TESTS,
                 TESTS / f"{name}.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_sd(self):
        source = (KEXT / "sdhci_bcm2712.cpp").read_text()
        self.run_driver("sd_request_memory_driver", "sd_request.inc",
                        cut(source, "inline constexpr uint32_t kMaxDirectSegs", "\n};\n")
                        + cut(source, "void log_first_direct(")
                        + cut(source, "IOReturn blk_doAsyncReadWrite("))

    def test_nvme(self):
        source = (KEXT / "nvme_bcm2712.cpp").read_text()
        self.run_driver("nvme_request_memory_driver", "nvme_request.inc",
                        cut(source, "enum class CacheOp", "\n")
                        + cut(source, "struct BufferMapping {", "\n};\n")
                        + cut(source, "IOReturn start_rw(")
                        + cut(source, "IOReturn direct_rw(")
                        + cut(source, "IOReturn bounced_rw(")
                        + cut(source, "IOReturn blk_doAsyncReadWrite("))


if __name__ == "__main__":
    unittest.main()
