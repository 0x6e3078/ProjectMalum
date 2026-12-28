"""Pi 5 armstub input, firmware handoff and counter calibration contracts."""

import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import build_armstub as stub  # noqa: E402


class ArmstubTests(unittest.TestCase):
    def test_boot_profiles_and_tftp_pair(self):
        with tempfile.TemporaryDirectory() as directory:
            boot = Path(directory)
            work = boot / "work"
            work.mkdir()
            blob = bytearray(0x2000)
            struct.pack_into("<I", blob, 0, 0x14000400)
            struct.pack_into("<I", blob, 0xf0, 0x5afe570b)
            (work / stub.STUB).write_bytes(blob)
            (boot / stub.STUB).write_bytes(blob)
            required = stub.notices()
            for name in ("tf-a.txt", "tf-a-runtime.txt"):
                self.assertIn((stub.PLATFORM / name).read_bytes(), required)
            (boot / stub.NOTICES).write_bytes(required)
            for profile in ("boards/raspberry-pi-5/config/pi5-usb.txt", "boards/raspberry-pi-5/config/cm5-nvme.txt", "boards/raspberry-pi-5/config/config.pi5.txt",
                            "boards/raspberry-pi-5/config/tryboot.txt"):
                with self.subTest(profile=profile):
                    (boot / "config.txt").write_bytes((stub.PROJECT / profile).read_bytes())
                    stub.verify_boot_files(boot, work)
            for name in ("config.txt", stub.NOTICES, stub.STUB):
                path = boot / name
                before = path.read_bytes()
                path.write_bytes(b"stale")
                with self.subTest(name=name), self.assertRaises(ValueError):
                    stub.verify_boot_files(boot, work)
                path.write_bytes(before)

    def test_bad_archive_preserves_existing_output(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            archive = output / "tf-a.tar.gz"
            archive.write_bytes(b"wrong TF-A revision")
            previous = output / stub.STUB
            previous.write_bytes(b"old")
            with self.assertRaisesRegex(ValueError, "TF-A"):
                stub.build(archive, output)
            self.assertEqual(previous.read_bytes(), b"old")

    def test_prebuilt(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            stub.write_prebuilt(output)
            data = (output / stub.STUB).read_bytes()
            stub.validate_stub(data)
            self.assertEqual((output / stub.NOTICES).read_bytes(), stub.notices())
            note = (stub.PLATFORM / "README.md").read_text()
            for fact in (stub.PREBUILT_SHA256, stub.REVISION, stub.SHA256):
                self.assertIn(fact, note)

            archive = Path(os.environ.get("MALUM_TFA_ARCHIVE", stub.PROJECT / "build/downloads/tf-a-2.16.0.tar.gz"))
            if not archive.is_file() or not shutil.which("aarch64-linux-gnu-gcc"):
                self.skipTest("rebuilding it needs the TF-A archive and an aarch64-linux-gnu toolchain")
            stub.build(archive, output / "again")
            self.assertEqual((output / "again" / stub.STUB).read_bytes(), data)

    def test_firmware_handoff_page(self):
        blob = bytearray(0x2000)
        struct.pack_into("<I", blob, 0, 0x14000400)
        struct.pack_into("<I", blob, 0xf0, 0x5afe570b)
        stub.validate_stub(blob)
        for offset in (0, 0xf0, 0xf4, 0xf8, 0xfc):
            corrupted = blob.copy()
            corrupted[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                stub.validate_stub(corrupted)
        for invalid in (blob[:0x1000], blob + bytes(0x80000)):
            with self.assertRaises(ValueError):
                stub.validate_stub(invalid)

    def test_counter_calibration(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for name in ("arch_helpers.h", "common/debug.h", "lib/mmio.h", "plat/common/platform.h",
                         "platform_def.h", "rpi_hw.h", "rpi_shared.h"):
                header = root / name
                header.parent.mkdir(parents=True, exist_ok=True)
                header.touch()
            for flags in (["-O0"], ["-O2", "-DNDEBUG"]):
                with self.subTest(flags=flags):
                    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                                    "-I", root, "-I", stub.PLATFORM, Path(__file__).with_name("armstub.c"),
                                    "-o", root / "test"], check=True)
                    subprocess.run([root / "test"], timeout=5, check=True)
