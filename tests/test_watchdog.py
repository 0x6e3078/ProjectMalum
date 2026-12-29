"""The hardware watchdog (drivers/bcm2712/watchdog_bcm2712.*): its rules, its place in start and shutdown, its numbers."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT, PI = source_tree.KEXT, source_tree.ROOT / source_tree.PI


def number(name: str) -> int:
    return int(re.search(rf"{name} = (0x[0-9a-f]+|\d+)", (KEXT / "watchdog_bcm2712.hpp").read_text())[1], 0)


class TestWatchdog(unittest.TestCase):
    def test_rules(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "watchdog_bcm2712.cpp").read_text()
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "watchdog_start.inc").write_text(source[source.index("namespace malum::watchdog {"):])
            exe = Path(tmp) / "watchdog"
            subprocess.run([cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-I", tmp,
                            f"-I{(KEXT / 'watchdog_bcm2712.hpp').parent}", TESTS / "watchdog_host_test.cpp", "-o", exe],
                           check=True)
            subprocess.run([exe], check=True, timeout=120)

    def test_feeding_never_allocates(self) -> None:
        source = (KEXT / "watchdog_bcm2712.cpp").read_text()
        body = source[source.index("void feed("):source.index("/* What is missing")]
        self.assertEqual(set(re.findall(r"\b(kpi_\w+)", body)), {"kpi_IOSleep"})

    def test_starts_after_the_disk_is_found(self) -> None:
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertEqual(entry.count("watchdog::start()"), 1)
        self.assertLess(entry.index("= kpi_IOFindBSDRoot("), entry.index("if (status == 0) malum::watchdog::start()"))

    def test_stops_after_the_last_flush_and_in_a_panic(self) -> None:
        source = (PI / "kext/shutdown_pi5.cpp").read_text()
        hook = source[source.index('extern "C" void malum_halt_hook('):]
        self.assertNotIn("return", hook)
        self.assertLess(hook.index("quiesce_all("), hook.index("watchdog::stop()"))

    def test_device_tree_has_the_same_numbers(self) -> None:
        pack = (PI / "boot/malum_pack.py").read_text()
        self.assertIn('struct.pack("<II", 67 + 32, 1)', pack)
        self.assertIn('struct.pack("<QQQQ", 0x7d200000, 0x28, 0x7c003000, 0x1c)', pack)
        self.assertEqual(number("kIntId"), 67 + 32)
        self.assertEqual((number("kPowerPhys"), number("kTimerPhys")), (0x107d200000, 0x107c003000))

    def test_el2_has_the_same_numbers(self) -> None:
        header = (PI / "boot/pi5_watchdog.h").read_text()
        el2 = {n: int(v, 16) for n, v in re.findall(r"#define (PI5_WDOG_\w+) (0x[0-9a-f]+)", header)}
        self.assertEqual(el2["PI5_WDOG_PA"], number("kPowerPhys") + number("kCountdown"))
        self.assertEqual(el2["PI5_WDOG_FULL"], number("kPassword") | 15 << 16)


if __name__ == "__main__":
    unittest.main()
