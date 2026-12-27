"""The custom xHCI worker defaults to polling, supports opt-in RP1 MSI-X interrupts, and fails over safely."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_xhci_commands import KEXT, TESTS, cut


class TestXhciIrq(unittest.TestCase):
    source = (KEXT / "xhci_rp1.cpp").read_text()

    def test_xhci_irq_state_machine_and_port_gate(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        constants = re.findall(
            r"^inline constexpr [^;]*k(?:NumControllers|MaxSlotsPerHc|MaxPortResetTries|HubSilentLimit|"
            r"MaxHidDevs|RingTrbs|OpUsb|IrIman|IrImod|IrErdp|XhciMsi|Irq|Trb|Rp1Dma|OpPortSc)[^;]*;",
            self.source,
            re.M,
        )
        types = "".join("[[maybe_unused]] " + c + "\n" for c in constants)
        code = "".join(
            cut(self.source, f)
            for f in [
                "bool poll_event(",
                "void flush_erdp(",
                "bool has_pending_event(",
                "bool has_pending_hid_output(",
                "void xhci_interrupt(",
                "void stop_controller_interrupt(",
                "void stop_interrupts(",
                "bool start_controller_interrupt(",
                "bool start_interrupts(",
                "bool wait_for_xhci_interrupt(",
                "void xhci_worker_thread(",
                "void quiesce(",
            ]
        )
        code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
        code = code.replace(" noexcept", "")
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
                    "-Wno-unused-function",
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
