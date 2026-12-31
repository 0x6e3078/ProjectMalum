# SPDX-License-Identifier: MIT
"""A drive on which nothing may change (chip::kReadOnly): the list of commands, and that all commands pass it."""
from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from source_tree import KEXT

TESTS = Path(__file__).resolve().parent


class ReadOnlyDrive(unittest.TestCase):
    def setUp(self) -> None:
        self.source = (KEXT / "nvme_drive_code.hpp").read_text(encoding="utf-8")

    def body(self, start: str) -> str:
        """The function that begins with `start`"""
        begin = self.source.index("\n" + start)
        return self.source[begin:self.source.index("\n}\n", begin)]

    def test_list_of_commands(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            driver = Path(directory) / "driver"
            subprocess.run([cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", *KEXT.includes,
                            str(TESTS / "nvme_read_only_driver.cpp"), "-o", str(driver)], check=True)
            done = subprocess.run([str(driver)], capture_output=True, text=True, timeout=30)
            self.assertEqual((done.returncode, done.stdout), (0, "ok, 0 wrong\n"))

    def test_every_command_passes_the_list_before_it_is_in_a_queue(self) -> None:
        rings = [m.start() for m in re.finditer(r"\bring_sq_doorbell\(d, q\);", self.source)]
        senders = ("bool submit_sync_cmd(", "bool issue_io(", "bool issue_io_rw_fast(")
        self.assertEqual(len(rings), len(senders), "a new place that sends commands needs the check, too")
        for start in senders:
            body = self.body(start)
            check, queue = body.index("if constexpr (chip::kReadOnly)"), body.index("sq_dma.as<volatile NvmeSqe>()")
            self.assertLess(check, queue, start)
            self.assertIn("return false;", body[check:queue], start)
            self.assertEqual(body.count("ring_sq_doorbell(d, q);"), 1, start)

    def test_only_the_serial_number_allows_writing(self) -> None:
        self.assertIn("bool g_may_write = false;", self.source)
        self.assertEqual(re.findall(r"g_may_write = (?!false)(.*);", self.source), ["chip::may_write(d.info.serial)"])
        for uses in re.findall(r"if \((.*g_may_write.*)\) return", self.source):
            self.assertIn("!g_may_write", uses)

    def test_macos_hears_of_it(self) -> None:
        self.assertIn("*wp = chip::kReadOnly && !g_may_write;", self.body("IOReturn blk_reportWriteProtection("))
        self.assertIn("supports_trim = (!chip::kReadOnly || g_may_write) &&", self.source)
        for start in ("IOReturn blk_setWriteCache(", "IOReturn blk_doAsyncReadWrite("):
            self.assertIn("return kIOReturnNotWritable;", self.body(start), start)


if __name__ == "__main__":
    unittest.main()
