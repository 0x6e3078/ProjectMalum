"""The NVRAM store must not write while something else has the boot partition open, nor after a shutdown's last save."""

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


class TestNvramPersist(unittest.TestCase):
    def test_when_it_writes(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "nvram_persist.cpp").read_text()
        code = cut(source, "struct Persist {", "\n};\n") + "Persist g{};\n" + "".join(cut(source, f) for f in [
            "void name_disk(",
            "void name_partition(",
            "bool boot_partition_in_use(",
            "void save(const uint8_t *bank, uint32_t bytes, bool last)",
            "void save(const uint8_t *bank, uint32_t bytes) noexcept {",
            "void finish_saving(",
        ])
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvram_persist.inc").write_text(code)
            exe = Path(tmp) / "nvram_persist_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp,
                 TESTS / "nvram_persist_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_shutdown_saves_before_the_disks_stop(self):
        body = cut((KEXT / "shutdown_pi5.cpp").read_text(), "void quiesce_all(")
        self.assertLess(body.index("nvram::quiesce()"), body.index("netdisk::quiesce()"))
        self.assertLess(body.index("nvram::quiesce()"), body.index("nvme::shutdown_notify()"))


if __name__ == "__main__":
    unittest.main()
