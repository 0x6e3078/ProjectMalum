"""Write an APFS container without macOS: new volumes from File trees, next to a volume that is already there.

Restore images hold macOS's System volume in a container of their own. A copy of that image at the start of the
new container leaves System at the same block numbers, so adopt() only has to register it; all other metadata
(checkpoint, space manager, object map, the other volumes) is new and lies behind the copy. A cryptex image copied
into reserve()d space gives its files the same way, without copying each one.

Written from Apple's "Apple File System Reference" and from containers that macOS 27 made; no code of another APFS
implementation was used. The kernel refuses a container whose free queues don't have the limits it computes itself;
queue_limits() is its rule, found by trying sizes from 4 GiB to 1.3 TB.
"""
from __future__ import annotations

import os
import struct
import time
import uuid
import zlib

import apfs_tree as tree
from apfs_files import FORK, IFDIR, IFLNK, IFMT, IFREG, XF_NAME, XF_SPARSE, XF_STREAM, File, Stream
from apfs_read import (BLOCK, CHECKPOINT_MAP, CIB, CONTAINER_SB, DIR_ENTRY, EPHEMERAL, FILE_EXTENT, FIRST_ID,
                       ID_MASK, INODE, NX_SUPERBLOCK, OBJECT, OMAP, PHYSICAL, PRIVATE_DIR, REAPER, ROOT_DIR, SIBLING,
                       SIBLING_MAP, SPACE_MANAGER, SPACEMAN, STREAM_ID, VOLUME, VOLUME_SB, XATTR, ApfsError, Volume,
                       name_field, offset_of, pack, record_order, seal)

CHUNK, CHUNKS_PER_CIB, POOL_BITMAPS = 32768, 126, 16  # blocks per space manager chunk, chunks per info block
MAX_BLOCKS = 10800 * CHUNK  # 1.3 TB; a larger container needs a second block per internal-pool bitmap
SYSTEM, PREBOOT, VM, DATA, XART, HARDWARE = 0x1, 0x10, 0x8, 0x40, 0x100, 0x140  # apfs_role
NAME = b"Project Malum"
INODE_VALUE = struct.Struct("<QQQQQQQiIIIIIHHQ")
# Checkpoint areas newfs_apfs makes: (container blocks from, descriptor blocks, data blocks).
AREAS = ((524288, 24, 1964), (786432, 36, 2940), (1048576, 48, 4112), (1572864, 56, 5136), (2097152, 68, 6160),
         (3145728, 88, 8208), (4194304, 108, 10256), (5242880, 128, 12304), (6291456, 148, 14352),
         (7340032, 168, 16400), (8126464, 184, 17936), (10485760, 228, 22544), (12582912, 268, 26648),
         (15466496, 280, 27672), (62390272, 280, 27684), (124780544, 280, 27704), (244056064, 280, 27740))
MIN_BLOCKS = AREAS[0][0]


