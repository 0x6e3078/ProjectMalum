#!/usr/bin/env python3
"""linux_build.py with small images made here: the whole disk, and runs that end halfway."""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import plistlib
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
sys.path.insert(0, str(Path(__file__).resolve().parent))

import apfs_read as rd  # noqa: E402
import apfs_write as aw  # noqa: E402
import build_nvme_image as builder  # noqa: E402
import fat32  # noqa: E402
import gpt  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive  # noqa: E402
import install_events as events  # noqa: E402
import install_media as media  # noqa: E402
import ipsw_stream as stream  # noqa: E402
import linux_build as lb  # noqa: E402
import macos_account  # noqa: E402
from apfs_files import IFDIR, File, TreePath, load  # noqa: E402
from test_aea import KEY, archive  # noqa: E402
from test_apfs_write import new_file, recount  # noqa: E402

BLOCK = rd.BLOCK
SOURCE_BLOCKS = 5000  # far below what macOS makes, so that the images are small
SIZE = install_drive.MIN_BYTES + 5 * 512  # an odd number of sectors
SSH_KEY = "ssh-ed25519 " + "A" * 68 + " test"


def container(role, root: File) -> bytes:
    small = ((1024, 8, 52), *aw.AREAS)
    with tempfile.TemporaryFile(buffering=0) as file, mock.patch.object(aw, "MIN_BLOCKS", 1024), \
            mock.patch.object(aw, "AREAS", small):
        file.truncate(SOURCE_BLOCKS * BLOCK)
        writer = aw.ContainerWriter(file, 0, SOURCE_BLOCKS, xid=40)
        writer.volume("Source", role, root)
        writer.finish()
        return os.pread(file.fileno(), SOURCE_BLOCKS * BLOCK, 0)


def system_tree() -> File:
    root = File(IFDIR | 0o755)
    top = TreePath(root)
    for folder in ("System/Library/CoreServices", "System/Library/User Template/Non_localized/Desktop",
                   "System/Library/Templates/Data/private/var/db/dslocal/nodes/Default/users",
                   "System/Library/Templates/Data/private/var/db/dslocal/nodes/Default/groups",
                   "System/Library/Templates/Data/Users", builder.METAL_BUNDLE_DIR):
        (top / folder).mkdir(parents=True, exist_ok=True)
    (top / lb.VERSION_PLIST).write_bytes(plistlib.dumps({"ProductVersion": "27.2.1", "ProductBuildVersion": "26B131"}))
    (top / "System/Library/Templates/Data/private/var/db/template.txt").write_bytes(b"from Apple")
    groups = top / "System/Library/Templates/Data/private/var/db/dslocal/nodes/Default/groups"
    for name in ("admin", "_appserveradm", "_appserverusr", "_lpadmin", "staff"):
        (groups / f"{name}.plist").write_bytes(plistlib.dumps({"name": [name], "users": ["root"], "gid": ["80"]}))
    return root


def cryptex(name: str) -> File:
    root = File(IFDIR | 0o755)
    new_file(root, name, name.encode() * 4000)
    return root


def make_images(cls) -> None:
    """Puts the images and an IPSW with them into a test class."""
    cls.system = container(aw.SYSTEM, system_tree())
    cls.images = {"OS": cls.system, "Cryptex1,SystemOS": container(0, cryptex("library")),
                  "Cryptex1,AppOS": container(0, cryptex("Safari"))}
    raw = io.BytesIO()
    with zipfile.ZipFile(raw, "w") as z:
        z.writestr("BuildManifest.plist", b"manifest")
        for i, data in enumerate(cls.images.values()):
            z.writestr(f"{i}.aea", archive(data))
    cls.ipsw_bytes = raw.getvalue()


def fake_apple(case) -> None:
    """Pins and keys for those images while a test runs, and the IPSW in its folder."""
    manifest = {key: {"Info": {"Path": f"{i}.aea"}, "Digest": b""} for i, key in enumerate(case.images)}
    pins = {key: (f"{i}.dmg", "sha256:" + hashlib.sha256(data).hexdigest())
            for i, (key, data) in enumerate(case.images.items())}
    for patch in (mock.patch.object(media, "manifest_identity", lambda _: manifest),
                  mock.patch.object(media, "aea_key", lambda _: KEY), mock.patch.dict(media.IMAGES, pins)):
        patch.start()
        case.addCleanup(patch.stop)
    (case.dir / "ipsw").write_bytes(case.ipsw_bytes)


class LinuxBuildTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        make_images(cls)

    def setUp(self):
        self.addCleanup(events.set_reporter, events.CURRENT)
        events.set_reporter(events.Reporter(out=io.StringIO(), err=io.StringIO()))
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        fake_apple(self)
        boot = self.dir / "boot"
        boot.mkdir()
        (boot / "kernel_2712.img").write_bytes(b"kernel" * 1000)
        (boot / "config.txt").write_bytes(b"arm_64bit=1\n")
        bundle = self.dir / "Test.bundle/Contents"
        bundle.mkdir(parents=True)
        (bundle / "Info.plist").write_bytes(b"info")
        (bundle / "run").write_bytes(b"program")
        (bundle / "run").chmod(0o755)
        account = self.dir / "account.plist"
        account.write_bytes(plistlib.dumps(macos_account.record("cam", "secret")))
        self.out = self.dir / "macos.img"
        self.spec = {"out": str(self.out), "size": SIZE, "resume": str(self.dir / "resume"), "boot_dir": str(boot),
                     "ipsw": str(self.dir / "ipsw"),
                     "receipt": {"format": 1, "options": {"account": "cam", "hostname": "cams-pi", "timezone": "x/y",
                                                         "ip": "10.0.0.7/24", "auto_login": False}},
                     "options": {"account": str(account), "user_ssh_key": SSH_KEY, "hostname": "malum",
                                 "metal_bundle": str(bundle.parent)}}

    def check(self, receipt: dict) -> None:
        with self.out.open("rb") as file:
            self.assertEqual(self.out.stat().st_size, SIZE)
            parts = gpt.partitions(file)
            self.assertEqual([p["guid"] for p in parts], [p["guid"] for p in receipt["layout"]["partitions"]])
            files = fat32.read_files(file, parts[0]["first_lba"] * gpt.SECTOR)
            self.assertEqual(files["kernel_2712.img"], b"kernel" * 1000)
            boot_receipt = json.loads(files[builder.RECEIPT_NAME])
            self.assertEqual(boot_receipt["layout"], receipt["layout"])
            self.assertIs(receipt["system_data_grouped"], True)
            self.assertIs(receipt["xart_role_set"], True)
            self.assertIs(boot_receipt["system_data_grouped"], True)
            self.assertIs(boot_receipt["xart_role_set"], True)
            # every computer can read BOOT, and it goes along with an image: no names or addresses there
            self.assertEqual(boot_receipt["options"], {"auto_login": False})
            self.assertIn(parts[1]["guid"], files["cmdline.txt"].decode())
            system, data, preboot, vm = recount(self, file, parts[1]["first_lba"] * gpt.SECTOR).volumes
            self.assertEqual([v.name for v in (data, preboot, vm)], ["Data", "Preboot", "VM"])
            self.assertEqual(system.sb["volume_group"], data.sb["volume_group"])
            top = TreePath(load(data))
            self.assertEqual((top / "private/var/db/template.txt").read_bytes(), b"from Apple")
            home = top / "Users/cam"
            self.assertEqual((home.file().uid, home.file().gid), (501, 20))
            self.assertEqual((home / ".ssh/authorized_keys").read_bytes(), SSH_KEY.encode() + b"\n")
            top = TreePath(load(preboot))
            self.assertEqual((top / "Cryptexes/OS/library").read_bytes(), b"library" * 4000)
            self.assertEqual((top / "Cryptexes/App/Safari").read_bytes(), b"Safari" * 4000)
            bundle = TreePath(load(system)) / builder.METAL_BUNDLE_DIR / "Test.bundle/Contents"
            self.assertEqual((oct((bundle / "run").file().mode), oct((bundle / "Info.plist").file().mode)),
                             ("0o100755", "0o100644"))
            isc = recount(self, file, parts[2]["first_lba"] * gpt.SECTOR)
            self.assertEqual([v.name for v in isc.volumes], ["iSCPreboot", "xART", "Hardware"])

    def test_whole_disk(self):
        receipt = lb.run(self.spec)
        self.check(receipt)
        self.assertFalse((self.dir / "resume").exists())
        manifest = compose.write_manifest(self.out, receipt, {"mode": "direct"})
        lay = compose.check_base(self.out, manifest)
        self.assertEqual(lay["apfs"]["guid"], receipt["layout"]["root_partuuid"])

    def test_ungrouped_readback_fails_without_setting_field(self):
        spec = json.loads(json.dumps(self.spec))
        with mock.patch.object(lb, "system_data_grouped", return_value=False), \
                self.assertRaisesRegex(media.MediaError, "volume-grouped"):
            lb.run(spec)
        self.assertNotIn("system_data_grouped", spec["receipt"])

    def test_goes_on_after_an_interruption_at_any_stage(self):
        class Gone(Exception):
            pass

        stages = {"second image": ("ipsw_stream.write_image", 2), "third image": ("ipsw_stream.write_image", 3),
                  "volumes": ("write_volumes", 1), "in the volumes": ("aw.ContainerWriter.volume", 2),
                  "after the volumes": ("write_isc", 1), "BOOT": ("fat32.write", 1), "table": ("gpt.write_table", 1)}
        for stage, (where, call) in stages.items():
            with self.subTest(stage):
                self.out.unlink(missing_ok=True)
                owner, name = lb, where
                while "." in name:
                    first, name = name.split(".", 1)
                    owner = getattr(owner, first)
                real, calls = getattr(owner, name), []

                def ends(*args, real=real, calls=calls, call=call, **options):
                    calls.append(1)
                    if len(calls) == call:
                        raise Gone
                    return real(*args, **options)

                with mock.patch.object(owner, name, ends), self.assertRaises(Gone):
                    lb.run(self.spec)
                with self.out.open("rb") as file, contextlib.suppress(ValueError):
                    self.fail(f"{stage}: there is a table already: {gpt.partitions(file)}")
                written = []
                put = stream.Sink.put

                def noted(sink, offset, data, written=written):
                    written.append(offset)
                    put(sink, offset, data)

                with mock.patch.object(stream.Sink, "put", noted):
                    self.check(lb.run(self.spec))
                behind = lb.span(lb.partitions(SIZE)[1])[0] + len(self.system)
                self.assertFalse([at for at in written if at < behind], f"{stage}: the OS image was written again")

    def test_an_old_table_is_gone_before_anything_is_written(self):
        self.check(lb.run(self.spec))
        with mock.patch.object(lb, "write_images", side_effect=media.MediaError("no network")), \
                self.assertRaises(media.MediaError):
            lb.run(self.spec)
        with self.out.open("rb") as file, self.assertRaises(ValueError):
            gpt.partitions(file)

    def test_too_small(self):
        with self.assertRaisesRegex(rd.ApfsError, "too small"):
            lb.run({**self.spec, "size": install_drive.MIN_BYTES - 512})


class PartitionTest(unittest.TestCase):
    def test_fits_drives_of_any_size(self):
        for size in (install_drive.MIN_BYTES, SIZE, 31_914_983_424, 1 << 40, 4 * 10**12):
            efi, apfs, isc = lb.partitions(size)
            self.assertEqual(efi["last_lba"] + 1, apfs["first_lba"])
            self.assertLess(apfs["last_lba"], isc["first_lba"])
            self.assertLess(isc["last_lba"], size // gpt.SECTOR - 33)
            self.assertEqual((apfs["last_lba"] + 1 - apfs["first_lba"]) % 8, 0)
            self.assertLessEqual(lb.span(apfs)[1], aw.MAX_BLOCKS)
            self.assertEqual(lb.span(isc)[1] * BLOCK, builder.ISC_BYTES)

    def test_partitions_rejects_too_small_drive(self):
        with self.assertRaises(ValueError):
            lb.partitions(100 * 1024 * 1024)


if __name__ == "__main__":
    unittest.main()
