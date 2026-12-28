"""Devices that are plugged into or taken out of a USB hub are noticed."""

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


class TestUsbHub(unittest.TestCase):
    def test_hot_plug(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "xhci_rp1.cpp").read_text()
        code = "".join(re.findall(r"inline constexpr uint32_t k(?:MaxPortResetTries|HubSilentLimit) = .*\n", source))
        code += cut(source, "struct HubState", "\n};\n")
        functions = "".join(cut(source, f) for f in [
            "bool hub_port_status_locked(",
            "bool enumerate_hub_port_locked(",
            "void scan_hub_locked(",
        ])
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "usb_hub_state.inc").write_text(code)
            (Path(tmp) / "usb_hub.inc").write_text(functions)
            exe = Path(tmp) / "usb_hub_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-I", tmp, *KEXT.includes, TESTS / "usb_hub_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_worker_scans_hubs(self):
        source = (KEXT / "xhci_rp1.cpp").read_text()
        self.assertIn("scan_hub_locked(hc, s, false);", cut(source, "void xhci_worker_thread("))
        self.assertIn("hc.hub[slot_id] = {};", cut(source, "void teardown_slot_locked("))
        self.assertIn("hc.slot_hub_port[slot_id] = parent_hub_port;", cut(source, "void enumerate_device_locked("))


if __name__ == "__main__":
    unittest.main()
