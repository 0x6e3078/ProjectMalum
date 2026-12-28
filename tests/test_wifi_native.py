#!/usr/bin/env python3
"""Host tests for Phase 11 native macOS Wi-Fi (IO80211/Skywalk/WCL, SDIO, CYW43455, WPA2, packer)."""
from __future__ import annotations

import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402


REPO_ROOT = Path(__file__).resolve().parent.parent
KEXT = source_tree.KEXT
XLATE = source_tree.XLATE
TESTS = Path(__file__).resolve().parent

import malum_pack  # noqa: E402
import radio_firmware  # noqa: E402


def _compiler() -> str | None:
    return shutil.which("clang++") or shutil.which("g++")


def _make_minimal_fdt_with_wifi_mac(mac: bytes) -> bytes:
    """Build a valid minimal FDT v17 blob with /aliases/wifi0 and local-mac-address."""
    strings = b"wifi0\x00local-mac-address\x00"
    off_wifi0 = 0
    off_mac = len(b"wifi0\x00")

    def pad4(b: bytes) -> bytes:
        rem = len(b) & 3
        return b if rem == 0 else b + bytes(4 - rem)

    def prop(name_off: int, val: bytes) -> bytes:
        return struct.pack(">III", 3, len(val), name_off) + pad4(val)

    struct_block = bytearray()
    # Root node ""
    struct_block += struct.pack(">I", 1) + pad4(b"\x00")
    # /aliases
    struct_block += struct.pack(">I", 1) + pad4(b"aliases\x00")
    struct_block += prop(off_wifi0, b"/soc/wifi\x00")
    struct_block += struct.pack(">I", 2)
    # /soc/wifi
    struct_block += struct.pack(">I", 1) + pad4(b"soc\x00")
    struct_block += struct.pack(">I", 1) + pad4(b"wifi\x00")
    struct_block += prop(off_mac, mac)
    struct_block += struct.pack(">I", 2)
    struct_block += struct.pack(">I", 2)
    # End root + FDT_END
    struct_block += struct.pack(">II", 2, 9)

    header_sz = 40
    mem_rsv_off = header_sz
    mem_rsv = bytes(16)
    struct_off = mem_rsv_off + len(mem_rsv)
    strings_off = struct_off + len(struct_block)
    total_sz = strings_off + len(strings)
    hdr = struct.pack(
        ">10I",
        0xD00DFEED,
        total_sz,
        struct_off,
        strings_off,
        mem_rsv_off,
        17,
        16,
        0,
        len(strings),
        len(struct_block),
    )
    return hdr + mem_rsv + bytes(struct_block) + strings


