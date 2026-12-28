"""Hygiene tests: kext boot-arg documentation sync and malum_pack.py CLI parsing."""

import importlib.util
import re
import sys
import unittest
from pathlib import Path

import source_tree

REPO_ROOT = Path(__file__).resolve().parents[1]
KEXT_DIR = source_tree.KEXT
PACK_PATH = REPO_ROOT / "boards/raspberry-pi-5/boot/malum_pack.py"


def _load_malum_pack():
    if str(PACK_PATH.parent) not in sys.path:
        sys.path.insert(0, str(PACK_PATH.parent))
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

        readme = (REPO_ROOT / "drivers/README.md").read_text(encoding="utf-8")
        table_keys = set(re.findall(r"^\|\s*`([a-zA-Z0-9_]+)`\s*\|", readme, flags=re.MULTILINE))
        missing = sorted(used_keys - table_keys)
        self.assertEqual(missing, [], f"Boot-args missing from drivers/README.md table: {missing}")


class TestMalumPackCli(unittest.TestCase):
    def test_defaults(self):
        mod = _load_malum_pack()
        args = mod.build_parser().parse_args([])
        self.assertEqual(args.cpus, 4)
        self.assertTrue(args.keep_rtc)
        self.assertIsNone(args.mem_gb)
        self.assertEqual(args.console, "rp1")
        self.assertEqual(args.extra_args, "malum_pi5=1")
        self.assertFalse(args.with_ramdisk)
        self.assertFalse(args.el2_ramdisk_check)
        self.assertFalse(args.deploy_tftp)
        self.assertIsNone(args.bt_hcd)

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
                "malum_pi5=1 malum_sd_bench=0",
            ]
        )
        self.assertEqual(args.cpus, 2)
        self.assertEqual(args.mem_gb, 3)
        self.assertEqual(args.console, "debug")
        self.assertEqual(args.root_dev, "disk0s3")
        self.assertTrue(args.with_ramdisk)
        self.assertTrue(args.el2_ramdisk_check)
        self.assertEqual(args.extra_args, "malum_pi5=1 malum_sd_bench=0")


class TestPlatformProfilesAndPacker(unittest.TestCase):
    def test_config_profiles_exist(self):
        for name in ("cm5-nvme.txt", "pi5-usb.txt"):
            p = REPO_ROOT / "boards/raspberry-pi-5/config" / name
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
        self.assertIn('struct.pack("<18I", *(x for n in range(160, 169) for x in (n, 0)))', src)

    def test_packer_bluetooth_hcd_helper(self):
        import struct
        import tempfile
        import zlib

        mod = _load_malum_pack()
        rf = mod.radio_firmware
        with tempfile.TemporaryDirectory() as td:
            hcd = Path(td) / "BCM4345C0.hcd"
            sample = b"\x01\x02\x03\x04\x05\x06\x07\x08\x09"
            hcd.write_bytes(sample)
            payload, desc = mod.load_bluetooth_hcd(hcd)
            self.assertEqual(payload, sample)
            pa, size, crc, reserved = struct.unpack("<QQII", desc)
            self.assertEqual(pa, rf.BT_HCD_PA)
            self.assertEqual(size, len(sample))
            self.assertEqual(crc, zlib.crc32(sample) & 0xFFFFFFFF)
            self.assertEqual(reserved, 0)

            args = mod.build_parser().parse_args(["--bt-hcd", str(hcd)])
            self.assertEqual(args.bt_hcd, hcd)

            empty = Path(td) / "empty.hcd"
            empty.write_bytes(b"")
            with self.assertRaises(ValueError):
                mod.load_bluetooth_hcd(empty)

            huge = Path(td) / "huge.hcd"
            huge.write_bytes(b"\x00" * (rf.RADIO_FW_LIMIT - rf.BT_HCD_PA + 1))
            with self.assertRaises(ValueError):
                mod.load_bluetooth_hcd(huge)


if __name__ == "__main__":
    unittest.main()
