"""Hygiene tests: kext boot-arg documentation sync and malum_pack.py CLI parsing."""

import importlib.util
import re
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
KEXT_DIR = REPO_ROOT / "malum-kext"
PACK_PATH = REPO_ROOT / "malum-xlate" / "malum_pack.py"


def _load_malum_pack():
    spec = importlib.util.spec_from_file_location("malum_pack_cli", PACK_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestBootArgDocs(unittest.TestCase):
    def test_every_boot_arg_appears_in_kext_readme_table(self):
        pat = re.compile(r'kpi_PE_parse_boot_argn\s*\(\s*"([^"]+)"')
        used_keys = set()
        for src in sorted(KEXT_DIR.glob("*.[ch]pp")):
            used_keys.update(pat.findall(src.read_text(encoding="utf-8")))
        self.assertTrue(used_keys, "expected at least one kpi_PE_parse_boot_argn call")

        readme = (KEXT_DIR / "README.md").read_text(encoding="utf-8")
        table_keys = set(re.findall(r"^\|\s*`([a-zA-Z0-9_]+)`\s*\|", readme, flags=re.MULTILINE))
        missing = sorted(used_keys - table_keys)
        self.assertEqual(missing, [], f"Boot-args missing from malum-kext/README.md table: {missing}")


class TestMalumPackCli(unittest.TestCase):
    def test_defaults(self):
        mod = _load_malum_pack()
        args = mod.build_parser().parse_args([])
        self.assertEqual(args.cpus, 4)
        self.assertTrue(args.keep_rtc)
        self.assertEqual(args.mem_gb, 7)
        self.assertEqual(args.console, "rp1")
        self.assertEqual(args.extra_args, "ravyn_pi5=1")
        self.assertFalse(args.with_ramdisk)
        self.assertFalse(args.el2_ramdisk_check)
        self.assertFalse(args.deploy_tftp)

    def test_keep_rtc_boolean_optional(self):
        mod = _load_malum_pack()
        p = mod.build_parser()
        self.assertTrue(p.parse_args([]).keep_rtc)
        self.assertTrue(p.parse_args(["--keep-rtc"]).keep_rtc)
        self.assertFalse(p.parse_args(["--no-keep-rtc"]).keep_rtc)

    def test_custom_options(self):
        mod = _load_malum_pack()
        args = mod.build_parser().parse_args(
            [
                "--cpus",
                "2",
                "--mem-gb",
                "3",
                "--console",
                "debug",
                "--root-dev",
                "disk0s3",
                "--with-ramdisk",
                "--el2-ramdisk-check",
                "--extra-args",
                "ravyn_pi5=1 malum_sd_bench=0",
            ]
        )
        self.assertEqual(args.cpus, 2)
        self.assertEqual(args.mem_gb, 3)
        self.assertEqual(args.console, "debug")
        self.assertEqual(args.root_dev, "disk0s3")
        self.assertTrue(args.with_ramdisk)
        self.assertTrue(args.el2_ramdisk_check)
        self.assertEqual(args.extra_args, "ravyn_pi5=1 malum_sd_bench=0")


class TestPlatformProfilesAndPacker(unittest.TestCase):
    def test_config_profiles_exist(self):
        for name in ("cm5-nvme.txt", "pi5-usb.txt"):
            p = REPO_ROOT / "config" / name
            self.assertTrue(p.is_file(), f"missing config profile: {p}")
            text = p.read_text(encoding="utf-8")
            self.assertIn("kernel=kernel_2712.img", text)
            self.assertIn("arm_64bit=1", text)

    def test_packer_reserves_firmware_fdt_and_dram_type(self):
        src = PACK_PATH.read_text(encoding="utf-8")
        self.assertIn('"dram-type"', src)
        self.assertIn('"firmware-fdt"', src)
        self.assertIn("serialize_indexed()", src)
        self.assertIn("mov     x17, x0", src)

    def test_packer_defines_rp1_msi_node(self):
        src = PACK_PATH.read_text(encoding="utf-8")
        self.assertIn("/device-tree/arm-io/rp1-msi", src)
        self.assertIn("brcm,bcm2712-mip", src)
        self.assertIn("160, 0, 161, 0, 162, 0, 163, 0, 164, 0, 165, 0", src)


if __name__ == "__main__":
    unittest.main()
