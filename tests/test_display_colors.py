"""Which color signals macOS gets for each resolution of an HDR10 monitor (display_bcm2712.cpp)."""
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = Path(__file__).resolve().parents[1]


def cut(source: str, start: str) -> str:
    m = re.search(rf"^{start}.*?^\}};?\n", source, re.M | re.S)
    if not m:
        raise AssertionError(start)
    return m.group(0)


class TestDisplayColors(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        source = (ROOT / "drivers/bcm2712/display_bcm2712.cpp").read_text(encoding="utf-8")
        option = re.search(r"^    const char \*const sources\[\] = [^\n]*\n    for \(const char \*args : sources\)\n"
                           r"[^\n]*\"malum_hdr=\"[^\n]*\{\n.*?^        \}\n", source, re.M | re.S)
        defaults = re.findall(r"^bool g_hdr\w* = \w+;", source, re.M)
        assert option and len(defaults) == 2
        parts = [*defaults, "void read_option() noexcept {\n" + option.group(0) + "}\n",
                 *re.findall(r"^inline constexpr uint32_t kColorId\w+ = \d+u;$", source, re.M),
                 cut(source, r"void set_hdr\("), cut(source, r"uint8_t hdr_peak\("),
                 cut(source, r"uint32_t u32_to_f32_bits\("),
                 cut(source, r"\[\[gnu::cold\]\] void publish_brightness_caps\("),
                 cut(source, r"\[\[gnu::cold, clang::minsize\]\] void publish_iomfb_display_attributes\(")]
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        folder = Path(work.name)
        (folder / "display_colors_mode.inc").write_text(cut(source, r"struct DisplayModeEntry \{"), encoding="utf-8")
        (folder / "display_colors.inc").write_text("\n".join(parts), encoding="utf-8")
        cls.exe = folder / "display_colors"
        subprocess.run(["clang++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                        "-I", work.name, ROOT / "tests/drivers/display_colors_driver.cpp", "-o", cls.exe], check=True)

    def check(self, expected: str, boot_args: str, cmdline: str) -> None:
        with self.subTest(boot_args=boot_args, cmdline=cmdline):
            subprocess.run([self.exe, expected, boot_args, cmdline], check=True)

    def test_sdr_is_the_only_signal(self) -> None:
        self.check("sdr", "", "")
        for value in ("0", "2", "", "12"):
            self.check("sdr", f"-v malum_hdr={value}", "")
            self.check("sdr", "", f"malum_hdr={value} root=x")
        for value in ("1", "3"):
            self.check("sdr", f"malum_hdr={value}", "malum_hdr=2")

    def test_offered_hdr_keeps_sdr_beside_it(self) -> None:
        self.check("hdr", "malum_hdr=1", "")
        self.check("hdr", "", "root=x malum_hdr=1")
        self.check("hdr", "malum_hdr=2", "malum_hdr=1")
        self.check("hdr", "malum_hdr=3", "malum_hdr=1")

    def test_ten_bits_only_where_they_fit(self) -> None:
        self.check("hdr10bit", "malum_hdr=3", "")
        self.check("hdr10bit", "malum_hdr=1", "malum_hdr=3")


if __name__ == "__main__":
    unittest.main()
