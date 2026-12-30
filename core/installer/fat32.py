"""Format a FAT32 partition inside an image file and put files in its root directory, or read them back.

malum-install uses this to write BOOT without mounting anything, so it works the same on Linux and
macOS and needs no root or dosfstools. Layout per Microsoft's FAT32 File System Specification 1.03:
32 reserved sectors (boot sector, FSInfo, backup boot sector at 6), two FATs, root directory at
cluster 2, long (VFAT) names for every file. Only flat root directories are written or read.
"""
from __future__ import annotations

import re
import struct
import time
from typing import BinaryIO

SECTOR = 512
RESERVED = 32
FATS = 2
MIN_CLUSTERS = 65525  # fewer clusters than this is FAT16 by definition
MAX_CLUSTERS = 0x0FFFFFF5
EOC = 0x0FFFFFFF
ENTRY = 32
ATTR_ARCHIVE, ATTR_VOLUME, ATTR_DIR, ATTR_LFN = 0x20, 0x08, 0x10, 0x0F
SFN_CHARS = re.compile(r"[A-Z0-9$%'\-_@~`!(){}^#&]")


def _sectors_per_cluster(sectors: int) -> int:
    """Microsoft's default cluster sizes for FAT32 with 512-byte sectors."""
    for limit, spc in ((532480, 1), (16777216, 8), (33554432, 16), (67108864, 32)):
        if sectors <= limit:
            return spc
    return 64


