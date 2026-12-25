"""Files on their way into an APFS volume: read from another volume, changed in memory, written by apfs_write.py.

TreePath gives such a tree the few pathlib methods the installer's provisioning uses, so the same code fills a
mounted Data volume on a Mac and one that only exists in memory on Linux.
"""
from __future__ import annotations

import struct
import time

from apfs_read import (BLOCK, DIR_ENTRY, FILE_EXTENT, FILE_INFO, ID_MASK, INODE, LENGTH_MASK, ROOT_DIR, SIBLING,
                       SIBLING_MAP, STREAM_ID, XATTR, ApfsError, Volume, name_field, read_xfields)

IFMT, IFDIR, IFREG, IFLNK = 0o170000, 0o040000, 0o100000, 0o120000
# j_inode_flags
SPARSE, HAS_FORK, NO_FORK, HAS_SIZE = 0x200, 0x4000, 0x8000, 0x40000
UF_COMPRESSED = 0x20
XF_NAME, XF_STREAM, XF_SPARSE = 4, 8, 13  # INO_EXT_TYPE_*
COMPRESSION, FORK = b"com.apple.decmpfs\0", b"com.apple.ResourceFork\0"
IN_STREAM, IN_RECORD = 1, 2  # j_xattr_flags


class Stream:
    """Contents of a file or of a large attribute.

    extents: [(offset, length, block)], blocks of the new container, block 0 for a hole. Or None: chunks,
    [(offset, bytes or (container, block, length))], still have to be copied into it.
    """
    __slots__ = ("size", "extents", "chunks")

    def __init__(self, size: int, extents: list | None = None, chunks: list | None = None) -> None:
        self.size, self.extents, self.chunks = size, extents, chunks

    def read(self) -> bytes:
        if self.chunks is None:
            raise ApfsError("contents that are already in the new container can't be read here")
        data = bytearray(self.size + BLOCK)
        for offset, source in self.chunks:
            piece = source if isinstance(source, bytes) else source[0].read(source[1], source[2] // BLOCK)
            data[offset:offset + len(piece)] = piece
        return bytes(data[:self.size])


class File:
    """An inode with its attributes. children is {name: (File, time added)} for a directory, else None."""
    __slots__ = ("mode", "uid", "gid", "bsd_flags", "times", "flags", "protection", "generation", "plain_size",
                 "xattrs", "data", "children", "extra")

    def __init__(self, mode: int, data: bytes | None = None) -> None:
        self.mode, self.uid, self.gid, self.bsd_flags = mode, 0, 0, 0
        self.times = (time.time_ns(),) * 4  # created, contents changed, inode changed, accessed
        self.flags, self.protection, self.generation, self.plain_size = NO_FORK, 0, 1, 0
        self.xattrs: dict = {}  # {name with NUL: (flags, bytes or Stream)}
        self.data = Stream(len(data), chunks=[(0, data)]) if data else None
        self.children: dict | None = {} if mode & IFMT == IFDIR else None
        self.extra: list = []  # extended fields that are copied as they are

    def copy(self) -> File:
        """A copy of the file or of the whole tree, except for hard links, which become files of their own."""
        new = File(self.mode)
        for name in File.__slots__:
            setattr(new, name, getattr(self, name))
        new.xattrs = {name: (flags, _again(value)) for name, (flags, value) in self.xattrs.items()}
        new.data = _again(self.data)
        if self.children is not None:
            new.children = {name: (child.copy(), added) for name, (child, added) in self.children.items()}
        return new

    def contents(self) -> bytes:
        if self.bsd_flags & UF_COMPRESSED:
            raise ApfsError("reading a compressed file isn't supported")
        return self.data.read() if self.data else b""

    def replace(self, data: bytes) -> None:
        self.xattrs.pop(COMPRESSION, None)
        self.xattrs.pop(FORK, None)
        self.bsd_flags &= ~UF_COMPRESSED
        self.flags = self.flags & ~(SPARSE | HAS_FORK | HAS_SIZE) | NO_FORK
        self.plain_size = 0
        self.data = Stream(len(data), chunks=[(0, bytes(data))]) if data else None
        now = time.time_ns()
        self.times = (self.times[0], now, now, now)


def _again(value):
    if not isinstance(value, Stream):
        return value
    if value.chunks is None:
        raise ApfsError("contents that are already in the new container can't be copied")
    return Stream(value.size, chunks=value.chunks)


def _below(volume: Volume, top: int):
    """All records of a directory and of everything in it."""
    waiting, seen = [top], {top}
    while waiting:
        for key, value in volume.records_of(waiting.pop()):
            yield key, value
            kind = key[7] >> 4
            if kind == DIR_ENTRY:
                oid = struct.unpack_from("<Q", value)[0]
                if oid not in seen:
                    seen.add(oid)
                    waiting.append(oid)
            elif kind == XATTR and value[0] & IN_STREAM:
                yield from volume.records_of(struct.unpack_from("<Q", value, 4)[0])


def load(volume: Volume, top: int = ROOT_DIR, move=None) -> File:
    """The directory top of a volume as a File tree.

    move(block) says where a block of the volume is in the new container, for a volume whose container was copied
    into it as a whole. Without it the contents are read from the volume when they are written.
    """
    files: dict = {}
    streams: list = []
    names: list = []
    extents = volume.sealed_extents() if volume.sealed else {}
    for key, value in volume.records() if top == ROOT_DIR else _below(volume, top):
        head = struct.unpack_from("<Q", key)[0]
        oid, kind = head & ID_MASK, head >> 60
        if kind == INODE:
            (_, private_id, *times, flags, _, protection, generation, bsd_flags, uid, gid, mode, _,
             plain_size) = struct.unpack_from("<QQQQQQQiIIIIIHHQ", value)
            file = files[oid] = File(mode)
            file.times, file.flags, file.protection, file.generation = tuple(times), flags, protection, generation
            file.bsd_flags, file.uid, file.gid, file.plain_size = bsd_flags, uid, gid, plain_size
            for field, field_flags, data in read_xfields(value[92:]):
                if field == XF_STREAM:
                    streams.append((file, None, 0, private_id, struct.unpack_from("<Q", data)[0]))
                elif field not in (XF_NAME, XF_SPARSE):
                    file.extra.append((field, field_flags, data))
        elif kind == XATTR:
            flags, length = struct.unpack_from("<HH", value)
            name = bytes(key[10:])
            if flags & IN_STREAM:
                streams.append((files[oid], name, flags, *struct.unpack_from("<QQ", value, 4)))
            else:
                files[oid].xattrs[name] = (flags, bytes(value[4:4 + length]))
        elif kind == FILE_EXTENT:
            length, block, crypto = struct.unpack("<QQQ", value)
            if crypto:
                raise ApfsError("an encrypted file")
            extents.setdefault(oid, []).append((struct.unpack_from("<Q", key, 8)[0], length & LENGTH_MASK, block))
        elif kind == DIR_ENTRY:
            name = bytes(key[12:])
            if struct.unpack_from("<I", key, 8)[0] != name_field(name, volume.fold):
                raise ApfsError(f"the hash of the name {name!r} isn't the one APFS uses")
            target, added = struct.unpack_from("<QQ", value)
            names.append((oid, name, target, added))
        elif kind not in (SIBLING, STREAM_ID, SIBLING_MAP, FILE_INFO):
            raise ApfsError(f"unexpected record type {kind}")
    for file, name, flags, oid, size in streams:
        found = extents.get(oid, [])
        if sum(length for _, length, _ in found) < size:
            raise ApfsError("a file is shorter than its size")
        if move:
            stream = Stream(size, [(offset, length, move(block) if block else 0) for offset, length, block in found])
        else:
            stream = Stream(size, chunks=[(offset, (volume.container, block, length))
                                          for offset, length, block in found if block])
        if name:
            file.xattrs[name] = (flags, stream)
        else:
            file.data = stream
    for parent, name, target, added in names:
        if parent >= ROOT_DIR:
            files[parent].children[name] = (files[target], added)
    return files[top]


class TreePath:
    """A path in a File tree, with the part of pathlib.Path's interface that provisioning needs."""

    def __init__(self, root: File, parts: tuple = ()) -> None:
        self._root, self._parts = root, parts

    def __truediv__(self, other) -> TreePath:
        return TreePath(self._root, self._parts + tuple(p for p in str(other).split("/") if p))

    def __str__(self) -> str:
        return "/" + "/".join(self._parts)

    @property
    def name(self) -> str:
        return self._parts[-1] if self._parts else ""

    @property
    def parent(self) -> TreePath:
        return TreePath(self._root, self._parts[:-1])

    def _entry(self) -> tuple | None:
        file, key = self._root, None
        for part in self._parts:
            if file.children is None:
                return None
            key = part.encode() + b"\0"
            if key not in file.children:  # volumes made here don't tell upper from lower case
                folded = name_field(key)
                key = next((name for name in file.children if name_field(name) == folded), None)
                if key is None:
                    return None
            file = file.children[key][0]
        return file, key

    def file(self) -> File:
        found = self._entry()
        if found is None:
            raise FileNotFoundError(str(self))
        return found[0]

    def _is(self, kind: int) -> bool:
        found = self._entry()
        return found is not None and found[0].mode & IFMT == kind

    def exists(self) -> bool:
        return self._entry() is not None

    def is_dir(self) -> bool:
        return self._is(IFDIR)

    def is_file(self) -> bool:
        return self._is(IFREG)

    def is_symlink(self) -> bool:
        return self._is(IFLNK)

    def add(self, file: File) -> None:
        """Put a file or a whole tree at this path, which must be free."""
        folder = self.parent.file()
        if folder.children is None:
            raise NotADirectoryError(str(self.parent))
        if self.exists():
            raise FileExistsError(str(self))
        now = time.time_ns()
        folder.children[self.name.encode() + b"\0"] = (file, now)
        folder.times = (folder.times[0], now, now, folder.times[3])

    def mkdir(self, mode: int = 0o755, parents: bool = False, exist_ok: bool = False) -> None:
        if self.is_dir():
            if not exist_ok:
                raise FileExistsError(str(self))
            return
        if parents and not self.parent.exists():
            self.parent.mkdir(parents=True)
        self.add(File(IFDIR | mode))

    def read_bytes(self) -> bytes:
        if not self.is_file():
            raise FileNotFoundError(f"{self} isn't a file")
        return self.file().contents()

    def write_bytes(self, data: bytes) -> None:
        if self.exists():
            if not self.is_file():
                raise IsADirectoryError(str(self))
            self.file().replace(data)
        else:
            self.add(File(IFREG | 0o644, bytes(data)))

    def write_text(self, text: str) -> None:
        self.write_bytes(text.encode())

    def chmod(self, mode: int) -> None:
        file = self.file()
        file.mode = file.mode & IFMT | mode

    def chown(self, uid: int, gid: int) -> None:
        file = self.file()
        file.uid, file.gid = uid, gid

    def rglob(self, pattern: str) -> list:
        if pattern != "*":
            raise NotImplementedError(pattern)
        found, waiting = [], [self]
        while waiting:
            path = waiting.pop()
            below = [path / name[:-1].decode() for name in path.file().children or {}]
            found += below
            waiting += below
        return found
