"""Read an APFS container without macOS: volumes, their file-system records and the blocks they use.

Written from Apple's "Apple File System Reference" (2020-06-22). It covers what the 26B131 images hold: 4 KiB
blocks, one device, no encryption, no snapshots, plain and sealed volumes. Anything else raises ApfsError.
apfs_write.py builds on it.
"""
from __future__ import annotations

import bisect
import os
import struct
import unicodedata
from operator import mul

BLOCK = 4096
OBJECT = 32  # obj_phys_t in front of every metadata block
PHYSICAL, EPHEMERAL = 0x40000000, 0x80000000  # object type flags; a virtual object has neither
NX_SUPERBLOCK, BTREE, BTREE_NODE, SPACEMAN, CIB, OMAP, CHECKPOINT_MAP, VOLUME = 1, 2, 3, 5, 7, 11, 12, 13
FSTREE, EXTENTREF, SNAPMETA, REAPER = 14, 15, 16, 17
NODE_ROOT, NODE_LEAF, NODE_FIXED = 1, 2, 4
ROOT_DIR, PRIVATE_DIR, FIRST_ID = 2, 3, 16
ID_MASK, LENGTH_MASK, COUNT_MASK = (1 << 60) - 1, (1 << 56) - 1, (1 << 60) - 1
INODE, XATTR, SIBLING, STREAM_ID, FILE_EXTENT, DIR_ENTRY, SIBLING_MAP, FILE_INFO = 3, 4, 5, 6, 8, 9, 12, 13
NO_HEADER = 0x8  # omap value flag of a sealed volume's nodes: no object header, so no checksum either
CASE_INSENSITIVE, NORMALIZATION_INSENSITIVE, SEALED = 0x1, 0x8, 0x20  # apfs_incompatible_features
SYSTEM_ROLE, DATA_ROLE = 0x1, 0x40  # apfs_role: System, Data
ZERO_UUID = bytes(16)

# Fields behind the object header, in order.
CONTAINER_SB = [
    ("magic", "4s"), ("block_size", "I"), ("block_count", "Q"), ("features", "Q"), ("ro_compatible", "Q"),
    ("incompatible", "Q"), ("uuid", "16s"), ("next_oid", "Q"), ("next_xid", "Q"), ("desc_blocks", "I"),
    ("data_blocks", "I"), ("desc_base", "Q"), ("data_base", "Q"), ("desc_next", "I"), ("data_next", "I"),
    ("desc_index", "I"), ("desc_len", "I"), ("data_index", "I"), ("data_len", "I"), ("spaceman_oid", "Q"),
    ("omap_oid", "Q"), ("reaper_oid", "Q"), ("test_type", "I"), ("max_file_systems", "I"), ("fs_oid", "800s"),
    ("counters", "256s"), ("blocked_out", "16s"), ("evict_mapping_oid", "Q"), ("flags", "Q"),
    ("efi_jumpstart", "Q"), ("fusion_uuid", "16s"), ("keylocker", "16s"), ("ephemeral_info", "32s")]
VOLUME_SB = [
    ("magic", "4s"), ("fs_index", "I"), ("features", "Q"), ("ro_compatible", "Q"), ("incompatible", "Q"),
    ("unmount_time", "Q"), ("reserve_blocks", "Q"), ("quota_blocks", "Q"), ("alloc_count", "Q"),
    ("meta_crypto", "20s"), ("root_tree_type", "I"), ("extentref_tree_type", "I"), ("snap_meta_tree_type", "I"),
    ("omap_oid", "Q"), ("root_tree_oid", "Q"), ("extentref_tree_oid", "Q"), ("snap_meta_tree_oid", "Q"),
    ("revert_to_xid", "Q"), ("revert_to_sblock", "Q"), ("next_obj_id", "Q"), ("num_files", "Q"),
    ("num_directories", "Q"), ("num_symlinks", "Q"), ("num_other", "Q"), ("num_snapshots", "Q"),
    ("total_alloced", "Q"), ("total_freed", "Q"), ("uuid", "16s"), ("last_mod_time", "Q"), ("fs_flags", "Q"),
    ("formatted_by", "48s"), ("modified_by", "384s"), ("name", "256s"), ("next_doc_id", "I"), ("role", "H"),
    ("reserved", "H"), ("root_to_xid", "Q"), ("er_state_oid", "Q"), ("cloneinfo_id_epoch", "Q"),
    ("cloneinfo_xid", "Q"), ("snap_meta_ext_oid", "Q"), ("volume_group", "16s"), ("integrity_oid", "Q"),
    ("fext_tree_oid", "Q"), ("fext_tree_type", "I"), ("reserved_type", "I"), ("reserved_oid", "Q")]
