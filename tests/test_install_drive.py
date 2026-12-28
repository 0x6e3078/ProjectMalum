#!/usr/bin/env python3
"""Tests for core/installer/install_drive.py with fake diskutil output and temporary files only."""
from __future__ import annotations

import errno
import os
import struct
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import install_drive as drv  # noqa: E402
import install_events as events  # noqa: E402

GB = 1_000_000_000
USB = {"DeviceIdentifier": "disk4", "WholeDisk": True, "VirtualOrPhysical": "Physical", "Internal": False,
       "BusProtocol": "USB", "WritableMedia": True, "DeviceBlockSize": 512, "TotalSize": 64 * GB,
       "MediaName": "SanDisk Extreme", "RemovableMedia": True, "Ejectable": True}


def info(**changes) -> dict:
    return {**USB, **changes}


class FakeDiskutil:
    """diskutil list/info -plist for an internal SSD (disk0, running macOS), a USB stick (disk4),
    a built-in SD card (disk5), an attached disk image (disk6) and a small USB stick (disk7)."""

    def __init__(self) -> None:
        self.disks = {
            "disk0": info(DeviceIdentifier="disk0", Internal=True, BusProtocol="Apple Fabric", MediaName="APPLE SSD",
                          RemovableMedia=False, Ejectable=False, OSInternalMedia=True, TotalSize=500 * GB),
            "disk4": info(),
            "disk5": info(DeviceIdentifier="disk5", Internal=True, BusProtocol="Secure Digital",
                          OSInternalMedia=False, MediaName="SD Card Reader", TotalSize=128 * GB),
            "disk6": info(DeviceIdentifier="disk6", BusProtocol="Disk Image", VirtualOrPhysical="Virtual",
                          MediaName="Disk Image"),
            "disk7": info(DeviceIdentifier="disk7", TotalSize=16 * GB),
        }
        self.mounts = {"/": {"APFSPhysicalStores": [{"APFSPhysicalStore": "disk0s2"}]}}

    def __call__(self, *args: str) -> dict:
        if args == ("list", "-plist"):
            items = [{"DeviceIdentifier": n, "Partitions": [{"DeviceIdentifier": n + "s1", "VolumeName": "OLD"}]}
                     for n in self.disks]
            items.append({"DeviceIdentifier": "disk3", "APFSPhysicalStores": [{"DeviceIdentifier": "disk0s2"}]})
            return {"AllDisksAndPartitions": items}
        if args[:2] == ("info", "-plist"):
            if args[2] in self.disks:
                return self.disks[args[2]]
            if args[2] in self.mounts:
                return self.mounts[args[2]]
            return self.mounts["/"]
        raise AssertionError(args)


