"""The activity LED and the SD card's supply share a GPIO register: both must use the shared lock."""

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


class TestSharedPins(unittest.TestCase):
    def test_led_keeps_sd_rails(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        pins = (KEXT / "radio_pins.cpp").read_text()
        sd = (KEXT / "sdhci_bcm2712.cpp").read_text()
        led = (KEXT / "led_bcm2712.cpp").read_text()
        constants = re.findall(r"^inline constexpr uint32_t kPin(?:Io1v8|VccEn)\s.*\n", sd, re.M)
        self.assertEqual(len(constants), 2)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "radio_pins.inc").write_text(
                cut(pins, "IOSimpleLock *g_lock", "\n") + cut(pins, "void init_pins(")
                + cut(pins, "uint32_t update_pins("))
            (Path(tmp) / "shared_pins.inc").write_text(
                "".join(constants) + cut(led, "void drive(") + cut(sd, "void gio_set_sd_rails("))
            exe = Path(tmp) / "shared_pins_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp, *KEXT.includes,
                 TESTS / "shared_pins_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_lock_exists_before_the_threads(self):
        entry = (KEXT / "malum_pi5_entry.cpp").read_text()
        self.assertEqual(entry.count("radio::init_pins()"), 1)
        self.assertLess(entry.index("radio::init_pins()"), entry.index("sdhci::register_service()"))


if __name__ == "__main__":
    unittest.main()