SPACE_MANAGER = [
    ("block_size", "I"), ("blocks_per_chunk", "I"), ("chunks_per_cib", "I"), ("cibs_per_cab", "I"),
    ("block_count", "Q"), ("chunk_count", "Q"), ("cib_count", "I"), ("cab_count", "I"), ("free_count", "Q"),
    ("addr_offset", "I"), ("reserved", "I"), ("reserved2", "Q"),
    ("tier2_block_count", "Q"), ("tier2_chunk_count", "Q"), ("tier2_cib_count", "I"), ("tier2_cab_count", "I"),
    ("tier2_free_count", "Q"), ("tier2_addr_offset", "I"), ("tier2_reserved", "I"), ("tier2_reserved2", "Q"),
    ("flags", "I"), ("ip_bm_tx_multiplier", "I"), ("ip_block_count", "Q"), ("ip_bm_size", "I"),
    ("ip_bm_block_count", "I"), ("ip_bm_base", "Q"), ("ip_base", "Q"), ("fs_reserve_block_count", "Q"),
    ("fs_reserve_alloc_count", "Q"), ("free_queues", "120s"), ("ip_bm_free_head", "H"), ("ip_bm_free_tail", "H"),
    ("ip_bm_xid_offset", "I"), ("ip_bitmap_offset", "I"), ("ip_bm_free_next_offset", "I"), ("version", "I"),
    ("struct_size", "I")]
_WORDS = struct.Struct("<1022I")
_WEIGHTS = range(1022, 0, -1)


class ApfsError(ValueError):
    pass


def layout(fields: list) -> struct.Struct:
    return struct.Struct("<" + "".join(kind for _, kind in fields))


def unpack(fields: list, block: bytes) -> dict:
    return dict(zip((name for name, _ in fields), layout(fields).unpack_from(block, OBJECT)))


def pack(fields: list, values: dict) -> bytes:
    unknown = set(values) - {name for name, _ in fields}
    if unknown:
        raise ApfsError(f"no such fields: {sorted(unknown)}")
    return layout(fields).pack(*(values.get(n, b"" if kind.endswith("s") else 0) for n, kind in fields))


def offset_of(fields: list, wanted: str) -> int:
    return OBJECT + layout(fields[:[name for name, _ in fields].index(wanted)]).size


def seal(block: bytes | bytearray) -> bytes:
    """The block with its Fletcher-64 in the first 8 bytes."""
    words = _WORDS.unpack_from(block, 8)
    low, high = sum(words), sum(map(mul, words, _WEIGHTS))
    first = 0xFFFFFFFF - (low + high) % 0xFFFFFFFF
    second = 0xFFFFFFFF - (low + first) % 0xFFFFFFFF
    return struct.pack("<II", first, second) + bytes(block[8:])


def intact(block: bytes) -> bool:
    return len(block) == BLOCK and seal(block)[:8] == block[:8]


def _crc32c_table() -> list:
    table = []
    for value in range(256):
        for _ in range(8):
            value = value >> 1 ^ (0x82F63B78 if value & 1 else 0)
        table.append(value)
    return table


_CRC32C = _crc32c_table()


def name_field(name: bytes, fold: bool = True) -> int:
    """name_len_and_hash of a directory entry's key; name ends with its NUL."""
    text = unicodedata.normalize("NFD", name[:-1].decode())
    crc = 0xFFFFFFFF
    for byte in (text.casefold() if fold else text).encode("utf-32-le"):
        crc = _CRC32C[(crc ^ byte) & 0xFF] ^ crc >> 8
    return (crc & 0x3FFFFF) << 10 | len(name)


def record_order(key: bytes) -> tuple:
    """Sorts the keys of a file-system tree the way APFS does."""
    head = struct.unpack_from("<Q", key)[0]
    kind, sub = head >> 60, 0
    if kind == DIR_ENTRY:
        sub = (struct.unpack_from("<I", key, 8)[0] & ~0x3FF, bytes(key[12:]))
    elif kind == XATTR:
        sub = bytes(key[10:])
    elif len(key) >= 16:
        sub = struct.unpack_from("<Q", key, 8)[0]
    return head & ID_MASK, kind, sub


def read_xfields(data: bytes) -> list:
    """[(type, flags, value)] of the extended fields behind an inode or directory entry."""
    if len(data) < 4:
        return []
    count, at, found = struct.unpack_from("<H", data)[0], 4, []
    position = 4 + 4 * count
    for _ in range(count):
        kind, flags, size = struct.unpack_from("<BBH", data, at)
        if position + size > len(data):
            raise ApfsError("an extended field is cut off")
        found.append((kind, flags, bytes(data[position:position + size])))
        at += 4
        position += (size + 7) & ~7
    return found


