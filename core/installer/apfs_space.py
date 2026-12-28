"""Which blocks an APFS container uses, from its space manager. Read-only, after the Apple File System Reference.

A block that is in use and all zeros may be a hole in a disk image. install_drive.py has to write it all the same,
or the drive's old bytes show up inside a file. Anything here that isn't as expected raises ValueError: a range
left out would do just that, so the caller then has to treat every block as used.

Path to the bitmaps: the newest container superblock in the checkpoint descriptor area, the mapping blocks of that
checkpoint, the space manager in the checkpoint data area, its chunk-info blocks (through chunk-info address blocks
in a large container), and one bitmap block per chunk. A chunk without a bitmap is entirely free.
"""
from __future__ import annotations

import struct

from apfs_xart import checksum

BLOCK = 4096
NX_SUPERBLOCK, SPACEMAN, CAB, CIB, CHECKPOINT_MAP = 0x01, 0x05, 0x06, 0x07, 0x0C  # object types
FUSION = 0x100  # nx_incompatible_features
COUNT = 0x000FFFFF  # CI_COUNT_MASK


def _object(data: bytes, kind: int, what: str) -> bytes:
    if len(data) < BLOCK or data[:8] != checksum(data) or struct.unpack_from("<I", data, 24)[0] & 0xFFFF != kind:
        raise ValueError(f"{what} is damaged or isn't one")
    return data


def allocated(read, size: int) -> list:
    """(start, end) byte ranges in use, relative to the container. read(offset, length) reads from the container,
    size is the length of its partition."""
    def block(number: int, count: int = 1) -> bytes:
        if number < 0 or (number + count) * BLOCK > size:
            raise ValueError(f"block {number} is outside the partition")
        data = read(number * BLOCK, count * BLOCK)
        if len(data) != count * BLOCK:
            raise ValueError(f"short read at block {number}")
        return data

    first = block(0)
    if first[32:36] != b"NXSB" or struct.unpack_from("<I", first, 36)[0] != BLOCK:
        raise ValueError("no container with 4 KiB blocks")
    desc_blocks, data_blocks, desc_base, data_base = struct.unpack_from("<IIQQ", first, 104)
    if not 0 < desc_blocks <= 0x10000 or not 0 < data_blocks <= 0x100000:
        raise ValueError("the checkpoint areas aren't contiguous")

    newest, xid = None, 0
    for number in range(desc_base, desc_base + desc_blocks):
        data = block(number)
        if data[32:36] == b"NXSB" and data[:8] == checksum(data) and struct.unpack_from("<Q", data, 16)[0] > xid:
            newest, xid = data, struct.unpack_from("<Q", data, 16)[0]
    if newest is None:
        raise ValueError("no valid checkpoint")
    _object(newest, NX_SUPERBLOCK, "the container superblock")
    total = struct.unpack_from("<Q", newest, 40)[0]
    if struct.unpack_from("<Q", newest, 64)[0] & FUSION or not 0 < total <= size // BLOCK:
        raise ValueError("a Fusion container, or one larger than its partition")
    index, length = struct.unpack_from("<II", newest, 136)
    wanted = struct.unpack_from("<Q", newest, 152)[0]  # nx_spaceman_oid

    spaceman = None
    for i in range(min(length, desc_blocks) - 1):  # the checkpoint's last block is its superblock
        data = _object(block(desc_base + (index + i) % desc_blocks), CHECKPOINT_MAP, "a checkpoint map")
        count = struct.unpack_from("<I", data, 36)[0]
        if struct.unpack_from("<Q", data, 16)[0] != xid or 40 + 40 * count > BLOCK:
            raise ValueError("a checkpoint map belongs to another checkpoint")
        for at in range(40, 40 + 40 * count, 40):
            kind, _, length_, _, _, oid, address = struct.unpack_from("<IIIIQQQ", data, at)
            if oid == wanted and kind & 0xFFFF == SPACEMAN:
                if not length_ or length_ % BLOCK or length_ // BLOCK > data_blocks:
                    raise ValueError("the space manager has an impossible size")
                spaceman = b"".join(block(data_base + (address - data_base + n) % data_blocks)
                                    for n in range(length_ // BLOCK))
    if spaceman is None:
        raise ValueError("the checkpoint has no space manager")
    _object(spaceman, SPACEMAN, "the space manager")
    block_size, per_chunk = struct.unpack_from("<II", spaceman, 32)
    blocks, chunks, cib_count, cab_count = struct.unpack_from("<QQII", spaceman, 48)
    offset = struct.unpack_from("<I", spaceman, 80)[0]  # sm_dev[SD_MAIN].sm_addr_offset
    if block_size != BLOCK or not 0 < per_chunk <= 8 * BLOCK or blocks != total or \
            chunks != -(-blocks // per_chunk) or struct.unpack_from("<Q", spaceman, 96)[0] or \
            not 0 < cib_count <= chunks or cab_count > cib_count:
        raise ValueError("the space manager describes something else than one plain device")

    def addresses(data: bytes, at: int, count: int) -> tuple:
        if at + 8 * count > len(data):
            raise ValueError("a list of addresses runs past its object")
        return struct.unpack_from(f"<{count}Q", data, at)

    if cab_count:
        cibs = []
        for i, address in enumerate(addresses(spaceman, offset, cab_count)):
            data = _object(block(address), CAB, "a chunk-info address block")
            number, count = struct.unpack_from("<II", data, 32)
            if number != i:
                raise ValueError("chunk-info address blocks out of order")
            cibs += addresses(data, 40, count)
    else:
        cibs = addresses(spaceman, offset, cib_count)
    if len(cibs) != cib_count:
        raise ValueError("chunk-info blocks are missing")

    found, chunk = [], 0
    for i, address in enumerate(cibs):
        data = _object(block(address), CIB, "a chunk-info block")
        number, count = struct.unpack_from("<II", data, 32)
        if number != i or 40 + 32 * count > BLOCK:
            raise ValueError("chunk-info blocks out of order")
        for at in range(40, 40 + 32 * count, 32):
            _, start, used_of, free, bitmap = struct.unpack_from("<QQIIQ", data, at)
            here = min(per_chunk, blocks - start)
            if start != chunk * per_chunk or used_of & COUNT != here:
                raise ValueError(f"chunk {chunk} isn't where it should be")
            bits = int.from_bytes(block(bitmap), "little") & ((1 << here) - 1) if bitmap else 0
            if bin(bits).count("1") != here - (free & COUNT):
                raise ValueError(f"chunk {chunk}: its bitmap and its free count disagree")
            _runs(found, bits, start)
            chunk += 1
    if chunk != chunks:
        raise ValueError("chunks are missing")
    if not found or found[0][0] != 0:
        raise ValueError("the container superblock isn't marked as used")
    return [(a * BLOCK, b * BLOCK) for a, b in found]


def _runs(found: list, bits: int, base: int) -> None:
    """Append the runs of set bits to found as [first, end) block numbers, joined across chunks."""
    at = base
    while bits:
        skip = (bits & -bits).bit_length() - 1
        bits >>= skip
        length = (~bits & (bits + 1)).bit_length() - 1
        bits >>= length
        at += skip
        if found and found[-1][1] == at:
            found[-1] = (found[-1][0], at + length)
        else:
            found.append((at, at + length))
        at += length