class TestEligible(unittest.TestCase):
    def test_external_usb_and_builtin_sd_card_qualify(self) -> None:
        self.assertIsNone(drv.eligible(info(), "disk4", set()))
        sd = info(Internal=True, BusProtocol="Secure Digital", OSInternalMedia=False)
        self.assertIsNone(drv.eligible(sd, "disk4", set()))

    def test_refusals(self) -> None:
        cases = {
            "internal disk": info(Internal=True),
            "not a physical disk": info(VirtualOrPhysical="Virtual"),
            "read-only": info(WritableMedia=False),
            "4096-byte sectors (512 needed)": info(DeviceBlockSize=4096),
            "smaller than 32 GB": info(TotalSize=drv.MIN_BYTES - drv.SECTOR),
            "not a whole disk": info(WholeDisk=False),
        }
        for reason, disk in cases.items():
            self.assertEqual(drv.eligible(disk, "disk4", set()), reason)
        self.assertEqual(drv.eligible(info(), "disk4", {"disk4"}), "holds the running system or a source file")
        self.assertEqual(drv.eligible(info(BusProtocol="Disk Image"), "disk4", set()), "not a physical disk")
        self.assertEqual(drv.eligible(info(DeviceIdentifier="disk4s1"), "disk4s1", set()), "not a whole disk")
        # An internal SD reader whose card is the OS medium is still internal.
        sd_os = info(Internal=True, BusProtocol="Secure Digital", OSInternalMedia=True)
        self.assertEqual(drv.eligible(sd_os, "disk4", set()), "internal disk")

    def test_cards_sold_as_32_gb_qualify(self) -> None:
        for size in (31_914_983_424, 30_908_350_464, drv.MIN_BYTES):  # two real cards, and the limit itself
            self.assertIsNone(drv.eligible(info(TotalSize=size), "disk4", set()), size)
        self.assertEqual(drv.eligible(info(TotalSize=16 * GB), "disk4", set()), "smaller than 32 GB")

    def test_missing_internal_flag_counts_as_internal(self) -> None:
        # Fail closed if diskutil leaves Internal out. From Sven Guenther's PR #33 (1860236).
        disk = info()
        del disk["Internal"]
        self.assertEqual(drv.eligible(disk, "disk4", set()), "internal disk")

    def test_image_test_mode_accepts_only_disk_images(self) -> None:
        self.assertEqual(drv.eligible(info(), "disk4", set(), images_only=True), "not a disk image (test mode)")
        image = info(BusProtocol="Disk Image", VirtualOrPhysical="Virtual")
        self.assertIsNone(drv.eligible(image, "disk4", set(), images_only=True))