class Node:
    """One B-tree node; items is its [(key, value)], a value is None for a ghost."""

    def __init__(self, block: bytes, sizes: tuple = (0, 0)) -> None:
        self.oid, self.xid = struct.unpack_from("<QQ", block, 8)
        flags, self.level, count, toc, toc_len = struct.unpack_from("<HHIHH", block, OBJECT)
        self.root, self.leaf, fixed = bool(flags & NODE_ROOT), bool(flags & NODE_LEAF), bool(flags & NODE_FIXED)
        toc += 56
        keys, end = toc + toc_len, BLOCK - (40 if self.root else 0)
        self.info = struct.unpack_from("<IIIIIIQQ", block, BLOCK - 40) if self.root else None
        self.sizes = self.info[2:4] if self.root else sizes
        if self.leaf != (self.level == 0) or toc + count * (4 if fixed else 8) > keys or keys > end:
            raise ApfsError("a B-tree node is damaged")
        self.items = []
        for i in range(count):
            if fixed:
                key, value = struct.unpack_from("<HH", block, toc + 4 * i)
                key_len, value_len = self.sizes[0], self.sizes[1] if self.leaf else 8
            else:
                key, key_len, value, value_len = struct.unpack_from("<HHHH", block, toc + 8 * i)
            if keys + key + key_len > end or value != 0xFFFF and not value_len <= value <= end - keys:
                raise ApfsError("a B-tree entry is outside its node")
            self.items.append((block[keys + key:keys + key + key_len],
                               None if value == 0xFFFF else block[end - value:end - value + value_len]))


class Container:
    """The newest checkpoint of the container at a byte offset of an open file."""

    def __init__(self, file, offset: int = 0) -> None:
        self.file, self.offset = file, offset
        first = unpack(CONTAINER_SB, self.object(0, NX_SUPERBLOCK))
        if first["magic"] != b"NXSB" or first["block_size"] != BLOCK or first["incompatible"] != 2:
            raise ApfsError("not an APFS container with 4 KiB blocks on one device")
        newest = None
        for number in range(first["desc_base"], first["desc_base"] + first["desc_blocks"]):
            block = self.read(number)
            if block[32:36] == b"NXSB" and intact(block):
                xid = struct.unpack_from("<Q", block, 16)[0]
                if newest is None or xid > newest[0]:
                    newest = (xid, block)
        if newest is None:
            raise ApfsError("no intact checkpoint")
        self.xid, self.sb = newest[0], unpack(CONTAINER_SB, newest[1])
        self.omap = ObjectMap(self, self.sb["omap_oid"])
        self.volumes = [Volume(self, oid) for oid in struct.unpack("<100Q", self.sb["fs_oid"]) if oid]

    def read(self, number: int, count: int = 1) -> bytes:
        data = os.pread(self.file.fileno(), count * BLOCK, self.offset + number * BLOCK)
        if len(data) != count * BLOCK:
            raise ApfsError(f"short read at block {number}")
        return data

    def object(self, number: int, *kinds: int) -> bytes:
        block = self.read(number)
        kind = struct.unpack_from("<I", block, 24)[0] & 0xFFFF
        if kind not in kinds or not intact(block):
            raise ApfsError(f"block {number} is damaged or isn't what it should be")
        return block

    def tree(self, root: int, address=None, visit=None, headers: bool = True, _sizes: tuple = (0, 0)):
        """(key, value) of a B-tree in order. address maps a child's object id to its block; visit sees each node's
        block number; headers is False for the file-system tree of a sealed volume."""
        node = Node(self.object(root, BTREE, BTREE_NODE) if headers else self.read(root), _sizes)
        if visit:
            visit(root)
        if node.leaf:
            yield from node.items
            return
        for _, value in node.items:
            child = struct.unpack_from("<Q", value)[0]
            yield from self.tree(address(child) if address else child, address, visit, headers, node.sizes)


