#!/usr/bin/env python3
"""Minimal APFS on-disk volume role tagger for Apple_APFS_ISC bring-up containers.

macOS 27's `apfs_boot_util` (`mount-phase-1`) requires an `xART` (`role = 0x100`)
volume inside an `Apple_APFS_ISC` (`69646961-6700-11AA-AA11-00306543ECAC`) partition,
while host `newfs_apfs -R x` rejects role `0x100` without Apple's private
`com.apple.private.apfs.xart` entitlement.

This module locates the live volume superblock (`APSB`) of a freshly created
unencrypted APFS container via its checkpoint superblock (`NXSB`) and container
object-map B-tree (`omap`), updates `apfs_role` (`+0x3c4`), and recomputes the
APFS Fletcher-64 block checksum (`+0x000`).
"""
from __future__ import annotations

import argparse
from pathlib import Path
import struct

APFS_NXSB_MAGIC = b"NXSB"
APFS_APSB_MAGIC = b"APSB"
APFS_VOL_ROLE_XART = 0x0100
APFS_VOLNAME_OFF = 0x2C0
APFS_VOLNAME_LEN = 256
APFS_ROLE_OFF = 0x3C4
BTNODE_ROOT = 0x0001
BTNODE_FIXED_KV_SIZE = 0x0004


def apfs_fletcher64(block: bytes | bytearray) -> int:
    """Compute the APFS Fletcher-64 checksum over `block[8:]`."""
    if len(block) < 16 or (len(block) % 8) != 0:
        raise ValueError(f"APFS block length must be a multiple of 8 >= 16, got {len(block)}")
    sum1 = 0
    sum2 = 0
    for (word,) in struct.iter_unpack("<I", block[8:]):
        sum1 = (sum1 + word) % 0xFFFFFFFF
        sum2 = (sum2 + sum1) % 0xFFFFFFFF
    check1 = 0xFFFFFFFF - ((sum1 + sum2) % 0xFFFFFFFF)
    check2 = 0xFFFFFFFF - ((sum1 + check1) % 0xFFFFFFFF)
    return (check2 << 32) | check1


def _verify_block(block: bytes, expected_magic: bytes | None = None) -> None:
    if len(block) < 4096:
        raise ValueError(f"Short APFS block read ({len(block)} B)")
    stored = struct.unpack_from("<Q", block, 0)[0]
    calc = apfs_fletcher64(block)
    if stored != calc:
        raise ValueError(f"APFS Fletcher-64 mismatch: stored={stored:#018x} calc={calc:#018x}")
    if expected_magic is not None and block[32:36] != expected_magic:
        raise ValueError(f"Unexpected APFS block magic {block[32:36]!r} (expected {expected_magic!r})")


def _latest_nxsb(fh) -> tuple[int, bytes]:
    fh.seek(0)
    nxsb0 = fh.read(4096)
    _verify_block(nxsb0, APFS_NXSB_MAGIC)
    bsize = struct.unpack_from("<I", nxsb0, 36)[0]
    if bsize != 4096:
        raise ValueError(f"Unsupported APFS container block size: {bsize}")
    desc_blocks_raw, _data_blocks, desc_base = struct.unpack_from("<IIQ", nxsb0, 0x68)
    desc_blocks = desc_blocks_raw & 0x7FFFFFFF
    best_xid = struct.unpack_from("<Q", nxsb0, 16)[0]
    best_blk = nxsb0
    if desc_base and desc_blocks <= 4096:
        for i in range(desc_blocks):
            fh.seek((desc_base + i) * bsize)
            cand = fh.read(bsize)
            if len(cand) != bsize or cand[32:36] != APFS_NXSB_MAGIC:
                continue
            if struct.unpack_from("<Q", cand, 0)[0] != apfs_fletcher64(cand):
                continue
            xid = struct.unpack_from("<Q", cand, 16)[0]
            if xid >= best_xid:
                best_xid = xid
                best_blk = cand
    return bsize, best_blk


