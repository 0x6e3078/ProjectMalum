#!/usr/bin/env python3
"""The radio firmware slot (drivers/cyw43455/radio_firmware.py), its delivery by the installer, and the boot policy."""
from __future__ import annotations

import gzip
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
import types
import unittest
import zlib
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

import install_media as media  # noqa: E402
import malum_install as mi  # noqa: E402
import radio_firmware as rf  # noqa: E402


WIFI_DESC, HCD_DESC = 0x100, 0x200


def image(size: int = 0x4000) -> bytes:
    """A stand-in for an unpacked kernel_2712.img with an empty slot."""
    size = rf.align64(size)
    body = bytearray(b"K" * size)
    body[0x38:0x3C] = b"ARM\x64"
    body[WIFI_DESC:WIFI_DESC + rf.WIFI_DESC_BYTES] = bytes(rf.WIFI_DESC_BYTES)
    body[HCD_DESC:HCD_DESC + rf.HCD_DESC_BYTES] = bytes(rf.HCD_DESC_BYTES)
    slot = size + rf.HEADER_BYTES
    return bytes(body) + rf.slot_header(slot, WIFI_DESC, HCD_DESC) + bytes(rf.SLOT_BYTES)


FILES = {rf.WIFI_FW_NAMES[0]: b"BIN" * 41, rf.WIFI_FW_NAMES[1]: b"boardrev=1\n", rf.WIFI_FW_NAMES[2]: b"CLM" * 30,
         rf.BT_HCD_NAME: b"HCD!" * 100}


def fake_firmware(directory: Path):
    directory.mkdir(parents=True, exist_ok=True)
    for name, data in FILES.items():
        (directory / name).write_bytes(data)
    pins = tuple(hashlib.sha256(FILES[n]).hexdigest() for n in rf.WIFI_FW_NAMES)
    return mock.patch.multiple(rf, WIFI_FW_SHA256=pins,
                               BT_HCD_SHA256=hashlib.sha256(FILES[rf.BT_HCD_NAME]).hexdigest())


class TestSlot(unittest.TestCase):
    def test_addresses_match_the_kext(self) -> None:
        text = (ROOT / "core/kext/radio_boot_data.hpp").read_text()
        for name, value in (("kRadioStart", rf.WIFI_FW_PA), ("kBluetoothHcdPa", rf.BT_HCD_PA),
                            ("kRadioEnd", rf.RADIO_FW_LIMIT)):
            self.assertIn(f"{name} = {value:#x}u", text)

    def test_embed_fills_both_halves_and_nothing_else(self) -> None:
        raw = image()
        self.assertEqual(rf.filled(raw), (False, False))
        with tempfile.TemporaryDirectory() as td, fake_firmware(Path(td)):
            wifi = rf.load_wifi_firmware(Path(td))
            hcd = rf.load_bluetooth_hcd(Path(td) / rf.BT_HCD_NAME)
        out = rf.embed(raw, wifi, hcd)
        self.assertEqual(len(out), len(raw))
        self.assertEqual(rf.filled(out), (True, True))
        slot = len(raw) - rf.SLOT_BYTES
        # What the kext reads: the physical address in each descriptor, relative to the slot's load address.
        pa, total, n_bin, n_txt, n_clm, crc = struct.unpack_from("<QQIIII", out, WIFI_DESC)
        blob = out[slot + pa - rf.WIFI_FW_PA:][:total]
        self.assertEqual(blob, b"".join(FILES[n] for n in rf.WIFI_FW_NAMES))
        self.assertEqual((n_bin + n_txt + n_clm, zlib.crc32(blob)), (total, crc))
        pa, total, crc, zero = struct.unpack_from("<QQII", out, HCD_DESC)
        self.assertEqual(out[slot + pa - rf.WIFI_FW_PA:][:total], FILES[rf.BT_HCD_NAME])
        self.assertEqual((zlib.crc32(FILES[rf.BT_HCD_NAME]), 0), (crc, zero))
        changed = [i for i in range(slot) if out[i] != raw[i]]
        self.assertTrue(all(WIFI_DESC <= i < WIFI_DESC + 32 or HCD_DESC <= i < HCD_DESC + 24 for i in changed))

    def test_one_radio_at_a_time(self) -> None:
        with tempfile.TemporaryDirectory() as td, fake_firmware(Path(td)):
            only_bt = rf.embed(image(), None, rf.load_bluetooth_hcd(Path(td) / rf.BT_HCD_NAME))
            self.assertEqual(rf.filled(only_bt), (False, True))
            self.assertEqual(rf.filled(rf.embed(only_bt, rf.load_wifi_firmware(Path(td)), None)), (True, True))

    def test_images_without_a_slot_and_damaged_ones(self) -> None:
        self.assertIsNone(rf.find_slot(b"K" * 0x1000))
        self.assertIsNone(rf.find_slot(b"K" * (rf.SLOT_BYTES + 0x1000)))
        with self.assertRaisesRegex(ValueError, "no radio firmware slot"):
            rf.embed(b"K" * (rf.SLOT_BYTES + 0x1000), None, None)
        with self.assertRaisesRegex(ValueError, "damaged"):
            rf.find_slot(b"\0" * 64 + image())

    def test_oversized_payload(self) -> None:
        with self.assertRaisesRegex(ValueError, "fit"):
            rf.embed(image(), None, (bytes(rf.SLOT_BYTES), bytes(24)))


