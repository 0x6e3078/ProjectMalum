"""The xHCI driver matches completions to commands and keeps memory the controller may still use."""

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


class TestXhciCommands(unittest.TestCase):
    def test_commands(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "xhci_rp1.cpp").read_text()
        code = "".join(cut(source, f) for f in [
            "void release_bulk_memory(",
            "bool wait_event_type(",
            "bool submit_cmd(",
            "void reset_halted_ep_locked(",
            "DeviceDone stop_bulk_locked(",
        ])
        code += "uint32_t g_last_ctrl_cc = 0u;\n"
        code += cut(source, "bool usb_control_xfer(") + cut(source, "void teardown_slot_locked(")
        code = re.sub(r"__asm__ volatile\([^;]*\);", "", code)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "xhci_commands.inc").write_text(code)
            exe = Path(tmp) / "xhci_commands_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-I", tmp, *KEXT.includes, TESTS / "xhci_commands_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
