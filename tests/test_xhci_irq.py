"""The xHCI worker wakes on RP1 MSI-X interrupts, self-tests at startup, and falls back to polling."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_xhci_commands import KEXT, TESTS, cut


class TestXhciIrq(unittest.TestCase):
    source = (KEXT / "xhci_rp1.cpp").read_text()

    def test_worker_irq_selftest_failover_and_opt_out(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        constants = re.findall(
            r"^inline constexpr [\w:]+ k(?:NumControllers|MaxSlotsPerHc|MaxPortResetTries|MaxHidDevs|RingTrbs|"
            r"OpUsbCmd|OpUsbSts|OpPortScBase|IrIman|IrImod|IrErdp|Trb|MsiVec|IrqWatchdog|HubScan|MaxLateIrqs)\w*\s*=[^;]*;",
            self.source,
            re.M,
        )
        types = "".join("[[maybe_unused]] " + c + "\n" for c in constants)
        types += cut(self.source, "struct alignas(16) Trb", "\n};\n")
        code = "".join(
            cut(self.source, f)
            for f in [
                "bool poll_event(",
                "void flush_erdp(",
                "void xhci_interrupt(",
                "bool has_pending_event_unlocked(",
                "bool has_pending_hid_out(",
                "bool start_controller_interrupt(",
                "bool start_interrupts(",
                "bool wait_for_interrupt(",
                "void xhci_worker_thread(",
            ]
        )
        code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
        code = code.replace(" noexcept", "")  # the model ends the worker's endless loop with an exception
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "xhci_irq_types.inc").write_text(types)
            (Path(tmp) / "xhci_irq.inc").write_text(code)
            exe = Path(tmp) / "xhci_irq_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-pthread",
                    "-O1",
                    "-g",
                    "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=undefined",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-empty-body",
                    "-Wno-missing-field-initializers",
                    "-I",
                    tmp,
                    "-I",
                    KEXT,
                    TESTS / "xhci_irq_driver.cpp",
                    "-o",
                    exe,
                ],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=120)


if __name__ == "__main__":
    unittest.main()
