"""Large TCP frames are cut into correct segments, and no buffer is freed early, twice or never."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_eth_updown import cut

import source_tree

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parent
KEXT = source_tree.KEXT


class TestEthGso(unittest.TestCase):
    source = (KEXT / "eth_rp1_macb.cpp").read_text()

    def test_driver_against_a_model(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        registers = re.findall(
            r"^inline constexpr uint32_t (?:kRegNcr|kRegTsr|kRegTbqp|kRegTbqph|kNcr\w+)\s.*\n", self.source, re.M)
        types = "".join("[[maybe_unused]] " + r for r in registers) + "".join(
            cut(self.source, s, "\n};\n")
            for s in ["struct alignas(16) GemDesc64 {", "struct TxSlotMeta {", "struct TxFreeBatch {"])
        code = "".join(cut(self.source, f) for f in [
            "void ring_tx_doorbell_locked(",
            "uint32_t reclaim_tx_locked(",
            "void stop_tx_locked(",
            "void set_running(",
            "eth_tx::SubmitBlock reserve_locked(",
            "errno_t drop_blocked(",
            "void write_descriptors_locked(",
        ]) + cut(self.source, "struct MbufCursor {", "\n};\n") + cut(self.source, "errno_t output_large(")
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "eth_gso_types.inc").write_text(types)
            (Path(tmp) / "eth_gso.inc").write_text(re.sub(r"__asm__ volatile\([^;]*\);", ";", code))
            exe = Path(tmp) / "eth_gso_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined",
                 "-Wall", "-Wextra", "-Werror", "-Wno-empty-body", "-I", tmp, *KEXT.includes,
                 TESTS / "eth_gso_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_interrupt_is_described(self):
        """The driver's MSI line is also its index in the device tree node that malum_pack.py writes."""
        line = int(re.search(r"kMsiLine = (\d+)u", self.source).group(1))
        pack = (ROOT / "boards/raspberry-pi-5/boot/malum_pack.py").read_text()
        count, first, end = map(int, re.search(r'"<(\d+)I", \*\(x for n in range\((\d+), (\d+)\)', pack).groups())
        self.assertEqual(count, 2 * (end - first))
        self.assertEqual(first, 160)
        self.assertLess(first + line, end)

    def test_interrupts_are_enabled_only_after_the_worker_can_be_woken(self):
        wait = cut(self.source, "bool wait_for_interrupt(")
        steps = [wait.index(s) for s in ["kpi_assert_wait_deadline(", "kRegIer, kIntWanted", "kRxAddrUsed",
                                         "kpi_thread_block("]]
        self.assertEqual(steps, sorted(steps))


if __name__ == "__main__":
    unittest.main()