class TestWifiNative(unittest.TestCase):
    _tmp: tempfile.TemporaryDirectory[str]
    _wcl_exe: Path
    _skywalk_exe: Path
    _sdio_exe: Path
    _link_exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        cxx = _compiler()
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        out = Path(cls._tmp.name)
        base = [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", *KEXT.includes, "-I", str(out)]
        subprocess.run(
            [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(out)],
            capture_output=True,
            check=True,
        )

        builds = [
            (
                "wcl",
                [
                    str(TESTS / "wifi_native_wcl_driver.cpp"),
                    str(KEXT / "wifi_native_wcl_scan.cpp"),
                    str(KEXT / "wifi_native_wcl_join.cpp"),
                    str(KEXT / "wifi_native_scan_events.cpp"),
                ],
            ),
            (
                "skywalk",
                [
                    str(TESTS / "wifi_native_skywalk_driver.cpp"),
                    str(KEXT / "wifi_native_skywalk.cpp"),
                ],
            ),
            (
                "sdio",
                [
                    str(TESTS / "wifi_native_sdio_driver.cpp"),
                    str(KEXT / "wifi_native_wpa2.cpp"),
                    str(KEXT / "wifi_native_sae.cpp"),
                ],
            ),
            (
                "link",
                [
                    str(TESTS / "wifi_link_driver.cpp"),
                    str(KEXT / "wifi_native_sae.cpp"),
                    str(KEXT / "wifi_native_sae_join.cpp"),
                    str(KEXT / "wifi_native_wpa2.cpp"),
                    str(KEXT / "cyw43455_link.cpp"),
                    str(KEXT / "wifi_native_join_worker.cpp"),
                    str(KEXT / "wifi_native_wcl_join.cpp"),
                    str(KEXT / "wifi_native_wcl_scan.cpp"),
                ],
            ),
        ]
        for name, srcs in builds:
            exe = out / name
            proc = subprocess.run([*base, *srcs, "-o", str(exe)], capture_output=True, text=True, check=False)
            if proc.returncode != 0:
                cls._tmp.cleanup()
                raise AssertionError(f"{name} driver failed to compile:\n{proc.stderr}")
            setattr(cls, f"_{name}_exe", exe)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def test_wcl_scan_join_and_events(self) -> None:
        proc = subprocess.run([str(self._wcl_exe)], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("PASS:", proc.stdout)

    def test_link_against_simulated_firmware(self) -> None:
        proc = subprocess.run([str(self._link_exe)], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("PASS:", proc.stdout)

    def test_skywalk_rx_tx_packets(self) -> None:
        proc = subprocess.run([str(self._skywalk_exe)], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("PASS:", proc.stdout)

    def test_sdio_protocol_cyw43455_and_wpa2(self) -> None:
        tmp = Path(self._tmp.name)
        nvram = tmp / "brcmfmac43455-sdio.txt"
        nvram.write_text(
            "# synthetic Pi 5 NVRAM fixture\n"
            "macaddr=b8:27:eb:74:f2:6c\n"
            "btc_mode=1\n"
            "btc_mode=0\n"
        )
        dtb = tmp / "bcm2712-test.dtb"
        dtb.write_bytes(_make_minimal_fdt_with_wifi_mac(bytes([0x02, 0x50, 0x34, 0x55, 0x00, 0x01])))
        proc = subprocess.run(
            [str(self._sdio_exe), str(nvram), str(dtb)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertIn("PASS:", proc.stdout)

    def test_headers_are_freestanding_no_fp(self) -> None:
        cxx = _compiler()
        assert cxx is not None
        flags = ["-std=c++20", "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-exceptions", "-fno-rtti"]
        flags += ["-Wall", "-Wextra", "-Werror", "-c", "-o", os.devnull, "-x", "c++"]
        if "clang" in Path(cxx).name:
            flags += ["--target=aarch64-none-elf", "-nostdinc++", "-mgeneral-regs-only"]
        snippet = (
            '#include "wifi_boot_firmware.hpp"\n'
            '#include "wifi_io80211_26b131.hpp"\n'
            '#include "wifi_native_channels.hpp"\n'
            '#include "wifi_native_wpa2.hpp"\n'
            "uint32_t probe(const uint8_t *d, size_t n) {\n"
            "  malum::wifi_native::FirmwareDescriptor fd{};\n"
            "  return malum::wifi_native::decode_firmware_descriptor(d, n, fd) ? fd.crc32 : 0u;\n"
            "}\n"
        )
        proc = subprocess.run(
            [cxx, *flags, *KEXT.includes, "-"],
            input=snippet,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_pack_wifi_firmware_descriptor(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw_dir = Path(td)
            b_bin = b"\x01\x02\x03\x04" * 64
            b_txt = b"macaddr=02:50:34:55:00:01\n"
            b_clm = b"CLMBLOB!" * 16
            (fw_dir / "brcmfmac43455-sdio.bin").write_bytes(b_bin)
            (fw_dir / "brcmfmac43455-sdio.txt").write_bytes(b_txt)
            (fw_dir / "brcmfmac43455-sdio.clm_blob").write_bytes(b_clm)

            payload, desc = radio_firmware.load_wifi_firmware(fw_dir, require_pinned=False)
            self.assertEqual(payload, b_bin + b_txt + b_clm)
            self.assertEqual(len(desc), 32)
            pa, total, n_bin, n_txt, n_clm, crc = struct.unpack("<QQIIII", desc)
            self.assertEqual(pa, radio_firmware.WIFI_FW_PA)
            self.assertEqual(total, len(payload))
            self.assertEqual((n_bin, n_txt, n_clm), (len(b_bin), len(b_txt), len(b_clm)))
            self.assertEqual(crc, zlib.crc32(payload) & 0xFFFFFFFF)

    def test_pack_wifi_firmware_pin(self) -> None:
        import hashlib
        from unittest import mock

        self.assertEqual(len(radio_firmware.WIFI_FW_SHA256), len(radio_firmware.WIFI_FW_NAMES))
        for digest in radio_firmware.WIFI_FW_SHA256:
            self.assertRegex(digest, r"^[0-9a-f]{64}$")
        with tempfile.TemporaryDirectory() as td:
            fw_dir = Path(td)
            blobs = [b"BIN" * 40, b"boardflags=0x1\n", b"CLM" * 30]
            for name, blob in zip(radio_firmware.WIFI_FW_NAMES, blobs):
                (fw_dir / name).write_bytes(blob)
            with self.assertRaisesRegex(ValueError, "pinned"):
                radio_firmware.load_wifi_firmware(fw_dir)
            pins = tuple(hashlib.sha256(b).hexdigest() for b in blobs)
            with mock.patch.object(radio_firmware, "WIFI_FW_SHA256", pins):
                payload, _ = radio_firmware.load_wifi_firmware(fw_dir)
                self.assertEqual(payload, b"".join(blobs))
                # A swapped file fails even though its own digest is one of the pins.
                (fw_dir / radio_firmware.WIFI_FW_NAMES[0]).write_bytes(blobs[2])
                with self.assertRaisesRegex(ValueError, "brcmfmac43455-sdio.bin"):
                    radio_firmware.load_wifi_firmware(fw_dir)
        args = malum_pack.build_parser().parse_args(["--allow-unpinned-wifi-firmware"])
        self.assertTrue(args.allow_unpinned_wifi_firmware)
        self.assertFalse(malum_pack.build_parser().parse_args([]).allow_unpinned_wifi_firmware)

    def test_pack_cli_accepts_wifi_firmware_dir(self) -> None:
        parser = malum_pack.build_parser()
        args = parser.parse_args(["--wifi-firmware-dir", "/tmp/fw", "--extra-args", "malum_wifi=native"])
        self.assertEqual(args.wifi_firmware_dir, Path("/tmp/fw"))
        self.assertIn("malum_wifi=native", args.extra_args)


    def test_kpi_wifi_ctl_mac_slot_resolution_is_unique(self) -> None:
        import gen_vma2_kpi  # noqa: E402

        pure_va = 0xFFFFFE0007000000
        va_eth_mac = 0xFFFFFE0007001000
        va_wifi_mac = 0xFFFFFE0007002000
        base = [0] * 400
        ref = [0] * 400
        base[285] = ref[285] = va_eth_mac
        base[362] = ref[362] = va_wifi_mac
        addr2sym = {
            va_eth_mac: ["__ZN20IOEthernetController18getHardwareAddressEPvPj"],
            va_wifi_mac: ["__ZN17IO80211Controller18getHardwareAddressEP17IOEthernetAddress"],
        }
        # Broad substring matches both IOEthernetController (slot 285) and IO80211Controller (slot 362)
        with self.assertRaises(RuntimeError):
            gen_vma2_kpi.find_slot_with_fallback(base, ref, addr2sym, pure_va, "18getHardwareAddressE")
        # Exact signature resolves uniquely to IO80211Controller::getHardwareAddress(IOEthernetAddress *)
        slot = gen_vma2_kpi.find_slot_with_fallback(
            base, ref, addr2sym, pure_va, "18getHardwareAddressEP17IOEthernetAddress"
        )
        self.assertEqual(slot, 362)

        gen_src = (KEXT / "gen_vma2_kpi.py").read_text()
        self.assertIn("18getHardwareAddressEP17IOEthernetAddress", gen_src)
        self.assertNotIn('"18getHardwareAddressE"', gen_src)

    def test_defer_bsd_attach_checks_ioreturn(self) -> None:
        kpi_hdr = (KEXT / "vma2_kpi.hpp").read_text()
        self.assertIn(
            "malum::IOReturn kpi_IOSkywalkNetworkInterface_deferBSDAttach(void *self, bool defer);",
            kpi_hdr,
        )
        reg_src = (KEXT / "wifi_native_registry.cpp").read_text()
        self.assertIn("if (deferred != kIOReturnSuccess) return false;", reg_src)
        self.assertIn("if (resumed == kIOReturnSuccess) return true;", reg_src)


if __name__ == "__main__":
    unittest.main()