def queue_limits(blocks: int, pool_blocks: int) -> tuple:
    """Node limits of the internal pool's and of the main free queue: 142 records fit a root node, and a tree of two
    leaves needs a root as well."""
    pool = max(1, -(-pool_blocks // (8 * 142)))
    return 3 if pool == 2 else pool, 512 if blocks >= 1 << 20 else -(-blocks // (16 * 142))


def write_all(fd: int, data: bytes, offset: int) -> None:
    view = memoryview(data)
    while view:
        written = os.pwrite(fd, view, offset)
        if not written:
            raise OSError("nothing could be written")
        view, offset = view[written:], offset + written


class Blocks:
    """Hands out free blocks from a start upwards, and knows every block in use."""

    def __init__(self, start: int, end: int) -> None:
        self.next, self.end, self.bitmaps = start, end, {}

    def mark(self, start: int, count: int = 1) -> None:
        if start < 0 or count < 1 or start + count > self.end:
            raise ApfsError(f"blocks {start}+{count} are outside the container")
        while count:
            chunk, bit = divmod(start, CHUNK)
            size = min(count, CHUNK - bit)
            bitmap = self.bitmaps.setdefault(chunk, bytearray(BLOCK))
            low, high = bit >> 3, (bit + size + 7) >> 3
            wanted = ((1 << size) - 1) << (bit & 7)
            present = int.from_bytes(bitmap[low:high], "little")
            if present & wanted:
                raise ApfsError(f"block {start} or one of the next {size} is used twice")
            bitmap[low:high] = (present | wanted).to_bytes(high - low, "little")
            start, count = start + size, count - size

    def reserve(self, count: int) -> int:
        """Space that only counts as used where it's marked later."""
        start = self.next
        if start + count > self.end:
            raise ApfsError("the drive is too small")
        self.next += count
        return start

    def take(self, count: int = 1) -> int:
        start = self.reserve(count)
        self.mark(start, count)
        return start


class Records:
    """File-system records of new files, whose contents are written on the way."""

    def __init__(self, writer: ContainerWriter, next_id: int) -> None:
        self.writer, self.next_id = writer, next_id
        self.records: dict = {}  # {key: value}
        self.extents: dict = {}  # {key: value} of the extent reference tree
        self.files = self.folders = self.links = self.data_blocks = 0

    def new_id(self) -> int:
        self.next_id += 1
        return self.next_id - 1

    def put(self, oid: int, kind: int, sub: bytes, value: bytes) -> None:
        self.records[struct.pack("<Q", kind << 60 | oid) + sub] = value

    def entry(self, parent: int, name: bytes, target: int, added: int, kind: int, sibling: int | None = None) -> None:
        extra = b"" if sibling is None else _xfields([(1, 2, struct.pack("<Q", sibling))])
        self.put(parent, DIR_ENTRY, struct.pack("<I", name_field(name)) + name,
                 struct.pack("<QQH", target, added, kind) + extra)

    def stream(self, oid: int, owner: int, stream: Stream) -> int:
        """Place a stream's contents and add its extents; returns the bytes in holes."""
        self.writer.place(stream)
        holes = 0
        for offset, length, block in stream.extents:
            self.put(oid, FILE_EXTENT, struct.pack("<Q", offset), struct.pack("<QQQ", length, block, 0))
            if block:
                self.extents[struct.pack("<Q", 2 << 60 | block)] = struct.pack("<QQi", 1 << 60 | length // BLOCK, owner, 1)
                self.data_blocks += length // BLOCK
            else:
                holes += length
        return holes

    def inode(self, file: File, oid: int, parent: int, name: bytes, count: int) -> None:
        fields = [*file.extra, (XF_NAME, 2, name)]
        if file.data and file.data.size:
            holes = self.stream(oid, oid, file.data)
            self.put(oid, STREAM_ID, b"", struct.pack("<I", 1))
            fields.append((XF_STREAM, 0x20, _stream_value(file.data, file.data.size)))
            if holes:
                fields.append((XF_SPARSE, 0x28, struct.pack("<Q", holes)))
        self.put(oid, INODE, b"", INODE_VALUE.pack(
            parent, oid, *file.times, file.flags, count, file.protection, file.generation, file.bsd_flags, file.uid,
            file.gid, file.mode, 0, file.plain_size) + _xfields(fields))
        for key, (flags, value) in file.xattrs.items():
            if isinstance(value, Stream):
                stream = self.new_id()
                self.stream(stream, oid if key == FORK else stream, value)
                value = struct.pack("<Q", stream) + _stream_value(value, 0)
            self.put(oid, XATTR, struct.pack("<H", len(key)) + key, struct.pack("<HH", flags, len(value)) + value)

    def add(self, folder: int, children: dict) -> None:
        """Everything in children, {name: (File, time added)}, into the directory with the object id folder."""
        found, links, waiting = {}, {}, [(folder, children)]
        for parent, entries in waiting:  # grows while it runs
            for name, (file, added) in entries.items():
                if id(file) not in found:
                    found[id(file)] = file
                    links[id(file)] = (self.new_id(), [])
                    if file.children is not None:
                        waiting.append((links[id(file)][0], file.children))
                links[id(file)][1].append((parent, name, added))
        for key, file in found.items():
            oid, places = links[key]
            kind = (file.mode & IFMT) >> 12
            if file.mode & IFMT not in (IFDIR, IFREG, IFLNK):
                raise ApfsError(f"{places[0][1]!r} is neither a file, a directory nor a symbolic link")
            self.files += kind == IFREG >> 12
            self.folders += kind == IFDIR >> 12
            self.links += kind == IFLNK >> 12
            for parent, name, added in places:
                sibling = None
                if len(places) > 1:
                    sibling = self.new_id()
                    self.put(oid, SIBLING, struct.pack("<Q", sibling), struct.pack("<QH", parent, len(name)) + name)
                    self.put(sibling, SIBLING_MAP, b"", struct.pack("<Q", oid))
                self.entry(parent, name, oid, added, kind, sibling)
            parent, name, _ = places[0]
            self.inode(file, oid, parent, name, len(places) if file.children is None else len(file.children))


def _stream_value(stream: Stream, written: int) -> bytes:
    return struct.pack("<5Q", stream.size, sum(length for _, length, _ in stream.extents), 0, written, 0)


def _xfields(fields: list) -> bytes:
    data = b"".join(value + bytes(-len(value) % 8) for _, _, value in fields)
    return (struct.pack("<HH", len(fields), len(data)) +
            b"".join(struct.pack("<BBH", kind, flags, len(value)) for kind, flags, value in fields) + data)


class ContainerWriter:
    """One new container of `blocks` blocks at byte `offset` of an open file or drive.

    Nothing points at the new container before finish(): until then block 0 is empty, so an interrupted run leaves
    a partition that no system takes for a volume.
    first_free, xid and next_oid keep clear of a container that was copied to the start (see adopt()).
    """

    def __init__(self, file, offset: int, blocks: int, first_free: int = 1, xid: int = 1, next_oid: int = 0) -> None:
        if not MIN_BLOCKS <= blocks <= MAX_BLOCKS:
            raise ApfsError(f"a container of {blocks} blocks isn't supported")
        self.fd, self.offset, self.block_count, self.xid = file.fileno(), offset, blocks, xid
        self.next_oid = max(next_oid, 1024)
        self.now = time.time_ns()
        self.volumes: list = []  # [(object id, block of its superblock)]
        self.written: dict = {}  # {block: CRC-32}, for read_back()
        self.crypto = struct.pack("<HHIIIHH", 5, 0, 0, 6, 0x1A441324, 1, 0)  # unencrypted: key class 6, version 1
        self.spaceman, self.reaper, self.pool_queue, self.main_queue = (self.new_oid() for _ in range(4))
        self.chunks = -(-blocks // CHUNK)
        self.cibs = -(-self.chunks // CHUNKS_PER_CIB)
        self.pool_size = 3 * (self.chunks + self.cibs)
        self.space = Blocks(first_free, blocks)
        self.space.mark(0)
        self.write(0, bytes(BLOCK))
        self.desc_size, self.data_size = next((d, n) for size, d, n in reversed(AREAS) if size <= blocks)
        self.desc, self.data = self.space.take(self.desc_size), self.space.take(self.data_size)
        self.pool_bitmaps, self.pool = self.space.take(POOL_BITMAPS), self.space.take(self.pool_size)
        # A drive that was used before may hold an old checkpoint right here, with a higher transaction id.
        self.write(self.desc, bytes(self.desc_size * BLOCK))

    def new_oid(self) -> int:
        self.next_oid += 1
        return self.next_oid - 1

    def write(self, block: int, data: bytes) -> None:
        if block < 0 or len(data) % BLOCK or block + len(data) // BLOCK > self.block_count:
            raise ApfsError(f"a write to block {block} that doesn't fit the container")
        write_all(self.fd, data, self.offset + block * BLOCK)
        for i in range(0, len(data), BLOCK):
            self.written[block + i // BLOCK] = zlib.crc32(data[i:i + BLOCK])

    def read_back(self) -> int:
        """Compare every block that was written with what the drive has now; returns how many there were."""
        waiting = sorted(self.written)
        while waiting:
            count = 1
            while count < min(1024, len(waiting)) and waiting[count] == waiting[0] + count:
                count += 1
            data = os.pread(self.fd, count * BLOCK, self.offset + waiting[0] * BLOCK)
            for i in range(count):
                if zlib.crc32(data[i * BLOCK:(i + 1) * BLOCK]) != self.written[waiting[i]]:
                    raise ApfsError(f"block {waiting[i]} reads back differently")
            waiting = waiting[count:]
        return len(self.written)

    def write_object(self, block: int, oid: int, kind: int, body: bytes) -> None:
        head = struct.pack("<8xQQII", oid, self.xid, kind, 0)
        self.write(block, seal(head + body + bytes(BLOCK - OBJECT - len(body))))

    def place(self, stream: Stream) -> None:
        """Make sure a stream's contents are in the container and its blocks are marked."""
        if stream.extents is not None:
            for _, length, block in stream.extents:
                if block:
                    self.space.mark(block, length // BLOCK)
            return
        stream.extents, end = [], 0
        for offset, source in stream.chunks:
            length = len(source) if isinstance(source, bytes) else source[2]
            count = -(-length // BLOCK)
            if not count:
                continue
            if offset > end:
                stream.extents.append((end, offset - end, 0))
            block = self.space.take(count)
            if isinstance(source, bytes):
                self.write(block, source + bytes(-length % BLOCK))
            else:
                container, first, _ = source
                for i in range(0, count, 1024):
                    self.write(block + i, container.read(first + i, min(1024, count - i)))
            stream.extents.append((offset, count * BLOCK, block))
            end = offset + count * BLOCK
        size = -(-stream.size // BLOCK) * BLOCK
        if size > end:
            stream.extents.append((end, size - end, 0))

    def _physical(self) -> tree.Target:
        def allocate(_oid):
            block = self.space.take()
            return block, block
        return tree.Target(allocate, self.write, self.xid)

    def _virtual(self, objects: dict) -> tree.Target:
        """Nodes of a file-system tree, which are found through the object map objects."""
        def allocate(oid):
            oid, block = self.new_oid() if oid is None else oid, self.space.take()
            objects[oid] = (self.xid, block)
            return oid, block
        return tree.Target(allocate, self.write, self.xid)

    def _object_map(self, objects: dict, flags: int = 0) -> tuple:
        """Returns (block of the object map, blocks it uses)."""
        block = self.space.take()
        items = [(struct.pack("<QQ", oid, xid), struct.pack("<IIQ", 0, BLOCK, at))
                 for oid, (xid, at) in sorted(objects.items())]
        root, nodes = tree.build(tree.OBJECTS, items, self._physical())
        self.write_object(block, block, PHYSICAL | OMAP,
                          struct.pack("<IIIIQQQQQ", flags, 0, PHYSICAL | 2, PHYSICAL | 2, root, 0, 0, 0, 0))
        return block, nodes + 1

    def volume(self, name: str, role: int, root: File | None = None, volume_id: uuid.UUID | None = None,
               group: uuid.UUID | None = None) -> None:
        """Write a new case-insensitive volume with the tree below root, or an empty one."""
        root = root or File(IFDIR | 0o755)
        made = Records(self, FIRST_ID)
        private = File(IFDIR | 0o644)
        private.times = (root.times[0],) * 4
        for folder, oid, file, count in ((b"root\0", ROOT_DIR, root, len(root.children)),
                                         (b"private-dir\0", PRIVATE_DIR, private, 0)):
            made.entry(1, folder, oid, root.times[0], IFDIR >> 12)
            made.inode(file, oid, 1, folder, count)
        made.add(ROOT_DIR, root.children)

        objects: dict = {}
        oid = self.new_oid()
        files, file_nodes = tree.build(tree.FILES, sorted(made.records.items(), key=lambda r: record_order(r[0])),
                                       self._virtual(objects))
        extents = sorted(made.extents.items(), key=lambda e: _number(e[0]))
        extent_root, extent_nodes = tree.build(tree.EXTENTS, extents, self._physical())
        snapshots, _ = tree.build(tree.SNAPSHOTS, [], self._physical())
        omap, omap_blocks = self._object_map(objects)
        self._add_volume(oid, pack(VOLUME_SB, {
            "magic": b"APSB", "fs_index": len(self.volumes), "features": 2, "incompatible": 1,
            "alloc_count": made.data_blocks + file_nodes + extent_nodes + 1 + omap_blocks, "meta_crypto": self.crypto,
            "root_tree_type": 2, "extentref_tree_type": PHYSICAL | 2, "snap_meta_tree_type": PHYSICAL | 2,
            "omap_oid": omap, "root_tree_oid": files, "extentref_tree_oid": extent_root,
            "snap_meta_tree_oid": snapshots, "next_obj_id": made.next_id, "num_files": made.files,
            "num_directories": made.folders, "num_symlinks": made.links, "total_alloced": made.data_blocks,
            "uuid": (volume_id or uuid.uuid4()).bytes, "last_mod_time": self.now, "fs_flags": 1,
            "formatted_by": self._maker(), "name": name.encode(), "next_doc_id": 3, "role": role,
            "volume_group": group.bytes if group else b"", "fext_tree_type": PHYSICAL | 2,
            "reserved_type": PHYSICAL | 2}))

    def _maker(self) -> bytes:
        return struct.pack("<32sQQ", NAME, self.now, self.xid)

    def _add_volume(self, oid: int, superblock: bytes) -> None:
        block = self.space.take()
        self.write_object(block, oid, VOLUME, superblock)
        self.volumes.append((oid, block))

    def adopt(self, volume: Volume, group: uuid.UUID, additions: dict | None = None) -> None:
        """Take over a plain volume whose blocks already are where they were in its own container.

        additions is {directory: {name with NUL: File}}: new files for existing directories.
        """
        if volume.sealed or volume.sb["num_snapshots"]:
            raise ApfsError(f"{volume.name} is sealed or has snapshots")
        if volume.container.offset != self.offset or volume.container.xid >= self.xid or (
                volume.container.sb["next_oid"] > self.spaceman):
            raise ApfsError("the volume isn't at the start of this container, or its numbers would be used again")
        made = Records(self, volume.sb["next_obj_id"])
        objects = dict(volume.omap.entries())
        files_root, extent_root = volume.sb["root_tree_oid"], volume.sb["extentref_tree_oid"]
        replaced: set = set()
        extent_count = 0
        for folder, children in (additions or {}).items():
            self._extend_folder(volume, made, volume.lookup(folder), children)
        if made.records:
            edit = tree.Edit(volume.container, tree.FILES, files_root, made.records, record_order, volume.child,
                             self._virtual(objects))
            files_root, replaced = edit.root, edit.replaced
        if made.extents:
            edit = tree.Edit(volume.container, tree.EXTENTS, extent_root, made.extents, _number, lambda oid: oid,
                             self._physical())
            extent_root, extent_count, replaced = edit.root, edit.nodes, replaced | edit.replaced

        extent_nodes: list = []
        used = made.data_blocks
        for start, count in volume.data_blocks(visit=extent_nodes.append):
            self.space.mark(start, count)
            used += count
        # New nodes are marked already, replaced ones stay free; the object map is always written again.
        for block in {*extent_nodes, *(block for xid, block in objects.values() if xid != self.xid)} - replaced:
            self.space.mark(block)
        self.space.mark(volume.sb["snap_meta_tree_oid"])
        omap, omap_blocks = self._object_map(objects)
        used += len(objects) + (extent_count or len(extent_nodes)) + 1 + omap_blocks
        history = self._maker() + volume.sb["modified_by"][:7 * 48]
        self._add_volume(volume.oid, _changed(volume, {
            "fs_index": len(self.volumes), "features": volume.sb["features"] | 0x10, "alloc_count": used,
            "omap_oid": omap, "root_tree_oid": files_root, "extentref_tree_oid": extent_root,
            "next_obj_id": made.next_id, "num_files": volume.sb["num_files"] + made.files,
            "num_directories": volume.sb["num_directories"] + made.folders,
            "num_symlinks": volume.sb["num_symlinks"] + made.links,
            "total_alloced": volume.sb["total_alloced"] + made.data_blocks, "last_mod_time": self.now,
            "modified_by": history, "volume_group": group.bytes}))
        self.crypto = volume.sb["meta_crypto"]

    def _extend_folder(self, volume: Volume, made: Records, oid: int, children: dict) -> None:
        present = {name_field(key[12:]) for key, _ in volume.records_of(oid) if key[7] >> 4 == DIR_ENTRY}
        for name in children:
            if name_field(name) in present:
                raise ApfsError(f"{name[:-1].decode()} is already in {volume.name}")
        key, value = next((k, v) for k, v in volume.records_of(oid) if k[7] >> 4 == INODE)
        fields = list(INODE_VALUE.unpack_from(value))
        if fields[13] & IFMT != IFDIR:
            raise ApfsError("files can only be added to a directory")
        fields[3] = fields[4] = self.now
        fields[7] += len(children)
        made.records[key] = INODE_VALUE.pack(*fields) + value[INODE_VALUE.size:]
        made.add(oid, {name: (file, self.now) for name, file in children.items()})

    def finish(self, container_id: uuid.UUID | None = None) -> int:
        """Write space manager and checkpoint, block 0 last; returns the number of free blocks."""
        omap, _ = self._object_map({oid: (self.xid, block) for oid, block in self.volumes}, flags=1)
        free, info_blocks = self._write_bitmaps()
        objects = [(SPACEMAN, 0, self.spaceman, self._space_manager(free, info_blocks)),
                   (REAPER, 0, self.reaper, struct.pack("<Q24xI40xI", 1, 1, 0xF90))]
        blocks = [seal((struct.pack("<8xQQII", oid, self.xid, EPHEMERAL | kind, sub) + body).ljust(BLOCK, b"\0"))
                  for kind, sub, oid, body in objects]
        for oid in (self.pool_queue, self.main_queue):
            blocks.append(tree.node_block(tree.FREE_QUEUE, oid, self.xid, 0, [], (16, 8, 0, 1)))
            objects.append((2, tree.FREE_QUEUE.subtype, oid, b""))
        for i, block in enumerate(blocks):
            self.write(self.data + i, block)
        self.write_object(self.desc, self.desc, PHYSICAL | CHECKPOINT_MAP, struct.pack("<II", 1, len(objects)) + b"".join(
            struct.pack("<IIIIQQQ", EPHEMERAL | kind, sub, BLOCK, 0, 0, oid, self.data + i)
            for i, (kind, sub, oid, _) in enumerate(objects)))
        superblock = pack(CONTAINER_SB, {
            "magic": b"NXSB", "block_size": BLOCK, "block_count": self.block_count, "incompatible": 2,
            "uuid": (container_id or uuid.uuid4()).bytes, "next_oid": self.next_oid, "next_xid": self.xid + 1,
            "desc_blocks": self.desc_size, "data_blocks": self.data_size, "desc_base": self.desc,
            "data_base": self.data, "desc_next": 2, "data_next": len(objects), "desc_len": 2, "data_len": len(objects),
            "spaceman_oid": self.spaceman, "omap_oid": omap, "reaper_oid": self.reaper,
            "max_file_systems": min(100, -(-self.block_count * BLOCK // (512 << 20))),
            "fs_oid": struct.pack(f"<{len(self.volumes)}Q", *(oid for oid, _ in self.volumes)),
            "ephemeral_info": struct.pack("<HHI", 1, 4, 8)})
        os.fsync(self.fd)
        for block in (self.desc + 1, 0):
            self.write_object(block, 1, EPHEMERAL | NX_SUPERBLOCK, superblock)
            os.fsync(self.fd)
        return free

    def _write_bitmaps(self) -> tuple:
        """Chunk bitmaps and chunk-info blocks go into the internal pool; returns (free blocks, info blocks)."""
        used, total, infos = 0, 0, []
        for chunk in range(self.chunks):
            size, address = min(CHUNK, self.block_count - chunk * CHUNK), 0
            free, bitmap = size, self.space.bitmaps.get(chunk)
            if bitmap is not None:
                free -= bin(int.from_bytes(bitmap, "little")).count("1")
                address, used = self.pool + used, used + 1
                self.write(address, bytes(bitmap))
            total += free
            infos.append(struct.pack("<QQIIQ", self.xid, chunk * CHUNK, size, free, address))
        info_blocks = []
        for index in range(self.cibs):
            part = infos[CHUNKS_PER_CIB * index:CHUNKS_PER_CIB * (index + 1)]
            info_blocks.append(self.pool + used)
            self.write_object(info_blocks[-1], info_blocks[-1], PHYSICAL | CIB,
                              struct.pack("<II", index, len(part)) + b"".join(part))
            used += 1
        self.write(self.pool_bitmaps, ((1 << used) - 1).to_bytes(BLOCK, "little") + bytes((POOL_BITMAPS - 1) * BLOCK))
        return total, info_blocks

    def _space_manager(self, free: int, info_blocks: list) -> bytes:
        fixed = 2520
        lists = struct.pack("<QQ16H", self.xid, 0, 0xFFFF, *range(2, POOL_BITMAPS), 0xFFFF)
        addresses = fixed + len(lists)
        limits = queue_limits(self.block_count, self.pool_size)
        queues = b"".join(struct.pack("<QQQHHIQ", 0, oid, 0, limit, 0, 0, 0)
                          for oid, limit in zip((self.pool_queue, self.main_queue), limits))
        head = pack(SPACE_MANAGER, {
            "block_size": BLOCK, "blocks_per_chunk": CHUNK, "chunks_per_cib": CHUNKS_PER_CIB, "cibs_per_cab": 507,
            "block_count": self.block_count, "chunk_count": self.chunks, "cib_count": self.cibs, "free_count": free,
            "addr_offset": addresses, "tier2_addr_offset": addresses + 8 * self.cibs, "flags": 1,
            "ip_bm_tx_multiplier": 16, "ip_block_count": self.pool_size, "ip_bm_size": 1,
            "ip_bm_block_count": POOL_BITMAPS, "ip_bm_base": self.pool_bitmaps, "ip_base": self.pool,
            "free_queues": queues, "ip_bm_free_head": 1, "ip_bm_free_tail": POOL_BITMAPS - 1,
            "ip_bm_xid_offset": fixed, "ip_bitmap_offset": fixed + 8, "ip_bm_free_next_offset": fixed + 16,
            "version": 1, "struct_size": fixed})
        return head.ljust(fixed - OBJECT, b"\0") + lists + struct.pack(f"<{len(info_blocks)}Q", *info_blocks)


def _number(key: bytes) -> int:
    return struct.unpack_from("<Q", key)[0] & ID_MASK


def _changed(volume: Volume, values: dict) -> bytes:
    """The volume's superblock with some fields changed, without its object header."""
    return pack(VOLUME_SB, {**volume.sb, **values}) + volume.block[offset_of(VOLUME_SB, "reserved_oid") + 8:]
