"""Deterministic unit tests for scripts/build_pi5_image.py."""
from __future__ import annotations

from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

from build_pi5_image import (  # noqa: E402
    APFS_NXSB_MAGIC,
    VMA2_VIRT_BASE,
    _slice_gpt_apfs_partition,
    parse_hdiutil_attach_disk,
    resolve_kernelcache_chained_fixups,
    validate_external_target_disk,
    validate_partition_for_container,
)


class TestKernelcacheFixups(unittest.TestCase):
    def test_resolves_ptr_format_8_chain(self) -> None:
        # Synthetic Mach-O with 1 load command (LC_DYLD_CHAINED_FIXUPS) and 1 page of 2 chained pointers
        seg_off = 0x100
        cf_off = 0x200
        buf = bytearray(0x400)
        struct.pack_into("<8I", buf, 0, 0xFEEDFACF, 0x0100000C, 0xC0000002, 12, 1, 16, 0, 0)
        struct.pack_into("<4I", buf, 32, 0x80000034, 16, cf_off, 0x80)

        # Two chained pointers at seg_off + 0x10 (next=2 -> +8 bytes) and seg_off + 0x18 (next=0)
        p0 = (0x00123450 & 0x3FFFFFFF) | (2 << 51) | (1 << 63)
        p1 = (0x00654320 & 0x3FFFFFFF) | (0 << 51)
        struct.pack_into("<QQ", buf, seg_off + 0x10, p0, p1)

        # dyld_chained_fixups_header -> starts_off=0x1c -> seg_count=1 -> seg_off[0]=8
        struct.pack_into("<7I", buf, cf_off, 0, 0x1C, 0, 0, 0, 1, 0)
        starts = cf_off + 0x1C
        struct.pack_into("<II", buf, starts, 1, 8)
        seg_hdr = starts + 8
        struct.pack_into("<IHHQIH", buf, seg_hdr, 24, 16384, 8, seg_off, 0, 1)
        struct.pack_into("<H", buf, seg_hdr + 22, 0x10)

        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "kc.macho"
            dst = Path(td) / "kc.raw"
            src.write_bytes(buf)
            count = resolve_kernelcache_chained_fixups(src, dst)
            self.assertEqual(count, 2)
            out = dst.read_bytes()
            self.assertEqual(
                struct.unpack_from("<QQ", out, seg_off + 0x10),
                (VMA2_VIRT_BASE + 0x00123450, VMA2_VIRT_BASE + 0x00654320),
            )

    def test_rejects_non_macho(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "bad.bin"
            src.write_bytes(b"NOT_A_MACHO" * 8)
            with self.assertRaises(ValueError):
                resolve_kernelcache_chained_fixups(src, Path(td) / "out.raw")


class TestTargetDiskSafety(unittest.TestCase):
    def test_accepts_valid_external_removable_disk(self) -> None:
        info = {
            "Internal": False,
            "VirtualOrPhysical": "Physical",
            "RemovableMediaOrExternalDevice": True,
            "Ejectable": True,
            "TotalSize": 64 * 1024**3,
        }
        validate_external_target_disk("/dev/disk4", info)

    def test_rejects_internal_virtual_partition_and_small_disks(self) -> None:
        base = {
            "Internal": False,
            "VirtualOrPhysical": "Physical",
            "RemovableMediaOrExternalDevice": True,
            "Ejectable": True,
            "TotalSize": 64 * 1024**3,
        }
        with self.assertRaises(ValueError):
            validate_external_target_disk("/dev/disk4s1", base)
        with self.assertRaises(ValueError):
            validate_external_target_disk("/dev/disk0", {**base, "Internal": True})
        with self.assertRaises(ValueError):
            validate_external_target_disk("/dev/disk5", {**base, "VirtualOrPhysical": "Virtual"})
        with self.assertRaises(ValueError):
            validate_external_target_disk("/dev/disk5", {**base, "RemovableMediaOrExternalDevice": False, "Ejectable": False})
        with self.assertRaises(ValueError):
            validate_external_target_disk("/dev/disk5", {**base, "TotalSize": 8 * 1024**3})

    def test_validate_partition_rejects_fat32_or_undersized_slice(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            c = Path(td) / "base.raw"
            c.write_bytes(b"\x00" * 4096)
            validate_partition_for_container("/dev/disk4s2", {"Content": "Apple_APFS", "TotalSize": 8192}, c)
            with self.assertRaises(ValueError):
                validate_partition_for_container("/dev/disk4s2", {"Content": "Microsoft Basic Data", "TotalSize": 8192}, c)
            with self.assertRaises(ValueError):
                validate_partition_for_container("/dev/disk4s2", {"Content": "Apple_APFS", "TotalSize": 2048}, c)

    def test_parse_hdiutil_attach_prefers_gpt_disk_over_synthesized_apfs(self) -> None:
        plist_data = {
            "system-entities": [
                {"dev-entry": "/dev/disk10", "content-hint": "EF57347C-0000-11AA-AA11-00306543ECAC"},
                {"dev-entry": "/dev/disk10s1", "content-hint": "41504653-0000-11AA-AA11-00306543ECAC"},
                {"dev-entry": "/dev/disk6", "content-hint": "GUID_partition_scheme"},
                {"dev-entry": "/dev/disk6s1", "content-hint": "Microsoft Basic Data"},
            ]
        }
        self.assertEqual(parse_hdiutil_attach_disk(plist_data), "/dev/disk6")
        unformatted = {"system-entities": [{"dev-entry": "/dev/disk8", "content-hint": ""}]}
        self.assertEqual(parse_hdiutil_attach_disk(unformatted), "/dev/disk8")


class TestGptApfsSlicer(unittest.TestCase):
    def test_slices_nxsb_partition_from_gpt(self) -> None:
        img = bytearray(16 * 512)
        img[512:520] = b"EFI PART"
        struct.pack_into("<QII", img, 512 + 72, 2, 4, 128)  # part_lba=2, n_parts=4, ent_sz=128
        # Partition 0: LBA 6..9 (4 sectors = 2048 B) with NXSB at +32
        ent0 = 2 * 512
        img[ent0 : ent0 + 16] = b"\x01" * 16
        struct.pack_into("<QQ", img, ent0 + 32, 6, 9)
        img[6 * 512 + 32 : 6 * 512 + 36] = APFS_NXSB_MAGIC

        with tempfile.TemporaryDirectory() as td:
            gpt = Path(td) / "disk.cdr"
            out = Path(td) / "apfs.raw"
            gpt.write_bytes(img)
            _slice_gpt_apfs_partition(gpt, out)
            sliced = out.read_bytes()
            self.assertEqual(len(sliced), 4 * 512)
            self.assertEqual(sliced[32:36], APFS_NXSB_MAGIC)


class TestApfsIscRoleTagger(unittest.TestCase):
    def test_tags_xart_role_and_updates_fletcher64(self) -> None:
        sys.path.insert(0, str(REPO_ROOT / "malum-xlate"))
        from apfs_isc import (
            APFS_APSB_MAGIC,
            APFS_ROLE_OFF,
            APFS_VOL_ROLE_XART,
            APFS_VOLNAME_OFF,
            BTNODE_FIXED_KV_SIZE,
            BTNODE_ROOT,
            apfs_fletcher64,
            set_apfs_volume_role,
        )

        # Build a minimal 4-block APFS container: blk0=NXSB, blk1=omap, blk2=omap btree leaf, blk3=APSB("xART")
        img = bytearray(4 * 4096)

        nxsb = bytearray(4096)
        nxsb[32:36] = APFS_NXSB_MAGIC
        struct.pack_into("<I", nxsb, 36, 4096)  # block_size
        struct.pack_into("<Q", nxsb, 16, 1)  # xid
        struct.pack_into("<Q", nxsb, 0xA0, 1)  # nx_omap_oid -> blk 1
        struct.pack_into("<Q", nxsb, 0xB8, 0x402)  # nx_fs_oid[0]
        struct.pack_into("<Q", nxsb, 0, apfs_fletcher64(nxsb))
        img[0:4096] = nxsb

        omap = bytearray(4096)
        struct.pack_into("<Q", omap, 0x30, 2)  # om_tree_oid -> blk 2
        struct.pack_into("<Q", omap, 0, apfs_fletcher64(omap))
        img[4096:8192] = omap

        bt = bytearray(4096)
        struct.pack_into("<HHI", bt, 32, BTNODE_ROOT | BTNODE_FIXED_KV_SIZE, 0, 1)
        struct.pack_into("<HH", bt, 40, 0, 4)  # toc_off=0, toc_len=4
        struct.pack_into("<HH", bt, 56, 0, 16)  # k_off=0, v_off=16
        struct.pack_into("<QQ", bt, 60, 0x402, 1)  # key: oid=0x402, xid=1
        struct.pack_into("<IIQ", bt, 4096 - 40 - 16, 0, 4096, 3)  # val: paddr=3
        struct.pack_into("<Q", bt, 0, apfs_fletcher64(bt))
        img[8192:12288] = bt

        apsb = bytearray(4096)
        apsb[32:36] = APFS_APSB_MAGIC
        apsb[APFS_VOLNAME_OFF : APFS_VOLNAME_OFF + 4] = b"xART"
        struct.pack_into("<H", apsb, APFS_ROLE_OFF, 0)
        struct.pack_into("<Q", apsb, 0, apfs_fletcher64(apsb))
        img[12288:16384] = apsb

        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "isc.apfs"
            p.write_bytes(img)
            self.assertEqual(set_apfs_volume_role(p, "xART", APFS_VOL_ROLE_XART), 1)
            out_apsb = p.read_bytes()[12288:16384]
            self.assertEqual(struct.unpack_from("<H", out_apsb, APFS_ROLE_OFF)[0], APFS_VOL_ROLE_XART)
            self.assertEqual(struct.unpack_from("<Q", out_apsb, 0)[0], apfs_fletcher64(out_apsb))
            with self.assertRaises(ValueError):
                set_apfs_volume_role(p, "NonExistent", APFS_VOL_ROLE_XART)

    def test_provision_autologin_user_and_kcpassword(self) -> None:
        import hashlib
        import plistlib
        import subprocess

        from provision_macos_user import (
            DEFAULT_WALLPAPER_URL,
            KCPASSWORD_XOR_KEY,
            encode_kcpassword,
            provision_autologin_user,
            validate_username,
        )

        # kcpassword XOR roundtrip (12-byte padded, 11-byte repeating XOR key)
        enc = encode_kcpassword("testpass", pad_bytes=b"\x00" * 12)
        self.assertEqual(len(enc), 12)
        dec = bytes(b ^ KCPASSWORD_XOR_KEY[i % len(KCPASSWORD_XOR_KEY)] for i, b in enumerate(enc))
        self.assertEqual(dec.split(b"\x00", 1)[0], b"testpass")

        with self.assertRaises(ValueError):
            encode_kcpassword("")
        with self.assertRaises(ValueError):
            validate_username("root")
        with self.assertRaises(ValueError):
            validate_username("../evil")
        with self.assertRaises(ValueError):
            provision_autologin_user(Path("/"), "malum", "secret", apply_ownership=False)

        with tempfile.TemporaryDirectory() as td:
            data_root = Path(td)
            users_dir = data_root / "private" / "var" / "db" / "dslocal" / "nodes" / "Default" / "users"
            groups_dir = data_root / "private" / "var" / "db" / "dslocal" / "nodes" / "Default" / "groups"
            users_dir.mkdir(parents=True)
            groups_dir.mkdir(parents=True)
            (groups_dir / "admin.plist").write_bytes(
                plistlib.dumps({"name": ["admin"], "users": ["root"], "groupmembers": []}, fmt=plistlib.FMT_BINARY)
            )
            (groups_dir / "staff.plist").write_bytes(
                plistlib.dumps({"name": ["staff"], "groupmembers": []}, fmt=plistlib.FMT_BINARY)
            )

            out = provision_autologin_user(data_root, "malum", "pw1234", apply_ownership=False)
            urec = plistlib.loads(out["user_plist"].read_bytes())
            self.assertEqual(urec["name"], ["malum"])
            self.assertEqual(urec["uid"], ["501"])
            self.assertEqual(urec["gid"], ["20"])
            self.assertEqual(urec["home"], ["/Users/malum"])
            shadow = plistlib.loads(urec["ShadowHashData"][0])["SALTED-SHA512-PBKDF2"]
            expected = hashlib.pbkdf2_hmac("sha512", b"pw1234", shadow["salt"], shadow["iterations"], dklen=128)
            self.assertEqual(shadow["entropy"], expected)

            admin = plistlib.loads((groups_dir / "admin.plist").read_bytes())
            self.assertIn("malum", admin["users"])
            self.assertIn(urec["generateduid"][0], admin["groupmembers"])
            staff = plistlib.loads((groups_dir / "staff.plist").read_bytes())
            self.assertIn(urec["generateduid"][0], staff["groupmembers"])

            lw = plistlib.loads(out["loginwindow_plist"].read_bytes())
            self.assertEqual(lw["autoLoginUser"], "malum")
            self.assertTrue(out["setup_done"].is_file())

            wp = plistlib.loads(out["wallpaper_index"].read_bytes())
            choice = wp["AllSpacesAndDisplays"]["Desktop"]["Content"]["Choices"][0]
            self.assertEqual(choice["Provider"], "com.apple.wallpaper.choice.image")
            cfg = plistlib.loads(choice["Configuration"])
            self.assertEqual(cfg["url"]["relative"], DEFAULT_WALLPAPER_URL)

            postboot = out["postboot_script"]
            self.assertEqual(postboot, out["home_dir"] / "pi5_postboot_optimize.sh")
            self.assertTrue(postboot.is_file())
            self.assertEqual(postboot.stat().st_mode & 0o777, 0o755)
            postboot_txt = postboot.read_text(encoding="utf-8")
            self.assertIn("LastSeenBuddyBuildVersion", postboot_txt)
            self.assertIn("com.apple.screensaver", postboot_txt)
            self.assertIn("com.apple.imagent", postboot_txt)
            self.assertIn("com.apple.CoreAuthentication.agent", postboot_txt)
            syn = subprocess.run(["bash", "-n", str(postboot)], capture_output=True, text=True, check=False)
            self.assertEqual(syn.returncode, 0, syn.stderr)

            sys_dis = plistlib.loads(out["launchd_disabled_sys"].read_bytes())
            self.assertTrue(sys_dis["com.apple.mobileactivationd"])
            self.assertTrue(sys_dis["com.apple.AppSSODaemon"])
            self.assertTrue(sys_dis["com.apple.DumpPanic"])
            usr_dis = plistlib.loads(out["launchd_disabled_user"].read_bytes())
            self.assertTrue(usr_dis["com.apple.ScreenTimeAgent"])


if __name__ == "__main__":
    unittest.main()