class ObjectMap:
    """{object id: (transaction, block)}; read when first needed."""

    def __init__(self, container: Container, number: int) -> None:
        self.container, self.number = container, number
        self.root = struct.unpack_from("<Q", container.object(number, OMAP), 48)[0]
        self._entries = None

    def entries(self) -> dict:
        if self._entries is None:
            found = {}
            for key, value in self.container.tree(self.root):
                (oid, xid), (flags, size, block) = struct.unpack("<QQ", key), struct.unpack("<IIQ", value)
                if flags & ~NO_HEADER or size != BLOCK:
                    raise ApfsError(f"object {oid} is deleted, encrypted or larger than a block")
                if oid not in found or xid > found[oid][0]:
                    found[oid] = (xid, block)
            self._entries = found
        return self._entries

    def __getitem__(self, oid: int) -> int:
        try:
            return self.entries()[oid][1]
        except KeyError:
            raise ApfsError(f"object {oid} isn't in the object map") from None


class Volume:
    CACHED_NODES = 2048

    def __init__(self, container: Container, oid: int) -> None:
        self.container, self.oid = container, oid
        self.block = container.object(container.omap[oid], VOLUME)
        self.sb = unpack(VOLUME_SB, self.block)
        if self.sb["magic"] != b"APSB":
            raise ApfsError("not a volume")
        self.name = self.sb["name"].split(b"\0")[0].decode()
        self.omap = ObjectMap(container, self.sb["omap_oid"])
        self.sealed = bool(self.sb["incompatible"] & SEALED)
        self.fold = bool(self.sb["incompatible"] & CASE_INSENSITIVE)
        if not self.sb["incompatible"] & (CASE_INSENSITIVE | NORMALIZATION_INSENSITIVE):
            raise ApfsError(f"{self.name}: directory entries without a hash")
        # The index nodes of a sealed tree hold object ids relative to the root's.
        self._base = self.sb["root_tree_oid"] if self.sealed else 0
        self._nodes: dict = {}

    def child(self, oid: int) -> int:
        return self.omap[self._base + oid]

    def root(self) -> int:
        return self.omap[self.sb["root_tree_oid"]]

    def records(self, visit=None):
        return self.container.tree(self.root(), self.child, visit, not self.sealed)

    def records_of(self, oid: int):
        """The records of one object id, without reading the whole tree."""
        yield from self._descend(self.root(), oid)

    def _descend(self, number: int, oid: int):
        cached = self._nodes.get(number)
        if cached is None:
            if len(self._nodes) >= self.CACHED_NODES:
                self._nodes.clear()
            node = Node(self.container.read(number) if self.sealed else
                        self.container.object(number, BTREE, BTREE_NODE))
            ids = [struct.unpack_from("<Q", key)[0] & ID_MASK for key, _ in node.items]
            cached = self._nodes[number] = (node.leaf, ids, node.items)
        leaf, ids, items = cached
        # Records of oid can start in the child before the first one whose key already has it.
        i = max(0, bisect.bisect_left(ids, oid) - (0 if leaf else 1))
        while i < len(ids) and ids[i] <= oid:
            if leaf:
                yield items[i]
            else:
                yield from self._descend(self.child(struct.unpack_from("<Q", items[i][1])[0]), oid)
            i += 1

    def lookup(self, path: str) -> int:
        """Object id of a path, whose spelling has to be exact."""
        oid = ROOT_DIR
        for part in filter(None, path.split("/")):
            wanted = part.encode() + b"\0"
            oid = next((struct.unpack_from("<Q", value)[0] for key, value in self.records_of(oid)
                        if key[7] >> 4 == DIR_ENTRY and key[12:] == wanted), None)
            if oid is None:
                raise FileNotFoundError(path)
        return oid

    def data_blocks(self, visit=None):
        """(first block, count) of all file contents of a plain volume."""
        for key, value in self.container.tree(self.sb["extentref_tree_oid"], visit=visit):
            yield struct.unpack_from("<Q", key)[0] & ID_MASK, struct.unpack_from("<Q", value)[0] & COUNT_MASK

    def sealed_extents(self) -> dict:
        """{stream id: [(offset, length, block)]} of a sealed volume."""
        found: dict = {}
        for key, value in self.container.tree(self.sb["fext_tree_oid"]):
            (stream, offset), (length, block) = struct.unpack("<QQ", key), struct.unpack("<QQ", value)
            found.setdefault(stream, []).append((offset, length & LENGTH_MASK, block))
        return found


def system_data_grouped(file, offset: int) -> bool:
    """True when the container at offset has System (role 1) and Data (role 64) in the same nonzero volume group."""
    volumes = Container(file, offset).volumes
    system = [v.sb["volume_group"] for v in volumes if v.sb["role"] == SYSTEM_ROLE]
    data = [v.sb["volume_group"] for v in volumes if v.sb["role"] == DATA_ROLE]
    return len(system) == 1 and len(data) == 1 and system[0] != ZERO_UUID and system[0] == data[0]
