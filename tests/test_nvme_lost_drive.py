"""When the kernel panics after the drive that macOS started from is lost, and when it must not. The driver's own functions run
with a clock that only their sleeps move (nvme_lost_drive_driver.cpp); test_nvme_qemu.py loses a real driver's drive."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start):
    at = source.index(start)
    return source[at:source.index("\n}\n", at) + 3]


class TestNvmeLostDrive(unittest.TestCase):
    def run_driver(self, *changes):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = source_tree.nvme_driver()
        code = cut(nvme, "void lost_drive_thread(") + cut(nvme, "void panic_when_lost(")
        # The stand-ins for the ends of a thread throw.
        code = code.replace("void lost_drive_thread(void *) noexcept", "void lost_drive_thread(void *)")
        for old, new in changes:
            self.assertEqual(code.count(old), 1, old)
            code = code.replace(old, new)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_lost_drive.inc").write_text(code)
            exe = Path(tmp) / "driver"
            subprocess.run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-I", tmp,
                            TESTS / "nvme_lost_drive_driver.cpp", "-o", exe], check=True)
            return subprocess.run([exe], capture_output=True, text=True, timeout=60)

    def test_panic(self):
        done = self.run_driver()
        self.assertEqual(done.returncode, 0, done.stderr[-3000:])

    def test_mistakes_are_found(self):
        for old, new in (("kpi_get_system_inshutdown() == 0", "kpi_get_system_inshutdown() >= 0"),
                         ("__atomic_load_n(&g_has_root, __ATOMIC_ACQUIRE) && ", ""),
                         ("kpi_IOSleep(kMessagesMs)", "kpi_IOSleep(0u * kMessagesMs)"),
                         ("kMessagesMs = 5000u", "kMessagesMs = 7000u"),
                         ("    while (is_online())\n", "    if (is_online())\n"),
                         ("if (!has_root || ", "if ("),
                         ("__atomic_exchange_n(&g_lost_thread_started, true, __ATOMIC_ACQ_REL)", "false")):
            with self.subTest(old=old, new=new):
                self.assertNotEqual(self.run_driver((old, new)).returncode, 0)

    def test_the_pi_asks_where_root_is(self):
        entry = (KEXT / "malum_pi5_entry.cpp").read_text(encoding="utf-8")
        self.assertRegex(re.sub(r"\s+", " ", entry), re.escape(
            "nvme::panic_when_lost(status == 0 && rootNameSize && "
            "malum::bootdev::root_is_on(malum::nvme::registry_id(), rootName));"))


if __name__ == "__main__":
    unittest.main()
