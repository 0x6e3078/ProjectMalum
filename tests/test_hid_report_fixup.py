"""Host tests for the keyboard report-descriptor Logical Maximum fixup (hid_report_fixup.hpp)."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

KEXT = Path(__file__).resolve().parents[1] / "malum-kext"

DRIVER = r"""
#include "hid_report_fixup.hpp"
#include <cstdio>
#include <cstring>
/* stdin: one hex descriptor per line, then a space and the buffer capacity. stdout: result per line. */
int main() {
    char line[4096];
    while (std::fgets(line, sizeof line, stdin)) {
        uint8_t buf[600] = {};
        unsigned cap = 0, n = 0;
        char *sp = std::strchr(line, ' ');
        if (!sp) return 2;
        *sp = 0;
        std::sscanf(sp + 1, "%u", &cap);
        for (char *p = line; p[0] && p[1] && n < sizeof buf; p += 2) {
            unsigned b;
            std::sscanf(p, "%2x", &b);
            buf[n++] = static_cast<uint8_t>(b);
        }
        uint16_t len = static_cast<uint16_t>(n);
        const bool changed = ravyn::hid::fix_keyboard_logical_max(buf, len, static_cast<uint16_t>(cap));
        std::printf("%d ", changed ? 1 : 0);
        for (unsigned i = 0; i < len; ++i) std::printf("%02x", buf[i]);
        std::printf("\n");
    }
    return 0;
}
"""

# A full boot-keyboard descriptor whose key array has the 1-byte Logical Maximum 25 e7 but a 2-byte
# Usage Maximum (2a e7 00): outside the exact pattern, so it is left alone.
GADGET = bytes.fromhex(
    "05010906a101050719e029e71500250175019508810295017508810195057501050819012905910295017503910195067508"
    "150025e7050719002ae7008100c0"
)


class HidReportFixup(unittest.TestCase):
    exe: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler")
        cls._tmp = tempfile.TemporaryDirectory()
        src = Path(cls._tmp.name) / "driver.cpp"
        src.write_text(DRIVER)
        cls.exe = Path(cls._tmp.name) / "driver"
        base = [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", str(KEXT), str(src), "-o", str(cls.exe)]
        if subprocess.run(base + ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"],
                          capture_output=True).returncode != 0:
            subprocess.run(base, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def fix(self, cases: list[tuple[bytes, int]]) -> list[tuple[bool, bytes]]:
        data = "".join(f"{d.hex()} {cap}\n" for d, cap in cases)
        out = subprocess.run([str(self.exe)], input=data, capture_output=True, text=True, check=True).stdout
        res = []
        for line in out.splitlines():
            flag, _, hexd = line.partition(" ")
            res.append((flag == "1", bytes.fromhex(hexd)))
        return res

    def test_pattern(self) -> None:
        bad = bytes.fromhex("150025e70507190029e7")
        [(changed, out)] = self.fix([(b"\xa1\x01" + bad + b"\x81\x00\xc0", 64)])
        self.assertTrue(changed)
        self.assertEqual(out.hex(), "a101150026e7000507190029e78100c0")

    def test_every_high_maximum_and_none_below(self) -> None:
        cases = [(bytes([0x15, 0, 0x25, m, 0x05, 0x07, 0x19, 0, 0x29, m, 0xC0]), 64) for m in range(256)]
        for m, (changed, out) in enumerate(self.fix(cases)):
            with self.subTest(maximum=m):
                self.assertEqual(changed, m >= 0x80)
                if changed:
                    self.assertEqual(out, bytes([0x15, 0, 0x26, m, 0, 0x05, 0x07, 0x19, 0, 0x29, m, 0xC0]))
                else:
                    self.assertEqual(out, cases[m][0])

    def test_leaves_other_descriptors_alone(self) -> None:
        near = [
            bytes.fromhex("150025e7050719002965"),  # Usage Maximum differs
            bytes.fromhex("150125e70507190029e7"),  # Logical Minimum 1
            bytes.fromhex("150025e70508190029e7"),  # LED page, not keyboard
            bytes.fromhex("15002665000507190029"),  # already 2-byte
        ]
        results = self.fix([(d, 64) for d in near] + [(GADGET, 512)])
        for d, (changed, out) in zip(near, results):
            self.assertFalse(changed, d.hex())
            self.assertEqual(out, d)
        self.assertFalse(results[-1][0])  # this gadget already uses 2-byte Usage Maximum 2a e7 00

    def test_capacity(self) -> None:
        d = bytes.fromhex("150025e70507190029e7")
        [(full, out_full), (room, out_room), (short, _)] = self.fix([(d, len(d)), (d, len(d) + 1), (d[:9], 64)])
        self.assertFalse(full)
        self.assertEqual(out_full, d)
        self.assertTrue(room)
        self.assertEqual(len(out_room), len(d) + 1)
        self.assertFalse(short)


if __name__ == "__main__":
    unittest.main()
