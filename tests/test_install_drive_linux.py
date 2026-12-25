#!/usr/bin/env python3
"""Linux drive selection (lsblk) with fake lsblk trees and sysfs; nothing touches a real disk."""
from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import installer_fixtures as fx  # noqa: E402
import install_drive as drv  # noqa: E402


def no_disks(path: Path) -> set:
    return set()


class TestLinuxRules(unittest.TestCase):
    def setUp(self) -> None:
        os.environ.pop(drv.TEST_IMAGES_ENV, None)

    def listing(self, tree: dict, read=None, behind=no_disks, protect=()) -> tuple:
        drives, refused = drv.list_drives_linux(list(protect), tree, read or fx.fake_sysfs(), behind)
        return [d.name for d in drives], dict(refused)

    def test_only_usb_and_sd_cards_are_offered(self) -> None:
        names, refused = self.listing(fx.mixed_tree())
        self.assertEqual(names, ["sdb", "sdc", "mmcblk0"])  # sdc: the desktop mounted it when it was plugged in
        self.assertIn("mounted at /, /boot", refused["nvme0n1"])
        self.assertTrue(refused["nvme1n1"].startswith("internal NVMe disk"))
        self.assertEqual(refused["sda"], "not on a USB or SD bus (sata)")
        self.assertEqual(refused["sdd"], "smaller than 32 GB")
        self.assertIn("in use (crypt)", refused["sde"])
        self.assertEqual(refused["sdf"], "no medium")
        self.assertEqual(refused["sdg"], "read-only")
        self.assertEqual(refused["sdh"], "4096-byte sectors (512 needed)")
        self.assertEqual(refused["mmcblk1"], "built-in MMC storage, not an SD card")
        self.assertEqual(refused["loop0"], "loop device, not a drive")
        self.assertNotIn("sr0", refused)  # optical drives aren't listed at all

    def test_a_drive_that_someone_mounted_is_refused(self) -> None:
        for place in ("/mnt/stick", "/srv/backup", "/run/live/medium", "/opt/media/x", "[SWAP]"):
            tree = fx.mixed_tree()
            tree["blockdevices"][4]["children"].append(fx.part("sdc2", [place]))  # sdc1 is one of the desktop's
            names, refused = self.listing(tree)
            self.assertNotIn("sdc", names)
            self.assertEqual(refused["sdc"], f"mounted at {place}; unmount it first")

    def test_cards_sold_as_32_gb_are_offered(self) -> None:
        for size, offered in ((31_914_983_424, True), (30_908_350_464, True), (drv.MIN_BYTES, True),
                              (drv.MIN_BYTES - drv.SECTOR, False)):
            tree = {"blockdevices": [fx.lsblk_dev("sdb", size=size)]}
            names, refused = self.listing(tree)
            self.assertEqual((names, refused), (["sdb"], {}) if offered else ([], {"sdb": "smaller than 32 GB"}), size)

    def test_wsl_virtual_disks_are_all_refused(self) -> None:
        names, refused = self.listing(fx.WSL_TREE)
        self.assertEqual(names, [])
        self.assertEqual(refused["sda"], "not on a USB or SD bus (no transport)")
        self.assertIn("[SWAP]", refused["sdc"])
        self.assertIn("/mnt/build", refused["sdd"])

    def test_disk_behind_a_protected_path_is_refused(self) -> None:
        def behind(path: Path) -> set:
            return {"sdb"} if "cache" in str(path) else set()
        with tempfile.TemporaryDirectory() as tmp:
            cache = Path(tmp) / "cache"
            cache.mkdir()
            names, refused = self.listing(fx.mixed_tree(), behind=behind, protect=[cache / "not-yet"])
        self.assertNotIn("sdb", names)
        self.assertEqual(refused["sdb"], drv.PROTECTED)

    def test_root_disk_is_protected_even_unmounted_in_lsblk(self) -> None:
        names, refused = self.listing(fx.mixed_tree(), behind=lambda p: {"sdb"} if str(p) == "/" else set())
        self.assertEqual(refused["sdb"], drv.PROTECTED)

    def test_test_mode_offers_only_file_backed_loops(self) -> None:
        with tempfile.NamedTemporaryFile() as backing, mock.patch.dict(os.environ, {drv.TEST_IMAGES_ENV: "1"}):
            names, refused = self.listing(fx.mixed_tree(), read=fx.fake_sysfs(backing.name))
            self.assertEqual(names, ["loop0"])
            self.assertEqual(refused["sdb"], "not a loop device (test mode)")
            names, refused = self.listing(fx.mixed_tree(), read=fx.fake_sysfs("/nonexistent/file"))
            self.assertEqual(names, [])
            self.assertIn("without a backing file", refused["loop0"])

    def test_older_lsblk_strings_and_single_mountpoint(self) -> None:
        old = {"blockdevices": [{"name": "sdb", "type": "disk", "tran": "usb", "rm": "1", "ro": "0",
                                 "size": "64000000000", "log-sec": "512", "mountpoint": None,
                                 "children": [{"name": "sdb1", "type": "part", "mountpoint": "/mnt/x"}]},
                                {"name": "sdc", "type": "disk", "tran": "usb", "rm": "1", "ro": "0",
                                 "size": "64000000000", "log-sec": "512", "mountpoint": None}]}
        names, refused = self.listing(old)
        self.assertEqual(names, ["sdc"])
        self.assertIn("/mnt/x", refused["sdb"])

    def test_fingerprint_changes_with_the_device(self) -> None:
        a = fx.lsblk_dev("sdb")
        b = dict(a, serial="OTHER")
        self.assertNotEqual(drv.fingerprint_linux(a, fx.fake_sysfs()), drv.fingerprint_linux(b, fx.fake_sysfs()))
        self.assertEqual(drv.fingerprint_linux(a, fx.fake_sysfs()), drv.fingerprint_linux(dict(a), fx.fake_sysfs()))

    def test_find_rejects_a_swapped_drive(self) -> None:
        tree = fx.mixed_tree()
        with mock.patch.object(drv, "host", return_value="linux"), \
                mock.patch.object(drv, "lsblk", lambda: tree), mock.patch.object(drv, "disks_behind", no_disks), \
                mock.patch.object(drv, "sysfs", fx.fake_sysfs()):
            d = next(x for x in drv.drives([])[0] if x.name == "sdb")
            self.assertEqual(drv.find("sdb", d.size, d.fingerprint, []), d)
            tree["blockdevices"][3]["serial"] = "swapped"
            with self.assertRaises(drv.DriveError) as caught:
                drv.find("sdb", d.size, d.fingerprint, [])
            self.assertEqual(caught.exception.code, 10)
            self.assertIn("different disk", str(caught.exception))
            with self.assertRaisesRegex(drv.DriveError, "not connected"):
                drv.find("sdz", d.size, d.fingerprint, [])


