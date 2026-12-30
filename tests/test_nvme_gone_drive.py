"""How long the NVMe driver waits for a drive that's gone, one that comes back and one that is only slow. The driver's own
functions run with a clock that only their waits move (nvme_gone_drive_driver.cpp), so a busy PC changes nothing."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start):
    at = source.index(start)
    return source[at:source.index("\n}\n", at) + 3]


class TestNvmeGoneDrive(unittest.TestCase):
    def run_driver(self, *changes):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = source_tree.nvme_driver()
        code = cut(nvme, "bool wait_csts_ready(") + cut(nvme, "bool shutdown_notify(")
        for old, new in changes:
            self.assertEqual(code.count(old), 1, old)
            code = code.replace(old, new)
        with tempfile.TemporaryDirectory() as tmp:
            helpers = (KEXT / "platform_helpers.hpp").read_text(encoding="utf-8")
            (Path(tmp) / "wait_us_until.inc").write_text(
                "template <typename Pred>\n" + cut(helpers, "inline bool wait_us_until(").replace('"yield"', '""'))
            (Path(tmp) / "nvme_gone_drive.inc").write_text(code)
            exe = Path(tmp) / "driver"
            subprocess.run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *KEXT.includes, "-I", tmp,
                            TESTS / "nvme_gone_drive_driver.cpp", "-o", exe], check=True)
            return subprocess.run([exe], capture_output=True, text=True, timeout=60)

    def test_waits(self):
        done = self.run_driver()
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_mistakes_are_found(self):
        for old, new in (("        if (gone(csts, now_usec())) return true;\n", "(void)gone;"),
                         ("return done || gone(now, now_usec());", "(void)gone; return done;"),
                         ("return done || gone(now, now_usec());", "(void)gone; return done || now == ~0u;")):
            with self.subTest(old=old, new=new):
                self.assertNotEqual(self.run_driver((old, new)).returncode, 0)


if __name__ == "__main__":
    unittest.main()
