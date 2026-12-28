"""The SD and NVMe drivers must drop their mapping of a request's buffer before they complete it."""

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


class TestStorageCompletion(unittest.TestCase):
    def test_unmapped_before_completion(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        request = "IOReturn blk_doAsyncReadWrite("
        sd = (KEXT / "sdhci_bcm2712.cpp").read_text()
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "sd_request.inc").write_text(
                cut(sd, "inline constexpr uint32_t kMaxDirectSegs", "\n};\n")
                + cut(sd, "void log_first_direct(") + cut(sd, request))
            (Path(tmp) / "nvme_request.inc").write_text(
                cut(nvme, "enum class CacheOp", "\n")
                + cut(nvme, "struct BufferMapping {", "\n};\n")
                + cut(nvme, "IOReturn direct_rw(")
                + cut(nvme, request))
            exe = Path(tmp) / "storage_completion_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp, *KEXT.includes,
                 TESTS / "storage_completion_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