class TestDisksBehind(unittest.TestCase):
    def test_partition_and_device_mapper_resolve_to_disks(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            sys_root = Path(tmp)
            sdb = sys_root / "devices/usb/block/sdb"
            (sdb / "sdb1").mkdir(parents=True)
            (sdb / "sdb1/partition").write_text("1")
            dm = sys_root / "devices/virtual/block/dm-0"
            (dm / "slaves").mkdir(parents=True)
            (dm / "slaves/sdb1").symlink_to(sdb / "sdb1")
            (sys_root / "dev/block").mkdir(parents=True)
            st = os.stat(tmp)
            node = sys_root / "dev/block" / f"{os.major(st.st_dev)}:{os.minor(st.st_dev)}"
            node.symlink_to(dm)
            self.assertEqual(drv.disks_behind(Path(tmp), sys_root), {"sdb"})
            node.unlink()
            node.symlink_to(sdb / "sdb1")
            self.assertEqual(drv.disks_behind(Path(tmp), sys_root), {"sdb"})
            node.unlink()
            self.assertEqual(drv.disks_behind(Path(tmp), sys_root), set())


class TestNames(unittest.TestCase):
    def test_normalize(self) -> None:
        with mock.patch.object(drv, "host", return_value="darwin"):
            self.assertEqual(drv.normalize("/dev/rdisk4"), "disk4")
            self.assertEqual(drv.device_path("disk4"), "/dev/rdisk4")
        with mock.patch.object(drv, "host", return_value="linux"):
            self.assertEqual(drv.normalize("/dev/sdb"), "sdb")
            self.assertEqual(drv.device_path("sdb"), "/dev/sdb")

    def test_drives_dispatches_on_the_host(self) -> None:
        with mock.patch.object(drv, "host", return_value="darwin"), \
                mock.patch.object(drv, "list_drives", return_value=(["mac"], [])):
            self.assertEqual(drv.drives([])[0], ["mac"])
        with mock.patch.object(drv, "host", return_value="freebsd"), self.assertRaises(drv.DriveError) as caught:
            drv.drives([])
        self.assertEqual(caught.exception.code, 3)


if __name__ == "__main__":
    unittest.main()
