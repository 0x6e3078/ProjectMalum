"""Pi 5 armstub input, firmware handoff and counter calibration contracts."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate"))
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
            for profile in ("config/pi5-usb.txt", "config/cm5-nvme.txt", "malum-xlate/config.pi5.txt",
                            "malum-xlate/tryboot.txt"):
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
