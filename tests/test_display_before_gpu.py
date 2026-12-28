"""The display registers before the GPU is up: the second output still has to be published (display_bcm2712.cpp)."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]
FUNCTIONS = ("dual_displays_published", "register_dual_boot_display", "enable_dual_presentation")


class TestDisplayBeforeGpu(unittest.TestCase):
    def test_second_output_does_not_wait_for_the_gpu(self) -> None:
        source = (ROOT / "drivers/bcm2712/display_bcm2712.cpp").read_text(encoding="utf-8")
        parts = []
        for name in FUNCTIONS:
            m = re.search(rf"^(?:void|bool|IOReturn) {name}\([^;{{]*?\) noexcept \{{\n.*?^\}}\n", source, re.M | re.S)
            self.assertIsNotNone(m, name)
            parts.append(m.group(0))
        with tempfile.TemporaryDirectory() as work:
            (Path(work) / "display_before_gpu.inc").write_text("\n".join(parts), encoding="utf-8")
            exe = Path(work) / "display_before_gpu"
            subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                            "-I", work, ROOT / "tests/drivers/display_before_gpu_driver.cpp", "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
