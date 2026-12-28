"""Ethernet must transmit again after en0 went down and up."""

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
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestEthUpDown(unittest.TestCase):
    source = (KEXT / "eth_rp1_macb.cpp").read_text()

    def test_transmits_again(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        registers = re.findall(
            r"^inline constexpr uint32_t (?:kRegNcr|kRegTsr|kRegTbqp|kRegTbqph|kNcr\w+)\s.*\n", self.source, re.M)
        types = "".join(registers) + "".join(
            cut(self.source, s, "\n};\n")
            for s in ["struct alignas(16) GemDesc64 {", "struct TxSlotMeta {", "struct TxFreeBatch {"])
        code = "".join(cut(self.source, f) for f in [
            "void ring_tx_doorbell_locked(",
            "uint32_t reclaim_tx_locked(",
            "void restart_stalled_tx_locked(",
            "void stop_tx_locked(",
            "void set_running(",
            "void quiesce(",
        ])
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "eth_updown_types.inc").write_text("[[maybe_unused]] " + types.replace(
                "\ninline", "\n[[maybe_unused]] inline"))
            (Path(tmp) / "eth_updown.inc").write_text(re.sub(r"__asm__ volatile\([^;]*\);", "", code))
            exe = Path(tmp) / "eth_updown_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp, *KEXT.includes,
                 TESTS / "eth_updown_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_output_checks_again_under_the_lock(self):
        """A frame must not be queued after en0 went down: nothing would send or free it."""
        output = cut(self.source, "errno_t macb_output(")
        locked = output[output.index("TxFreeBatch free_batch{};"):]
        self.assertRegex(locked, r"^TxFreeBatch free_batch\{\};\s+kpi_IOLockLock\(g_drv->tx_lock\);\s+"
                                 r"if \(!g_drv->running\)")


if __name__ == "__main__":
    unittest.main()
