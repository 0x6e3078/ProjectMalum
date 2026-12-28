"""The Ethernet worker keeps up with its interrupt, and without it."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_eth_updown import KEXT, TESTS, cut


class TestEthIrq(unittest.TestCase):
    source = (KEXT / "eth_rp1_macb.cpp").read_text()

    def test_worker_against_a_model(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        constants = re.findall(
            r"^inline constexpr \w+ k(?:Reg|Int|Rx|Ncr|Msi|Napi|Phy)\w*\s*=[^;]*;", self.source, re.M)
        types = "".join("[[maybe_unused]] " + c + "\n" for c in constants) + "".join(
            cut(self.source, s, "\n};\n")
            for s in ["struct alignas(16) GemDesc64 {", "struct TxSlotMeta {", "struct TxFreeBatch {"])
        code = "".join(cut(self.source, f) for f in [
            "uint32_t poll_tsr_locked(",
            "void ring_tx_doorbell_locked(",
            "uint32_t reclaim_tx_locked(",
            "void restart_stalled_tx_locked(",
            "uint32_t poll_rx_batch(",
            "void eth_interrupt(",
            "bool start_interrupt(",
            "bool wait_for_interrupt(",
            "void poll_pause(",
            "void eth_worker_thread(",
        ])
        code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
        code = code.replace(" noexcept", "")  # the model ends the worker's endless loop with an exception
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "eth_irq_types.inc").write_text(types)
            (Path(tmp) / "eth_irq.inc").write_text(code)
            exe = Path(tmp) / "eth_irq_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-pthread", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-Wall", "-Wextra", "-Werror", "-Wno-empty-body", "-I", tmp, *KEXT.includes,
                 TESTS / "eth_irq_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True, timeout=120)


if __name__ == "__main__":
    unittest.main()