def _lookup_omap_paddrs(fh, bsize: int, tree_paddr: int, target_oid: int, depth: int = 0) -> list[int]:
    if depth > 8:
        raise ValueError("APFS omap B-tree exceeded maximum depth")
    fh.seek(tree_paddr * bsize)
    node = fh.read(bsize)
    _verify_block(node)
    flags, level, nkeys = struct.unpack_from("<HHI", node, 32)
    if not (flags & BTNODE_FIXED_KV_SIZE):
        raise ValueError(f"Expected fixed-KV omap B-tree node, got flags={flags:#x}")
    toc_off, toc_len = struct.unpack_from("<HH", node, 40)
    key_area = 56 + toc_off + toc_len
    val_area = bsize - (40 if (flags & BTNODE_ROOT) else 0)

    if level == 0:
        paddrs: list[int] = []
        for idx in range(nkeys):
            k_off, v_off = struct.unpack_from("<HH", node, 56 + toc_off + idx * 4)
            oid, _xid = struct.unpack_from("<QQ", node, key_area + k_off)
            if oid == target_oid:
                _vflags, _vsize, paddr = struct.unpack_from("<IIQ", node, val_area - v_off)
                paddrs.append(paddr)
        return paddrs

    # Non-leaf omap B-tree: descend into every child whose key range can contain target_oid.
    children: list[int] = []
    for idx in range(nkeys):
        k_off, v_off = struct.unpack_from("<HH", node, 56 + toc_off + idx * 4)
        oid, _xid = struct.unpack_from("<QQ", node, key_area + k_off)
        child_paddr = struct.unpack_from("<Q", node, val_area - v_off)[0]
        if oid <= target_oid:
            children.append(child_paddr)
    results: list[int] = []
    for child in reversed(children):
        results.extend(_lookup_omap_paddrs(fh, bsize, child, target_oid, depth + 1))
        if results:
            break
    return results


def set_apfs_volume_role(container_path: Path, volume_name: str, new_role: int) -> int:
    """Update `apfs_role` on the matching volume superblock(s) in an unmounted APFS container.

    Returns the number of `APSB` blocks updated.
    """
    if not (0 <= new_role <= 0xFFFF):
        raise ValueError(f"APFS role out of u16 range: {new_role:#x}")

    with container_path.open("r+b", buffering=0) as fh:
        bsize, nxsb = _latest_nxsb(fh)
        omap_oid = struct.unpack_from("<Q", nxsb, 0xA0)[0]
        fh.seek(omap_oid * bsize)
        omap = fh.read(bsize)
        _verify_block(omap)
        tree_oid = struct.unpack_from("<Q", omap, 0x30)[0]

        fs_oids = [
            oid
            for (oid,) in struct.iter_unpack("<Q", nxsb[0xB8 : 0xB8 + 100 * 8])
            if oid != 0
        ]
        if not fs_oids:
            raise ValueError(f"No APFS volumes found in {container_path}")

        updated = 0
        for fs_oid in fs_oids:
            for paddr in _lookup_omap_paddrs(fh, bsize, tree_oid, fs_oid):
                fh.seek(paddr * bsize)
                apsb = bytearray(fh.read(bsize))
                _verify_block(apsb, APFS_APSB_MAGIC)
                name = apsb[APFS_VOLNAME_OFF : APFS_VOLNAME_OFF + APFS_VOLNAME_LEN].split(b"\x00", 1)[0].decode(
                    "utf-8", errors="replace"
                )
                if name != volume_name:
                    continue
                old_role = struct.unpack_from("<H", apsb, APFS_ROLE_OFF)[0]
                if old_role == new_role:
                    updated += 1
                    continue
                struct.pack_into("<H", apsb, APFS_ROLE_OFF, new_role)
                struct.pack_into("<Q", apsb, 0, apfs_fletcher64(apsb))
                fh.seek(paddr * bsize)
                fh.write(apsb)
                updated += 1

        if updated == 0:
            raise ValueError(f"APFS volume {volume_name!r} not found in {container_path}")
        return updated


def main() -> int:
    ap = argparse.ArgumentParser(description="Set apfs_role on an unmounted APFS container volume")
    ap.add_argument("device", type=Path, help="Raw APFS partition device or image (e.g. /dev/rdisk8s5)")
    ap.add_argument("--volume", default="xART", help="Volume name to match (default: xART)")
    ap.add_argument("--role", type=lambda s: int(s, 0), default=APFS_VOL_ROLE_XART, help="Role value (default: 0x100)")
    args = ap.parse_args()
    count = set_apfs_volume_role(args.device, args.volume, args.role)
    print(f"[APFS-ISC] Tagged volume {args.volume!r} with role={args.role:#x} in {args.device} ({count} APSB block(s))")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
