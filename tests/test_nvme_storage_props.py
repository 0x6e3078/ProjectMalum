"""Verify MalumPi5NVMe publishes IOStorageFeatures (FUA), IOMaximum*, and Physical Block Size."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


def cut(source, start, end):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeStorageProps(unittest.TestCase):
    def test_nvme_block_properties_and_fua(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = (KEXT / "nvme_bcm2712.cpp").read_text()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            (tmp_path / "vma2_kpi.hpp").write_text("#pragma once\n")
            (tmp_path / "storage_props.hpp").write_text((KEXT / "storage_props.hpp").read_text())
            (tmp_path / "nvme_publish_block_props.inc").write_text(
                cut(
                    nvme,
                    '    kpi_IORegistryEntry_setName(blk, "MalumPi5NVMe", nullptr);',
                    '        kpi_OSObject_release(feat);\n    }',
                )
            )
            exe = tmp_path / "nvme_storage_props_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    str(tmp_path),
                    "-I",
                    str(KEXT),
                    str(TESTS / "nvme_storage_props_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
