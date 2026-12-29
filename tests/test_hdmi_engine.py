"""What the HDMI engine (hdmi_kms_bcm2712.cpp) leaves in the registers, and the frame rate that comes of it."""
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]
FULL_HD, UHD = ("1920x1080", "148500000"), ("3840x2160", "594000000")
SDR, HDR, HDR_TEN_BITS = ("0", "0"), ("138", "0"), ("138", "1")
BGRA8888, BGRX1010102 = 7, 16


class TestHdmiEngine(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        source = (ROOT / "drivers/bcm2712/hdmi_kms_bcm2712.cpp").read_text(encoding="utf-8")
        for kernel_only, host in (('#include "vma2_kpi.hpp"\n', ""), ('"dsb sy"', '""')):
            assert source.count(kernel_only) == 1, kernel_only
            source = source.replace(kernel_only, host)
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        (Path(work.name) / "hdmi_engine.inc").write_text(source, encoding="utf-8")
        cls.exe = Path(work.name) / "hdmi_engine"
        subprocess.run(["clang++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                        "-I", work.name, ROOT / "tests/drivers/hdmi_engine_driver.cpp", "-o", cls.exe], check=True)

    def set_modes(self, *modes: tuple) -> tuple[list, str]:
        arguments = [word for mode in modes for part in mode for word in part]
        out = subprocess.run([self.exe, *arguments], check=True, capture_output=True, text=True).stdout.splitlines()
        results = [{k: int(v) for k, v in (word.split("=") for word in line.split())} for line in out[:len(modes)]]
        return results, "\n".join(out[len(modes):])

    def check_rate(self, result: dict) -> None:
        self.assertAlmostEqual(result["frames_mhz"], 60000, delta=10)
        self.assertLess(result["clock_error_us"], 100)

    def test_frames_leave_at_the_refresh_rate(self) -> None:
        for size in (FULL_HD, UHD):
            for signal in (SDR, HDR):
                with self.subTest(size=size, signal=signal):
                    (result,), _ = self.set_modes((size, signal))
                    self.check_rate(result)
                    self.assertEqual(result["deep_color"] & 0xF, 0)
                    self.assertEqual(result["scrambled"], int(size == UHD))

    def test_hdr_is_announced_at_8_bits(self) -> None:
        (sdr, hdr), _ = self.set_modes((FULL_HD, SDR), (FULL_HD, HDR))
        self.assertEqual((sdr["pixels"], hdr["pixels"]), (BGRA8888, BGRX1010102))
        self.assertEqual((sdr["packets"] >> 7 & 1, hdr["packets"] >> 7 & 1), (0, 1))

    def test_ten_bits_reach_the_registers(self) -> None:
        (ten, sdr), _ = self.set_modes((FULL_HD, HDR_TEN_BITS), (FULL_HD, SDR))
        self.check_rate(ten)
        self.assertEqual((ten["deep_color"], ten["gcp_word"]), (0x205, 0x510))
        self.assertEqual((sdr["deep_color"], sdr["gcp_word"]), (0x200, 0x010))  # and leave them again
        self.assertEqual((ten["gcp_config"], sdr["gcp_config"]), (1 << 31, 1 << 31))

    def test_ten_bits_that_do_not_fit_are_refused(self) -> None:
        (result,), _ = self.set_modes((UHD, HDR_TEN_BITS))
        self.assertEqual(result, {"ok": 0})

    def test_log_tells_what_the_registers_hold(self) -> None:
        _, log = self.set_modes((FULL_HD, HDR), (FULL_HD, HDR_TEN_BITS))
        said = [line.split(": ", 1)[1] for line in log.splitlines() if "bits per color" in line]
        self.assertEqual(said, [
            "asked for 8 bits per color, link 148500 kHz, deep color 0x00000200, control packet 0x80000000 0x00000010",
            "asked for 10 bits per color, link 185625 kHz, deep color 0x00000205, control packet 0x80000000 0x00000510",
        ])


if __name__ == "__main__":
    unittest.main()
