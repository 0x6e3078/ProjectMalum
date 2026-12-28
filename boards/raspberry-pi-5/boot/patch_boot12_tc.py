#!/usr/bin/env python3
"""Patch the 2 MalumV3DMetal CDHashes in kernel_2712.boot10.bak's TrustCache v2, re-sort, and emit boot12 + basesys12 images."""
import os
import struct
import sys
from pathlib import Path

TFTP = Path(os.environ.get("MALUM_TFTP_DIR", "build/tftp"))
SRC_IMG = TFTP / "kernel_2712.boot10.bak"
OUT_MULTI = TFTP / "kernel_2712.boot12.img"
OUT_BASESYS = TFTP / "kernel_2712.basesys12.img"

OLD_CD1 = bytes.fromhex("bf04354e0707805e5ab3eb0ed88ce52d83dc1157")
OLD_CD2 = bytes.fromhex("06efe940b9d9e41358a172bd2da1a687c262ddbc")


def main() -> None:
    assert len(sys.argv) == 3, "Usage: patch_boot12_tc.py <cdhash_arm64_hex> <cdhash_arm64e_hex>"
    new_cd1 = bytes.fromhex(sys.argv[1])
    new_cd2 = bytes.fromhex(sys.argv[2])
    assert len(new_cd1) == 20 and len(new_cd2) == 20

    data = bytearray(SRC_IMG.read_bytes())
    p1 = data.find(OLD_CD1)
    p2 = data.find(OLD_CD2)
    assert p1 != -1 and p2 != -1, f"Old CDHashes not found: p1={p1}, p2={p2}"
    print(f"[TC] Found old CDHashes at {p1:#x} and {p2:#x}")

    # Search backward from min(p1, p2) for TrustCache v2 header: version=2, 16B uuid, count (18000..25000)
    # Header size is 24 bytes: <I 16s I
    lo = min(p1, p2)
    tc_hdr = None
    for off in range(max(0, lo - 1024 * 1024), lo - 23):
        ver = struct.unpack_from("<I", data, off)[0]
        if ver != 2:
            continue
        cnt = struct.unpack_from("<I", data, off + 20)[0]
        if not (15000 <= cnt <= 25000):
            continue
        entries_start = off + 24
        if (p1 - entries_start) % 24 != 0 or (p2 - entries_start) % 24 != 0:
            continue
        idx1 = (p1 - entries_start) // 24
        idx2 = (p2 - entries_start) // 24
        if 0 <= idx1 < cnt and 0 <= idx2 < cnt:
            # Verify first 5 entries are strictly sorted
            e = [bytes(data[entries_start + i * 24 : entries_start + i * 24 + 20]) for i in range(5)]
            if all(e[i] < e[i + 1] for i in range(4)):
                tc_hdr = (off, entries_start, cnt)
                break

    assert tc_hdr is not None, "Could not locate TrustCache v2 header!"
    off, entries_start, cnt = tc_hdr
    print(f"[TC] Located TrustCache v2 at {off:#x}, entries_start={entries_start:#x}, count={cnt}")

    entries = [bytearray(data[entries_start + i * 24 : entries_start + (i + 1) * 24]) for i in range(cnt)]
    assert all(entries[i][:20] < entries[i + 1][:20] for i in range(cnt - 1)), "Existing TrustCache not strictly sorted!"

    replaced = 0
    for e in entries:
        if bytes(e[:20]) == OLD_CD1:
            e[:20] = new_cd1
            replaced += 1
        elif bytes(e[:20]) == OLD_CD2:
            e[:20] = new_cd2
            replaced += 1
    assert replaced == 2, f"Expected 2 replacements, got {replaced}"

    entries.sort(key=lambda e: bytes(e[:20]))
    assert all(entries[i][:20] < entries[i + 1][:20] for i in range(cnt - 1)), "Sorted TrustCache has duplicates or bad order!"

    for i, e in enumerate(entries):
        data[entries_start + i * 24 : entries_start + (i + 1) * 24] = e

    OUT_MULTI.write_bytes(data)
    print(f"[TC] Wrote {OUT_MULTI} ({len(data)} bytes)")

    # Build BaseSystem single-user variant: patch boot-args rd=disk0s3 -> -s rd=disk0s2 (exact length preserved or null-padded)
    bs = bytearray(data)
    needle = b"rd=disk0s3"
    pos = bs.find(needle)
    assert pos != -1, "boot-args rd=disk0s3 not found!"
    # Inspect boot-args string around pos
    s_start = pos
    while s_start > 0 and bs[s_start - 1] != 0:
        s_start -= 1
    s_end = pos
    while s_end < len(bs) and bs[s_end] != 0:
        s_end += 1
    orig_args = bs[s_start:s_end].decode("ascii")
    # Ensure slot has room for 3 extra bytes ("-s ")
    slot_end = s_end
    while slot_end < len(bs) and bs[slot_end] == 0 and (slot_end - s_start) < 256:
        slot_end += 1
    new_args = orig_args.replace("rd=disk0s3", "-s rd=disk0s2")
    assert len(new_args) + 1 <= (slot_end - s_start), f"boot-args slot too small: {len(new_args)} vs {slot_end - s_start}"
    bs[s_start : s_start + len(new_args)] = new_args.encode("ascii")
    bs[s_start + len(new_args) : s_end] = b"\x00" * max(0, s_end - (s_start + len(new_args)))
    bs[s_start + len(new_args)] = 0
    OUT_BASESYS.write_bytes(bs)
    print(f"[TC] Orig boot-args: {orig_args}")
    print(f"[TC] Base boot-args: {new_args}")
    print(f"[TC] Wrote {OUT_BASESYS} ({len(bs)} bytes)")


if __name__ == "__main__":
    main()
