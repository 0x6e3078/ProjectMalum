"""A USB disk that could not write its cache must not be reported as flushed."""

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


class TestUsbFlush(unittest.TestCase):
    def test_flush(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "usb_storage_rp1.cpp").read_text()
        limits = "".join(re.findall(r"inline constexpr uint32_t k(?:BlockIoAttempts|ResetSettleUs) = .*\n", source))
        code = limits + "".join(cut(source, f) for f in [
            "bot::Result command_locked(",
            "bool flush_locked(",
            "IOReturn usb_blk_doSynchronizeCache(",
        ])
        with tempfile.TemporaryDirectory() as tmp:
            # The protocol header, without the kernel headers that usb_storage_rp1.hpp brings in.
            protocol = (KEXT / "usb_bulk_storage.hpp").read_text()
            (Path(tmp) / "protocol.inc").write_text(
                re.sub(r"#pragma once|#include .*", "", protocol).split("// TEST UNIT READY state")[0]
                + "} // namespace malum::usb_stor::bot\n")
            (Path(tmp) / "usb_flush.inc").write_text(code)
            exe = Path(tmp) / "usb_flush_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-I", tmp, TESTS / "usb_flush_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
