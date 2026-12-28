"""Deterministic unit tests for core/installer/apfs_isc.py."""
from __future__ import annotations

from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

from apfs_isc import APFS_NXSB_MAGIC  # noqa: E402


class TestApfsIscRoleTagger(unittest.TestCase):
    def test_tags_xart_role_and_updates_fletcher64(self) -> None:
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


if __name__ == "__main__":
    unittest.main()
