"""Set the xART role on the iSC container's xART volume inside a detached image file.

From Pectin (github.com/Cosmo/pectin, 093ac1c) by Cosmo; used with permission.

newfs_apfs and diskutil can't create a volume with the xART role on a Mac (it needs the
com.apple.private.apfs.xart entitlement), so the volume is created without a role and its
superblock is edited here. Only call this on a regular image file that is not attached.
"""
from __future__ import annotations

import mmap
import struct
from pathlib import Path
from uuid import UUID

BLOCK = 4096
XART_ROLE = 4 << 6  # APFS_VOL_ROLE_XART, Apple File System Reference
ROLE_OFFSET = 0x3C4  # apfs_superblock_t.apfs_role
UUID_OFFSET = 0xF0  # apfs_superblock_t.apfs_vol_uuid
NAME_OFFSET = 0x2C0  # apfs_superblock_t.apfs_volname


def checksum(block: bytes) -> bytes:
    """Fletcher-64 over an APFS object, excluding its own first eight bytes."""
    mod = 2**32 - 1
    total = weighted = 0
    for (word,) in struct.iter_unpack("<I", block[8:]):
        total += word
        weighted += total
    low = mod - (total + weighted) % mod
    return struct.pack("<II", low, mod - (total + low) % mod)


def assign_xart(image: Path, volume: UUID, offset: int = 0, length: int | None = None) -> int:
    """Write the xART role into every copy of the volume's superblock; returns the copy count.

    offset/length select the iSC container inside a larger disk image. Every candidate is
    checked before any is changed, so a mismatch leaves the file untouched.
    """
    if not image.is_file() or image.is_symlink():
        raise ValueError(f"expected a regular image file: {image}")
    if offset % mmap.ALLOCATIONGRANULARITY or offset % BLOCK:
        raise ValueError(f"container offset {offset:#x} is not page aligned")
    with image.open("r+b") as f:
        size = f.seek(0, 2)
        if length is None:
            length = size - offset
        if length < 2 * BLOCK or length % BLOCK or offset + length > size:
            raise ValueError("container range is outside the image")
        with mmap.mmap(f.fileno(), length, offset=offset) as raw:
            if raw[32:36] != b"NXSB" or struct.unpack_from("<I", raw, 36)[0] != BLOCK:
                raise ValueError("no 4 KiB APFS container at the given offset")
            updates = {}
            pos = raw.find(b"APSB")
            while pos >= 0:
                start = pos - 32
                pos = raw.find(b"APSB", pos + 4)
                if start % BLOCK:
                    continue
                block = bytearray(raw[start:start + BLOCK])
                if block[UUID_OFFSET:UUID_OFFSET + 16] != volume.bytes:
                    continue
                role = struct.unpack_from("<H", block, ROLE_OFFSET)[0]
                if block[:8] != checksum(block) or block[NAME_OFFSET:NAME_OFFSET + 5] != b"xART\0":
                    raise ValueError(f"unexpected xART superblock at container block {start // BLOCK}")
                if role == XART_ROLE:
                    continue
                if role != 0:
                    raise ValueError(f"xART volume already has role {role:#x}")
                struct.pack_into("<H", block, ROLE_OFFSET, XART_ROLE)
                block[:8] = checksum(block)
                updates[start] = block
            for start, block in updates.items():
                raw[start:start + BLOCK] = block
            raw.flush()
    return len(updates)


def volume_roles(image: Path, offset: int, length: int) -> dict:
    """{volume name: sorted roles} from the valid volume superblocks of a container, read-only.

    Every checkpoint copy is looked at, so a volume whose copies disagree lists more than one role.
    """
    found: dict = {}
    if offset % mmap.ALLOCATIONGRANULARITY:
        raise ValueError(f"container offset {offset:#x} is not page aligned")
    with image.open("rb") as f, mmap.mmap(f.fileno(), length, offset=offset, access=mmap.ACCESS_READ) as raw:
        if raw[32:36] != b"NXSB":
            raise ValueError("no APFS container at the given offset")
        pos = raw.find(b"APSB")
        while pos >= 0:
            start = pos - 32
            pos = raw.find(b"APSB", pos + 4)
            if start % BLOCK:
                continue
            block = raw[start:start + BLOCK]
            if block[:8] != checksum(block):
                continue
            name = block[NAME_OFFSET:NAME_OFFSET + 256].split(b"\0")[0].decode("utf-8", "replace")
            roles = found.setdefault(name, set())
            roles.add(struct.unpack_from("<H", block, ROLE_OFFSET)[0])
    return {name: sorted(roles) for name, roles in found.items()}


def checkpoint_ranges(container: bytes) -> list[tuple[int, int]]:
    """Byte ranges of the checkpoint descriptor and data areas, relative to the container.

    A drive written with only the image's allocated extents keeps whatever was there before in
    the holes. APFS picks the newest valid checkpoint in these areas, so they are always written
    in full. Returns [] for a non-contiguous (B-tree) area; the caller then falls back.
    """
    if container[32:36] != b"NXSB":
        raise ValueError("not an APFS container superblock")
    block_size = struct.unpack_from("<I", container, 0x24)[0]
    desc_blocks, data_blocks, desc_base, data_base = struct.unpack_from("<IIQQ", container, 0x68)
    if (desc_blocks | data_blocks) & 0x80000000:
        return []
    return [(desc_base * block_size, desc_blocks * block_size), (data_base * block_size, data_blocks * block_size)]
