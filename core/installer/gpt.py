"""Append a partition to a GPT disk image in place, updating both tables and their CRCs (512-byte sectors)."""
from __future__ import annotations

import contextlib
import io
import os
import struct
import uuid
import zlib
from typing import BinaryIO

SECTOR = 512
HEADER = struct.Struct("<8sIIIIQQQQ16sQIII")  # UEFI 2.10 table 5-5, 92 bytes
ENTRY = struct.Struct("<16s16sQQQ72s")  # UEFI 2.10 table 5-6, 128 bytes


def _read_header(f: BinaryIO, lba: int) -> list:
    f.seek(lba * SECTOR)
    raw = f.read(SECTOR)
    if len(raw) < HEADER.size:
        raise ValueError(f"no GPT header at LBA {lba}")
    hdr = list(HEADER.unpack_from(raw))
    if hdr[0] != b"EFI PART" or hdr[2] != HEADER.size or hdr[12] != ENTRY.size:
        raise ValueError(f"no GPT header at LBA {lba}")
    if zlib.crc32(raw[:16] + bytes(4) + raw[20 : HEADER.size]) != hdr[3]:
        raise ValueError(f"GPT header CRC mismatch at LBA {lba}")
    return hdr


def _write_header(f: BinaryIO, hdr: list, entries_crc: int) -> None:
    hdr[13] = entries_crc
    hdr[3] = 0
    hdr[3] = zlib.crc32(HEADER.pack(*hdr))
    f.seek(hdr[5] * SECTOR)
    f.write(HEADER.pack(*hdr))


def partitions(f: BinaryIO) -> list[dict]:
    """Used entries of a verified primary GPT, in table order; GUIDs as upper-case UUID strings."""
    primary = _read_header(f, 1)
    f.seek(primary[10] * SECTOR)
    table = f.read(primary[11] * ENTRY.size)
    if len(table) < primary[11] * ENTRY.size:
        raise ValueError("GPT partition entry table is truncated")
    if zlib.crc32(table) != primary[13]:
        raise ValueError("GPT partition entry CRC mismatch")
    found = []
    for i in range(primary[11]):
        kind, guid, first, last, _attrs, name = ENTRY.unpack_from(table, i * ENTRY.size)
        if any(kind):
            found.append({"index": i + 1, "type": str(uuid.UUID(bytes_le=kind)).upper(),
                          "guid": str(uuid.UUID(bytes_le=guid)).upper(), "first_lba": first, "last_lba": last,
                          "name": name.decode("utf-16-le").rstrip("\0")})
    return found


def disk_guid(f: BinaryIO) -> str:
    return str(uuid.UUID(bytes_le=_read_header(f, 1)[9])).upper()


def entries(f: BinaryIO) -> list[dict]:
    """partitions() plus each entry's attribute bits."""
    primary = _read_header(f, 1)
    f.seek(primary[10] * SECTOR)
    table = f.read(primary[11] * ENTRY.size)
    found = partitions(f)
    for p in found:
        p["attrs"] = ENTRY.unpack_from(table, (p["index"] - 1) * ENTRY.size)[4]
    return found


def write_table(f: BinaryIO, total_sectors: int, parts: list[dict], guid: uuid.UUID,
                count: int = 128) -> None:
    """Write a protective MBR and both GPT copies for a disk of total_sectors.

    parts are dicts with type, guid, first_lba, last_lba, name and optional attrs, in table order.
    """
    table_sectors = count * ENTRY.size // SECTOR
    first_usable, last_usable = 2 + table_sectors, total_sectors - 2 - table_sectors
    table = bytearray(count * ENTRY.size)
    if len(parts) > count:
        raise ValueError("too many partitions")
    spans = []
    for i, p in enumerate(parts):
        if not first_usable <= p["first_lba"] <= p["last_lba"] <= last_usable:
            raise ValueError(f"partition {i + 1} is outside the usable area")
        spans.append((p["first_lba"], p["last_lba"]))
        ENTRY.pack_into(table, i * ENTRY.size, uuid.UUID(p["type"]).bytes_le, uuid.UUID(p["guid"]).bytes_le,
                        p["first_lba"], p["last_lba"], p.get("attrs", 0),
                        p.get("name", "").encode("utf-16-le")[:72].ljust(72, b"\0"))
    spans.sort()
    if any(a[1] >= b[0] for a, b in zip(spans, spans[1:])):
        raise ValueError("partitions overlap")
    mbr = bytearray(SECTOR)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x00\x02\x00", 0xEE, b"\xff\xff\xff", 1,
                     min(total_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"
    crc = zlib.crc32(table)
    backup_table = total_sectors - 1 - table_sectors
    f.seek(0)
    f.write(mbr)
    for at in (2, backup_table):
        f.seek(at * SECTOR)
        f.write(table)
    f.flush()
    with contextlib.suppress(io.UnsupportedOperation):  # a header must never be on the drive before what it speaks of
        os.fsync(f.fileno())
    for cur, other, at in ((1, total_sectors - 1, 2), (total_sectors - 1, 1, backup_table)):
        hdr = [b"EFI PART", 0x10000, HEADER.size, 0, 0, cur, other, first_usable, last_usable, guid.bytes_le,
               at, count, ENTRY.size, crc]
        _write_header(f, hdr, crc)
        f.seek(cur * SECTOR + HEADER.size)
        f.write(bytes(SECTOR - HEADER.size))


def add_partition(f: BinaryIO, size_bytes: int, type_guid: str, name: str,
                  align_bytes: int = 1 << 20, unique_guid: uuid.UUID | None = None) -> tuple[int, int]:
    """Add a partition that ends at the last usable LBA; returns its (first, last) LBA."""
    primary = _read_header(f, 1)
    backup = _read_header(f, primary[6])
    count = primary[11]
    f.seek(primary[10] * SECTOR)
    table = bytearray(f.read(count * ENTRY.size))
    if zlib.crc32(table) != primary[13] or backup[13] != primary[13]:
        raise ValueError("GPT partition entry CRC mismatch")

    entries = [list(ENTRY.unpack_from(table, i * ENTRY.size)) for i in range(count)]
    used = [e for e in entries if any(e[0])]
    free = next((i for i, e in enumerate(entries) if not any(e[0])), None)
    if free is None:
        raise ValueError("no free GPT entry")

    align = align_bytes // SECTOR
    first = (primary[8] + 1 - size_bytes // SECTOR) // align * align
    last = first + size_bytes // SECTOR - 1
    if size_bytes % SECTOR or first < primary[7] or any(e[3] >= first for e in used):
        raise ValueError(f"no room for {size_bytes} B at the end of the disk")

    guid = unique_guid or uuid.uuid4()
    ENTRY.pack_into(table, free * ENTRY.size, uuid.UUID(type_guid).bytes_le, guid.bytes_le,
                    first, last, 0, name.encode("utf-16-le").ljust(72, b"\0"))
    crc = zlib.crc32(table)
    for hdr in (primary, backup):
        f.seek(hdr[10] * SECTOR)
        f.write(table)
        _write_header(f, hdr, crc)
    return first, last