class TestStageRadio(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.kernel = self.dir / "kernel_2712.img"
        self.kernel.write_bytes(image())
        self.rep = mock.Mock()
        patcher = mock.patch.object(mi.events, "CURRENT", self.rep)
        patcher.start()
        self.addCleanup(patcher.stop)

    def args(self, **kw):
        return types.SimpleNamespace(**{"cache": self.dir / "cache", "radio_firmware": None,
                                        "no_radio_firmware": False, **kw})

    def test_adds_firmware_to_raw_and_gzip_kernels(self) -> None:
        with fake_firmware(self.dir / "fw"):
            self.assertEqual(mi.stage_radio(self.kernel, self.args(radio_firmware=self.dir / "fw")), "pinned")
            raw = self.kernel.read_bytes()
            self.assertEqual(rf.filled(raw), (True, True))
            self.kernel.write_bytes(gzip.compress(image()))
            self.assertEqual(mi.stage_radio(self.kernel, self.args(radio_firmware=self.dir / "fw")), "pinned")
        self.assertEqual(gzip.decompress(self.kernel.read_bytes()), raw)
        # A second run finds the firmware and leaves the file alone.
        before = self.kernel.read_bytes()
        self.assertEqual(mi.stage_radio(self.kernel, self.args()), "kernel")
        self.assertEqual(self.kernel.read_bytes(), before)

    def test_failed_download_costs_only_the_radios(self) -> None:
        before = self.kernel.read_bytes()
        with mock.patch.object(media, "fetch", side_effect=media.MediaError("offline")):
            self.assertEqual(mi.stage_radio(self.kernel, self.args()), "unavailable")
        self.assertEqual(self.kernel.read_bytes(), before)
        self.assertIn("without Wi-Fi", self.rep.warning.call_args.args[1])

    def test_opt_out_and_old_kernels(self) -> None:
        self.assertEqual(mi.stage_radio(self.kernel, self.args(no_radio_firmware=True)), "none")
        self.kernel.write_bytes(b"K" * 0x3000)
        self.assertEqual(mi.stage_radio(self.kernel, self.args()), "unavailable")
        self.assertIn("malum_pack.py", self.rep.warning.call_args.args[1])

    def test_wrong_files_stop_the_install(self) -> None:
        with fake_firmware(self.dir / "fw"):
            (self.dir / "fw" / rf.WIFI_FW_NAMES[0]).write_bytes(b"other")
            with self.assertRaisesRegex(mi.InstallError, "pinned"):
                mi.stage_radio(self.kernel, self.args(radio_firmware=self.dir / "fw"))

    def test_wrong_bluetooth_file_stops_the_install(self) -> None:
        with fake_firmware(self.dir / "fw"):
            (self.dir / "fw" / rf.BT_HCD_NAME).write_bytes(b"HCD?" * 100)
            with self.assertRaisesRegex(mi.InstallError, "pinned"):
                mi.stage_radio(self.kernel, self.args(radio_firmware=self.dir / "fw"))

    def test_fetch_checks_pins_and_caches(self) -> None:
        good = {url: FILES[name] for name, (url, _) in rf.SOURCES.items()}
        sources = {n: (u, hashlib.sha256(FILES[n]).hexdigest()) for n, (u, _) in rf.SOURCES.items()}
        served = []

        def fetch(url, part, total, label):
            served.append(url)
            part.write_bytes(good[url])

        with mock.patch.object(rf, "SOURCES", sources), mock.patch.object(media, "fetch", fetch):
            where = media.fetch_radio(self.dir / "radio")
            self.assertEqual({p.name for p in where.iterdir() if p.name in FILES}, set(FILES))
            media.fetch_radio(self.dir / "radio")
            self.assertEqual(len(served), len(FILES))  # the second call used the cache
            good[sources[rf.BT_HCD_NAME][0]] = b"tampered"
            with self.assertRaisesRegex(media.MediaError, "pinned"):
                media.fetch_radio(self.dir / "radio2")
            self.assertFalse((self.dir / "radio2" / rf.BT_HCD_NAME).exists())

    def test_options(self) -> None:
        for bad in (["--radio-firmware", "x", "--no-radio-firmware"],
                    ["--base-image", "b.img", "--boot-from-base", "--no-radio-firmware"]):
            args = mi.build_parser().parse_args(["--out", "o.img", *bad])
            with self.assertRaises(mi.InstallError):
                mi.validate(args)


class TestPolicy(unittest.TestCase):
    def test_boot_policy_and_speed_options(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            for name in ("radio_policy", "wifi_fast"):
                with self.subTest(name):
                    exe = Path(td) / name
                    subprocess.run([cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", *source_tree.KEXT.includes,
                                    ROOT / f"tests/{name}_driver.cpp", "-o", exe], check=True)
                    subprocess.run([exe], check=True)

    def test_logs_carry_no_full_addresses(self) -> None:
        for path in source_tree.KEXT.glob("*4*.cpp"):
            self.assertNotIn("%012llx", path.read_text(), path.name)
        bt = (ROOT / "drivers/cyw43455/bluetooth_cyw43455.cpp").read_text()
        self.assertNotRegex(bt, r"%02x:%02x:%02x")


if __name__ == "__main__":
    unittest.main()
