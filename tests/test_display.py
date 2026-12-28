"""Host tests for Phase 12: HDMI hot-plug, cursor/scanout composition, and HiDPI mode tables."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


class TestDisplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        tmp_path = Path(tmp.name)
        cls.exe = tmp_path / "display_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pthread",
                *KEXT.includes,
                str(TESTS / "display_driver.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([str(self.exe), name], check=True)

    def test_headers_are_freestanding(self):
        clangxx = shutil.which("clang++")
        if not clangxx:
            self.skipTest("clang++ not available")
        for hdr in ("display_hotplug.hpp", "display_scanout.hpp", "display_modes.hpp"):
            subprocess.run(
                [
                    clangxx,
                    "--target=aarch64-none-elf",
                    "-std=c++20",
                    "-ffreestanding",
                    "-mgeneral-regs-only",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-x",
                    "c++-header",
                    "-fsyntax-only",
                    *KEXT.includes,
                    str(KEXT / hdr),
                ],
                check=True,
            )

    def test_hotplug_identity(self):
        self.run_case("hotplug_identity")

    def test_hotplug_monitor(self):
        self.run_case("hotplug_monitor")

    def test_hotplug_modes_and_notify(self):
        self.run_case("hotplug_modes_and_notify")

    def test_scanout_and_cursor(self):
        self.run_case("scanout_and_cursor")

    def test_scanout_front_plane(self):
        self.run_case("scanout_front_plane")

    def test_display_modes_hidpi(self):
        self.run_case("display_modes_hidpi")

    def test_notify_table_locking(self):
        self.run_case("notify_table_locking")


if __name__ == "__main__":
    unittest.main()
