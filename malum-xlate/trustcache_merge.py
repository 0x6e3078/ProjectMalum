"""Merge Apple IM4P/raw TrustCache v1/v2 blobs and ad-hoc Mach-O CDHashes into one TrustCache v2 Module 0.

XNU ignores external TrustCache module indices >= 2 (treating them as engineering trustcaches),
so booting full macOS 27.2.1 (OS + SystemOS Cryptex + AppOS Cryptex + tools) requires merging
all entries into a single sorted TrustCache v2 module with constraint_category cleared to 0.
"""
from __future__ import annotations

import hashlib
import struct
from pathlib import Path

MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGICS = (0xBEBAFECA, 0xCAFEBABE)
LC_CODE_SIGNATURE = 0x1D
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02


def unwrap_trustcache_payload(raw_tc: bytes) -> bytes:
    """Strip an external (1, 8) header or ASN.1 IM4P wrapper, returning the raw v1/v2 TrustCache."""
    data = raw_tc
    if len(data) >= 8 and struct.unpack_from("<II", data, 0) == (1, 8):
        data = data[8:]
    if data[:1] == b"\x30":
        def _tlv(b: bytes, o: int) -> tuple[int, int, int]:
            if o + 2 > len(b):
                raise ValueError("truncated ASN.1 TLV in IM4P TrustCache")
            tag = b[o]
            length = b[o + 1]
            o += 2
            if length & 0x80:
                nb = length & 0x7F
                if nb == 0 or o + nb > len(b):
                    raise ValueError("invalid ASN.1 length in IM4P TrustCache")
                length = int.from_bytes(b[o : o + nb], "big")
                o += nb
            if o + length > len(b):
                raise ValueError("ASN.1 element exceeds buffer length")
            return tag, o, o + length

        _, pos, end = _tlv(data, 0)
        elems: list[tuple[int, bytes]] = []
        while pos < end:
            t, vs, ve = _tlv(data, pos)
            elems.append((t, data[vs:ve]))
            pos = ve
        if len(elems) < 4 or elems[0][1] != b"IM4P" or elems[3][0] != 0x04:
            raise ValueError("malformed IM4P TrustCache")
        data = elems[3][1]
    if len(data) < 24 or struct.unpack_from("<I", data, 0)[0] not in (1, 2):
        raise ValueError("unrecognized TrustCache version (expected v1 or v2)")
    return data


def macho_cdhashes(bin_path: Path) -> list[bytes]:
    """Extract 20-byte SHA-256 CodeDirectory hashes from a 64-bit little-endian or Fat Mach-O."""
    b = bin_path.read_bytes()
    if len(b) < 32:
        raise ValueError(f"Mach-O too small: {bin_path}")
    magic = struct.unpack_from("<I", b, 0)[0]
    slices: list[bytes] = []
    if magic in FAT_MAGICS:
        nfat = struct.unpack_from(">I", b, 4)[0]
        for i in range(nfat):
            _, _, soff, ssz, _ = struct.unpack_from(">IIIII", b, 8 + i * 20)
            if soff + ssz > len(b):
                raise ValueError(f"truncated fat slice in {bin_path}")
            slices.append(b[soff : soff + ssz])
    elif magic == MH_MAGIC_64:
        slices.append(b)
    else:
        raise ValueError(f"not a 64-bit LE or Fat Mach-O: {bin_path} (magic={magic:#x})")

    hashes: list[bytes] = []
    for sb in slices:
        if len(sb) < 32 or struct.unpack_from("<I", sb, 0)[0] != MH_MAGIC_64:
            raise ValueError(f"slice is not 64-bit LE Mach-O: {bin_path}")
        ncmds = struct.unpack_from("<I", sb, 16)[0]
        off = 32
        cs_off = cs_sz = 0
        for _ in range(ncmds):
            if off + 8 > len(sb):
                raise ValueError(f"truncated load commands in {bin_path}")
            cmd, cmdsz = struct.unpack_from("<II", sb, off)
            if cmdsz < 8 or off + cmdsz > len(sb):
                raise ValueError(f"invalid load command size in {bin_path}")
            if cmd == LC_CODE_SIGNATURE:
                cs_off, cs_sz = struct.unpack_from("<II", sb, off + 8)
                break
            off += cmdsz
        if not cs_off or cs_off + cs_sz > len(sb):
            raise ValueError(f"missing LC_CODE_SIGNATURE in {bin_path}")
        sb_magic, _, sb_cnt = struct.unpack_from(">III", sb, cs_off)
        if sb_magic != CSMAGIC_EMBEDDED_SIGNATURE:
            raise ValueError(f"invalid SuperBlob magic in {bin_path}: {sb_magic:#x}")
        found = False
        for i in range(sb_cnt):
            _, boff = struct.unpack_from(">II", sb, cs_off + 12 + i * 8)
            cd_pos = cs_off + boff
            if cd_pos + 8 > len(sb):
                raise ValueError(f"truncated CodeDirectory blob in {bin_path}")
            cd_magic, cd_len = struct.unpack_from(">II", sb, cd_pos)
            if cd_magic == CSMAGIC_CODEDIRECTORY:
                if cd_pos + cd_len > len(sb):
                    raise ValueError(f"CodeDirectory exceeds file length in {bin_path}")
                hashes.append(hashlib.sha256(sb[cd_pos : cd_pos + cd_len]).digest()[:20])
                found = True
                break
        if not found:
            raise ValueError(f"no CodeDirectory found in {bin_path}")
    return hashes


def merge_trustcaches(
    tc_blobs: list[bytes],
    *,
    extra_bins: list[Path] | None = None,
    clear_constraints: bool = True,
) -> tuple[bytes, int]:
    """Merge raw/IM4P TrustCache v1/v2 blobs (+ optional Mach-O binaries) into an external v2 blob.

    Returns (external_module_blob, total_entry_count).
    """
    if not tc_blobs:
        raise ValueError("at least one TrustCache blob is required")
    mods = [unwrap_trustcache_payload(b) for b in tc_blobs]
    by_hash: dict[bytes, bytes] = {}
    base_uuid = mods[0][4:20]
    for m in mods:
        ver = struct.unpack_from("<I", m, 0)[0]
        cnt = struct.unpack_from("<I", m, 20)[0]
        esz = 24 if ver == 2 else 22
        if len(m) != 24 + cnt * esz:
            raise ValueError(f"unexpected TrustCache v{ver} size {len(m)} for {cnt} entries")
        for i in range(cnt):
            ent = m[24 + i * esz : 24 + (i + 1) * esz]
            cdh = ent[:20]
            if cdh not in by_hash:
                tail = b"\x00\x00" if (clear_constraints or ver == 1) else ent[22:24]
                by_hash[cdh] = ent[:22] + tail

    for bp in extra_bins or []:
        for cdh in macho_cdhashes(bp):
            by_hash[cdh] = cdh + bytes([2, 0, 0, 0])

    sorted_entries = [by_hash[k] for k in sorted(by_hash)]
    merged = struct.pack("<I", 2) + base_uuid + struct.pack("<I", len(sorted_entries)) + b"".join(sorted_entries)
    return struct.pack("<II", 1, 8) + merged, len(sorted_entries)