def geometry(sectors: int) -> dict:
    spc = _sectors_per_cluster(sectors)
    tmp2 = (256 * spc + FATS) // 2
    fat_sectors = -(-(sectors - RESERVED) // tmp2)
    data_start = RESERVED + FATS * fat_sectors
    clusters = (sectors - data_start) // spc
    if clusters < MIN_CLUSTERS or clusters > MAX_CLUSTERS:
        raise ValueError(f"a {sectors * SECTOR} byte partition can't hold FAT32 ({clusters} clusters)")
    return {"spc": spc, "fat_sectors": fat_sectors, "data_start": data_start, "clusters": clusters,
            "cluster_bytes": spc * SECTOR}


def _dos_time(when: float) -> tuple:
    # FAT32 DOS dates encode year - 1980 in 7 bits (1980..2107).
    if when != when:
        when = 315532800
    t = time.gmtime(min(max(when, 315532800), 4354819198))
    return ((t.tm_year - 1980) << 9 | t.tm_mon << 5 | t.tm_mday,
            t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec // 2)


def short_name(name: str, taken: set) -> bytes:
    """An 8.3 name, unique in taken (upper-case 11-byte form)."""
    base, dot, ext = name.rpartition(".")
    if not dot:
        base, ext = name, ""
    clean = lambda s: "".join(c for c in s.upper() if SFN_CHARS.fullmatch(c))  # noqa: E731
    b, e = clean(base), clean(ext)[:3]
    exact = b == base.upper() and e == ext.upper() and 0 < len(b) <= 8 and len(ext) <= 3
    if exact:
        sfn = (b.ljust(8) + e.ljust(3)).encode()
        if sfn not in taken:
            return sfn
    for n in range(1, 1000000):
        tail = f"~{n}"
        sfn = ((b or "FILE")[:8 - len(tail)] + tail).ljust(8).encode() + e.ljust(3).encode()
        if sfn not in taken:
            return sfn
    raise ValueError("no free short name")


def lfn_checksum(sfn: bytes) -> int:
    total = 0
    for c in sfn:
        total = (((total & 1) << 7) + (total >> 1) + c) & 0xFF
    return total


def _lfn_entries(name: str, checksum: int) -> list:
    units = name.encode("utf-16-le")
    if len(units) // 2 > 255:
        raise ValueError(f"file name too long: {name}")
    chars = [units[i:i + 2] for i in range(0, len(units), 2)] + [b"\0\0"]
    while len(chars) % 13:
        chars.append(b"\xff\xff")
    entries = []
    count = len(chars) // 13
    for i in range(count):
        part = chars[i * 13:(i + 1) * 13]
        seq = (i + 1) | (0x40 if i == count - 1 else 0)
        e = bytearray(ENTRY)
        e[0] = seq
        e[1:11] = b"".join(part[0:5])
        e[11] = ATTR_LFN
        e[13] = checksum
        e[14:26] = b"".join(part[5:11])
        e[28:32] = b"".join(part[11:13])
        entries.append(bytes(e))
    return entries[::-1]


def _sfn_entry(sfn: bytes, attr: int, cluster: int, size: int, when: float) -> bytes:
    date, clock = _dos_time(when)
    return struct.pack("<11sBBBHHHHHHHI", sfn, attr, 0, 0, clock, date, date, cluster >> 16, clock, date,
                       cluster & 0xFFFF, size)


def write(f: BinaryIO, offset: int, size: int, files: dict, label: str = "BOOT", volume_id: int = 0,
          hidden_sectors: int | None = None, when: float | None = None) -> dict:
    """Format size bytes at offset as FAT32 and store files ({name: bytes}) in the root directory.

    Writes every metadata sector and the file data; other data clusters are left as they are, so
    a fresh sparse file stays sparse. Returns the geometry.
    """
    if offset % SECTOR or size % SECTOR:
        raise ValueError("the partition must start and end on a sector boundary")
    when = time.time() if when is None else when
    sectors = size // SECTOR
    g = geometry(sectors)
    cb = g["cluster_bytes"]
    label_bytes = label.upper().encode("ascii")[:11].ljust(11)

    names = list(files)
    if len({n.lower() for n in names}) != len(names):
        raise ValueError("file names differ only in case")
    taken, dir_entries, plan = set(), [_sfn_entry(label_bytes, ATTR_VOLUME, 0, 0, when)], []
    for name in names:
        if not name or "/" in name or "\\" in name or name in (".", ".."):
            raise ValueError(f"bad file name {name!r}")
        sfn = short_name(name, taken)
        taken.add(sfn)
        plan.append((name, sfn))
    entry_count = 1 + sum(len(_lfn_entries(n, 0)) + 1 for n in names) + 1  # + end marker
    root_clusters = max(1, -(-entry_count * ENTRY // cb))
    fat = [0] * (g["clusters"] + 2)
    fat[0], fat[1] = 0x0FFFFF00 | 0xF8, EOC
    nxt = 2

    def chain(count: int) -> int:
        nonlocal nxt
        if count == 0:
            return 0
        first = nxt
        if nxt + count > g["clusters"] + 2:
            raise ValueError("the files don't fit in BOOT")
        for c in range(nxt, nxt + count - 1):
            fat[c] = c + 1
        fat[nxt + count - 1] = EOC
        nxt += count
        return first

    root = chain(root_clusters)
    placed = []
    for name, sfn in plan:
        data = files[name]
        first = chain(-(-len(data) // cb))
        dir_entries += _lfn_entries(name, lfn_checksum(sfn))
        dir_entries.append(_sfn_entry(sfn, ATTR_ARCHIVE, first, len(data), when))
        placed.append((first, data))
    root_data = b"".join(dir_entries).ljust(root_clusters * cb, b"\0")

    hidden = offset // SECTOR if hidden_sectors is None else hidden_sectors
    boot = bytearray(SECTOR)
    boot[0:3] = b"\xeb\x58\x90"
    boot[3:11] = b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", boot, 11, SECTOR, g["spc"], RESERVED, FATS, 0, 0, 0xF8, 0, 63, 255,
                     hidden, sectors)
    struct.pack_into("<IHHIHH", boot, 36, g["fat_sectors"], 0, 0, root, 1, 6)
    struct.pack_into("<BBBI11s8s", boot, 64, 0x80, 0, 0x29, volume_id & 0xFFFFFFFF, label_bytes, b"FAT32   ")
    boot[510:512] = b"\x55\xaa"
    info = bytearray(SECTOR)
    struct.pack_into("<I", info, 0, 0x41615252)
    struct.pack_into("<III", info, 484, 0x61417272, g["clusters"] - (nxt - 2), nxt)
    struct.pack_into("<I", info, 508, 0xAA550000)

    def put(sector: int, data: bytes) -> None:
        f.seek(offset + sector * SECTOR)
        f.write(data)

    put(0, bytes(RESERVED * SECTOR))
    put(0, bytes(boot))
    put(1, bytes(info))
    put(6, bytes(boot))
    put(7, bytes(info))
    table = struct.pack(f"<{len(fat)}I", *fat).ljust(g["fat_sectors"] * SECTOR, b"\0")
    for i in range(FATS):
        put(RESERVED + i * g["fat_sectors"], table)

    def cluster_offset(c: int) -> int:
        return offset + (g["data_start"] + (c - 2) * g["spc"]) * SECTOR

    f.seek(cluster_offset(root))
    f.write(root_data)
    for first, data in placed:
        if data:
            f.seek(cluster_offset(first))
            f.write(data)
    return {**g, "used_clusters": nxt - 2, "root_cluster": root}


# ---- reading ---------------------------------------------------------------------------------

def bpb(f: BinaryIO, offset: int) -> dict:
    f.seek(offset)
    boot = f.read(SECTOR)
    if boot[510:512] != b"\x55\xaa":
        raise ValueError("no FAT boot sector")
    (bps, spc, reserved, fats, root_entries, total16, _media, fat16, _spt, _heads, _hidden,
     total32) = struct.unpack_from("<HBHBHHBHHHII", boot, 11)
    fat_sectors, _flags, _ver, root, _info, _backup = struct.unpack_from("<IHHIHH", boot, 36)
    if bps != SECTOR or root_entries or fat16 or total16 or not spc or not fats:
        raise ValueError("not a FAT32 file system with 512-byte sectors")
    volume_id, label, kind = struct.unpack_from("<I11s8s", boot, 67)
    return {"spc": spc, "reserved": reserved, "fats": fats, "fat_sectors": fat_sectors, "root": root,
            "sectors": total32, "volume_id": volume_id, "label": label.decode("ascii", "replace").strip(),
            "type": kind.decode("ascii", "replace").strip(),
            "data_start": reserved + fats * fat_sectors}


def read_files(f: BinaryIO, offset: int) -> dict:
    """{name: bytes} for the regular files in the root directory, with long names where present."""
    p = bpb(f, offset)
    cb = p["spc"] * SECTOR
    f.seek(offset + p["reserved"] * SECTOR)
    fat_raw = f.read(p["fat_sectors"] * SECTOR)
    limit = len(fat_raw) // 4

    def clusters(first: int) -> list:
        found, c = [], first
        while 2 <= c < 0x0FFFFFF8:
            if c >= limit or len(found) > limit:
                raise ValueError("broken FAT chain")
            found.append(c)
            c = struct.unpack_from("<I", fat_raw, c * 4)[0] & 0x0FFFFFFF
        return found

    def read_chain(first: int, size: int | None = None) -> bytes:
        out = bytearray()
        for c in clusters(first):
            f.seek(offset + (p["data_start"] + (c - 2) * p["spc"]) * SECTOR)
            out += f.read(cb)
        if size is not None and len(out) < size:
            raise ValueError(f"a file is cut short: {len(out)} of {size} bytes")
        return bytes(out if size is None else out[:size])

    root = read_chain(p["root"])
    found, lfn, lfn_sum = {}, [], None
    for pos in range(0, len(root), ENTRY):
        e = root[pos:pos + ENTRY]
        if e[0] == 0:
            break
        if e[0] == 0xE5:
            lfn = []
            continue
        if e[11] == ATTR_LFN:
            if e[0] & 0x40:
                lfn, lfn_sum = [], e[13]
            lfn.insert(0, e[1:11] + e[14:26] + e[28:32])
            continue
        attr = e[11]
        if attr & (ATTR_VOLUME | ATTR_DIR):
            lfn = []
            continue
        sfn = e[0:11]
        if lfn and lfn_sum == lfn_checksum(sfn):
            name = b"".join(lfn).decode("utf-16-le").split("\0")[0]
        else:
            base, ext = sfn[:8].decode("ascii", "replace").rstrip(), sfn[8:].decode("ascii", "replace").rstrip()
            if e[12] & 0x08:
                base = base.lower()
            if e[12] & 0x10:
                ext = ext.lower()
            name = base + ("." + ext if ext else "")
        lfn = []
        first = struct.unpack_from("<H", e, 20)[0] << 16 | struct.unpack_from("<H", e, 26)[0]
        size = struct.unpack_from("<I", e, 28)[0]
        found[name] = read_chain(first, size)
    return found