class TestListDrives(unittest.TestCase):
    def setUp(self) -> None:
        self.fake = FakeDiskutil()
        os.environ.pop(drv.TEST_IMAGES_ENV, None)

    def test_offers_only_removable_drives_and_explains_the_rest(self) -> None:
        drives, refused = drv.list_drives([], self.fake)
        self.assertEqual([d.name for d in drives], ["disk4", "disk5"])
        self.assertEqual(drives[0].model, "SanDisk Extreme")
        self.assertEqual(drives[0].volumes, ("OLD",))
        self.assertIn("64.0 GB", drives[0].label)
        self.assertEqual(dict(refused), {"disk0": "holds the running system or a source file",
                                         "disk6": "not a physical disk", "disk7": "smaller than 32 GB"})

    def test_protects_the_disk_behind_a_source_path(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            self.fake.mounts[str(Path(tmp).resolve())] = {"ParentWholeDisk": "disk4"}
            with mock.patch.object(drv, "volume_device", str):
                drives, refused = drv.list_drives([Path(tmp) / "not-yet/ipsw"], self.fake)
        self.assertEqual([d.name for d in drives], ["disk5"])
        self.assertEqual(dict(refused)["disk4"], "holds the running system or a source file")

    def test_protects_a_second_drive_that_the_running_system_uses(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            names = ("Hardware", "VM", "home", "odd")
            for name in names:
                (Path(tmp) / name).mkdir()
            self.fake.mounts[f"{tmp}/Hardware"] = {"APFSPhysicalStores": [{"APFSPhysicalStore": "disk4s5"}]}
            self.fake.mounts[f"{tmp}/home"] = {"ParentWholeDisk": "disk5"}
            self.fake.mounts[f"{tmp}/odd"] = {}
            with mock.patch.object(drv, "SYSTEM_VOLUMES", Path(tmp)), \
                    mock.patch.object(Path, "is_mount", lambda p: p.name != "home"):
                drives, refused = drv.list_drives([], self.fake)
        self.assertEqual([d.name for d in drives], ["disk5"])
        self.assertEqual(dict(refused)["disk4"], "holds the running system or a source file")

    def test_test_mode_lists_only_images(self) -> None:
        with mock.patch.dict(os.environ, {drv.TEST_IMAGES_ENV: "1"}):
            drives, _ = drv.list_drives([], self.fake)
        self.assertEqual([d.name for d in drives], ["disk6"])

    def test_find_rejects_a_changed_disk(self) -> None:
        d = drv.list_drives([], self.fake)[0][0]
        self.assertEqual(drv.find("disk4", d.size, d.fingerprint, [], self.fake), d)
        self.fake.disks["disk4"] = info(MediaName="Other Stick")
        with self.assertRaisesRegex(drv.DriveError, "different disk"):
            drv.find("disk4", d.size, d.fingerprint, [], self.fake)
        with self.assertRaisesRegex(drv.DriveError, "smaller than 32 GB"):
            drv.find("disk7", d.size, d.fingerprint, [], self.fake)
        with self.assertRaisesRegex(drv.DriveError, "not connected"):
            drv.find("disk9", d.size, d.fingerprint, [], self.fake)

    def test_unknown_backing_store_is_an_error(self) -> None:
        with self.assertRaises(drv.DriveError):
            drv.backing({"APFSPhysicalStores": [{"APFSPhysicalStore": "../../x"}]})
        with self.assertRaises(drv.DriveError):
            drv.backing({})


class TestRemovableVolumeQuestion(unittest.TestCase):
    """What macOS answers was measured on 26.6.2: EPERM after "Don't Allow", EACCES after "Allow"."""

    TERMINAL = {"__CFBundleIdentifier": "com.apple.Terminal"}

    def refusal(self, answer, system: str = "darwin"):
        with mock.patch.object(drv, "host", return_value=system), \
                mock.patch.object(drv.os, "open", side_effect=answer) as opened, mock.patch.object(drv.os, "close"):
            return drv.refusal("disk4"), opened

    def test_only_eperm_is_a_refusal(self) -> None:
        for code in (errno.EACCES, errno.EBUSY, errno.ENXIO, errno.ENOENT):
            self.assertIsNone(self.refusal(OSError(code, os.strerror(code)))[0], code)
        self.assertIsNone(self.refusal([7])[0])
        words, opened = self.refusal(OSError(errno.EPERM, "Operation not permitted"))
        self.assertEqual(words, "Operation not permitted")
        path, flags = opened.call_args[0]
        self.assertEqual(path, "/dev/rdisk4")
        self.assertFalse(flags & (os.O_WRONLY | os.O_RDWR | os.O_CREAT | os.O_TRUNC))

    def test_linux_has_no_such_question(self) -> None:
        words, opened = self.refusal(OSError(errno.EPERM, "Operation not permitted"), "linux")
        self.assertIsNone(words)
        opened.assert_not_called()

    def test_the_app_that_macos_asks_about(self) -> None:
        self.assertEqual(drv.asking_app(self.TERMINAL), ("com.apple.Terminal", "Terminal"))
        self.assertEqual(drv.asking_app({"__CFBundleIdentifier": "com.googlecode.iterm2"})[1], "iTerm")
        self.assertEqual(drv.asking_app({"__CFBundleIdentifier": "org.example.my-term"}), ("org.example.my-term", None))
        for bad in ("", "Terminal", "com.x; rm -rf ~", "com.x\n", "$(id).com", "a." * 90 + "b", "-x", "com..x"):
            self.assertEqual(drv.asking_app({"__CFBundleIdentifier": bad}), (None, None), bad)
        self.assertEqual(drv.asking_app({**self.TERMINAL, "SSH_CONNECTION": "x"}), (None, None))
        self.assertIn("whether iTerm may", drv.question_note({"__CFBundleIdentifier": "com.googlecode.iterm2"}))
        self.assertIn("whether your terminal app may", drv.question_note({}))

    def test_the_message_names_the_way_out(self) -> None:
        for env, wanted in ((self.TERMINAL, "tccutil reset SystemPolicyRemovableVolumes com.apple.Terminal "),
                            ({"__CFBundleIdentifier": "org.example.t"}, "RemovableVolumes org.example.t "),
                            ({}, "Full Disk Access")):
            with mock.patch.dict(os.environ, env, clear=True), \
                    mock.patch.object(drv, "refusal", return_value="Operation not permitted"), \
                    self.assertRaises(events.InstallError) as caught:
                drv.check_access("disk4")
            self.assertIn(wanted, caught.exception.hint)
            self.assertIn("Most likely", str(caught.exception))
            self.assertIn("The system says: Operation not permitted", str(caught.exception))
            self.assertEqual("tccutil" in caught.exception.hint, bool(env))
        with mock.patch.object(drv, "refusal", return_value=None):
            drv.check_access("disk4")


def gpt_image(path: Path, size: int, parts: list) -> None:
    """A sparse file with a valid GPT; parts are (type, first_lba, last_lba)."""
    sectors = size // 512
    table = bytearray(128 * 128)
    for i, (kind, first, last) in enumerate(parts):
        struct.pack_into("<16s16sQQQ72s", table, i * 128, uuid.UUID(kind).bytes_le, uuid.uuid4().bytes_le,
                         first, last, 0, bytes(72))
    crc = zlib.crc32(table)

    def header(cur: int, backup: int, entries: int) -> bytes:
        f = [b"EFI PART", 0x10000, 92, 0, 0, cur, backup, 34, sectors - 34, uuid.UUID(int=1).bytes_le, entries,
             128, 128, crc]
        f[3] = zlib.crc32(struct.pack("<8sIIIIQQQQ16sQIII", *f))
        return struct.pack("<8sIIIIQQQQ16sQIII", *f).ljust(512, b"\0")

    with path.open("wb") as f:
        f.truncate(size)
        f.seek(512)
        f.write(header(1, sectors - 1, 2) + table)
        f.seek((sectors - 33) * 512)
        f.write(table + header(sectors - 1, 1, sectors - 33))


class TestPlan(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.image = Path(self.tmp.name) / "disk.img"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_merge_aligns_joins_and_clips(self) -> None:
        self.assertEqual(drv.merge([(100, 200), (5000, 6000), (10 << 20, (10 << 20) + 1)], 1 << 30),
                         [(0, 6144), (10 << 20, (10 << 20) + 512)])
        self.assertEqual(drv.merge([(0, 512), (1024, 2048)], 4096, gap=0), [(0, 512), (1024, 2048)])
        self.assertEqual(drv.merge([(4000, 9000)], 4096), [(3584, 4096)])

    def test_plan_covers_tables_boot_and_checkpoint_areas(self) -> None:
        size = 256 << 20
        efi_first, apfs_first = 40, (8 << 20) // 512
        gpt_image(self.image, size, [(drv.EFI_TYPE, efi_first, apfs_first - 1),
                                     ("7C3457EF-0000-11AA-AA11-00306543ECAC", apfs_first, size // 512 - 2048)])
        nx = bytearray(4096)
        nx[32:36] = b"NXSB"
        struct.pack_into("<I", nx, 0x24, 4096)
        struct.pack_into("<IIQQ", nx, 0x68, 8, 4096, 1, 9000)  # data area ends 52.8 MiB into the container
        with self.image.open("r+b") as f:
            f.seek(apfs_first * 512)
            f.write(nx)
            f.seek(200 << 20)
            f.write(b"x" * 4096)
        with mock.patch.object(drv.apfs_space, "allocated", return_value=[]):  # no space manager here
            ranges = drv.plan(self.image)
        covered = lambda a, b: any(s <= a and b <= e for s, e in ranges)  # noqa: E731
        self.assertEqual(ranges[0][0], 0)
        self.assertTrue(covered(0, 8 << 20), ranges)  # tables and the whole EFI partition
        self.assertTrue(covered((8 << 20) + 9000 * 4096, (8 << 20) + 13096 * 4096), ranges)
        self.assertTrue(covered(200 << 20, (200 << 20) + 4096), ranges)
        self.assertTrue(covered(size - 33 * 512, size), ranges)
        self.assertLess(sum(e - s for s, e in ranges), 90 << 20)

    def test_transfer_writes_tables_last_and_verifies(self) -> None:
        size = 64 << 20
        gpt_image(self.image, size, [(drv.EFI_TYPE, 2048, 4095)])
        with self.image.open("r+b") as f:
            f.seek(3 << 20)
            f.write(os.urandom(8192))
        ranges = drv.plan(self.image)
        target = Path(self.tmp.name) / "target"
        target.write_bytes(b"\xee" * size)
        writes = []
        real = os.pwrite

        def spy(fd: int, data: bytes, offset: int) -> int:
            writes.append(offset)
            return real(fd, data, offset)

        fd = os.open(target, os.O_RDWR)
        try:
            with mock.patch("os.pwrite", spy):
                written = drv.transfer(self.image, fd, ranges)
        finally:
            os.close(fd)
        self.assertEqual(written, sum(e - s for s, e in ranges))
        self.assertEqual(writes[:2], [0, size - drv.TAIL])  # both tables cleared first
        self.assertEqual(writes[-1], 0)  # primary table published last
        data, src = target.read_bytes(), self.image.read_bytes()
        for s, e in ranges:
            self.assertEqual(data[s:e], src[s:e])
        with target.open("r+b") as f:  # a corrupted copy fails read-back
            f.seek(3 << 20)
            f.write(bytes([src[3 << 20] ^ 0xFF]))
        fd = os.open(target, os.O_RDWR)
        try:
            with self.image.open("rb") as src_f, self.assertRaisesRegex(drv.DriveError, "read-back mismatch"):
                drv._copy(src_f.fileno(), fd, ranges, "Verifying", True)
        finally:
            os.close(fd)

    def test_a_failed_read_back_leaves_no_partition_table(self) -> None:
        size = 64 << 20
        gpt_image(self.image, size, [(drv.EFI_TYPE, 2048, 4095)])
        target = Path(self.tmp.name) / "target"
        target.write_bytes(bytes(size))
        real = os.pread

        def bad_read(fd: int, count: int, offset: int) -> bytes:
            data = real(fd, count, offset)
            return bytes([data[0] ^ 0xFF]) + data[1:] if fd == drive and offset == 0 else data

        drive = os.open(target, os.O_RDWR)
        try:
            ranges = drv.plan(self.image)
            with mock.patch("os.pread", bad_read), self.assertRaisesRegex(drv.DriveError, "read-back mismatch"):
                drv.transfer(self.image, drive, ranges)
        finally:
            os.close(drive)
        data = target.read_bytes()
        self.assertEqual(data[:drv.HEAD], bytes(drv.HEAD))
        self.assertEqual(data[-drv.TAIL:], bytes(drv.TAIL))

    def test_a_failing_seek_is_not_taken_for_the_end_of_the_data(self) -> None:
        gpt_image(self.image, 64 << 20, [])
        with mock.patch("os.lseek", side_effect=OSError(5, "I/O error")), \
                self.assertRaisesRegex(OSError, "I/O error"):
            drv.data_extents(self.image)

    def test_transfer_requires_both_tables_in_the_plan(self) -> None:
        gpt_image(self.image, 64 << 20, [])
        with self.assertRaises(drv.DriveError):
            drv.transfer(self.image, -1, [(1 << 20, 2 << 20)])
        with self.assertRaises(drv.DriveError):
            drv.transfer(self.image, -1, [(0, 1 << 20)])


class TestWriteMainGuards(unittest.TestCase):
    def test_refuses_without_sudo(self) -> None:
        argv = ["--disk", "disk4", "--size", "1", "--fingerprint", "x", "--image", "/nonexistent",
                "--result", "/nonexistent.json"]
        with mock.patch("os.geteuid", return_value=501), self.assertRaisesRegex(drv.DriveError, "sudo"):
            drv.write_main(argv)


if __name__ == "__main__":
    unittest.main()
