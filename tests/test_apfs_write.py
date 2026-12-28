#!/usr/bin/env python3
"""The APFS reader and writer on containers made here, recounted block by block.

fsck_apfs and the kernel are the real judges (they were run by hand on such containers); these tests keep what they
accepted from changing unnoticed.
"""
from __future__ import annotations

import os
import struct
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import apfs_read as rd  # noqa: E402
import apfs_space  # noqa: E402
import apfs_write as wr  # noqa: E402
from apfs_files import IFDIR, IFLNK, IFMT, IFREG, IN_STREAM, File, Stream, TreePath, load  # noqa: E402

BLOCK = rd.BLOCK
ODD = 790_001  # neither a whole number of space manager chunks nor of MiB


def new_file(folder: File, name: str, data: bytes | None = b"", mode: int = IFREG | 0o644) -> File:
    file = File(mode, data)
    folder.children[name.encode() + b"\0"] = (file, 1_700_000_000_000_000_000)
    return file


def sample() -> File:
    root = File(IFDIR | 0o755)
    new_file(root, "hello.txt", b"hi\n")
    new_file(root, "empty")
    new_file(root, "Ünïcode ß.txt", b"x" * 5000)
    link = new_file(root, "link", None, IFLNK | 0o755)
    link.xattrs[b"com.apple.fs.symlink\0"] = (2, b"hello.txt\0")
    folder = new_file(root, "folder", None, IFDIR | 0o700)
    folder.uid, folder.gid, folder.bsd_flags = 501, 20, 0x8000
    folder.children[b"hard\0"] = root.children[b"hello.txt\0"]
    many = new_file(root, "many", None, IFDIR | 0o755)
    for i in range(3000):
        new_file(many, f"file number {i}", str(i).encode())
    sparse = new_file(root, "sparse", None)
    sparse.data = Stream(10 * BLOCK + 7, chunks=[(2 * BLOCK, b"a" * BLOCK), (10 * BLOCK, b"end\0\0\0\0")])
    sparse.flags |= 0x200
    new_file(root, "attributes").xattrs.update({b"small\0": (2, b"value"), b"large\0": (IN_STREAM, Stream(
        9000, chunks=[(0, bytes(range(250)) * 36)]))})
    return root


def flat(file: File, path: str = "") -> dict:
    """{path: everything about it}, contents included."""
    def data(value):
        return value.read() if isinstance(value, Stream) else value
    found = {path: (oct(file.mode), file.uid, file.gid, file.bsd_flags, file.times, data(file.data) or b"",
                    {name: (flags, data(value)) for name, (flags, value) in file.xattrs.items()})}
    for name, (child, _) in (file.children or {}).items():
        found.update(flat(child, f"{path}/{name[:-1].decode()}"))
    return found


def recount(test: unittest.TestCase, file, offset: int = 0) -> rd.Container:
    """Every block that the trees use is marked as used, nothing else is, and all counters are right."""
    container = rd.Container(file, offset)
    used = {0} | set(range(container.sb["desc_base"], container.sb["desc_base"] + container.sb["desc_blocks"]))
    used |= set(range(container.sb["data_base"], container.sb["data_base"] + container.sb["data_blocks"]))

    def add(blocks) -> None:
        for block in blocks:
            test.assertNotIn(block, used, "a block is used twice")
            used.add(block)

    def object_map(omap) -> None:
        nodes: list = []
        list(container.tree(omap.root, visit=nodes.append))
        add([omap.number, *nodes])

    object_map(container.omap)
    for volume in container.volumes:
        before = len(used)
        files, extents, snapshots, last = [], [], [], None
        kinds = {IFREG: 0, IFDIR: 0, IFLNK: 0}
        count = 0
        for key, value in volume.records(files.append):
            order = rd.record_order(key)
            test.assertTrue(last is None or order > last, "records are out of order")
            last, count = order, count + 1
            if key[7] >> 4 == rd.INODE and struct.unpack_from("<Q", key)[0] & rd.ID_MASK >= rd.FIRST_ID:
                kinds[struct.unpack_from("<H", value, 80)[0] & IFMT] += 1
        for start, length in volume.data_blocks(visit=extents.append):
            add(range(start, start + length))
        list(container.tree(volume.sb["snap_meta_tree_oid"], visit=snapshots.append))
        add([*files, *extents, *snapshots])
        object_map(volume.omap)
        test.assertEqual(len(used) - before, volume.sb["alloc_count"], volume.name)
        test.assertEqual(rd.Node(container.read(volume.root())).info[6:], (count, len(files)))
        test.assertEqual(len(volume.omap.entries()), len(files))
        test.assertEqual((kinds[IFREG], kinds[IFDIR], kinds[IFLNK]),
                         tuple(volume.sb[n] for n in ("num_files", "num_directories", "num_symlinks")), volume.name)
        add([container.omap[volume.oid]])
        # fsck_apfs counts a private-dir that isn't a directory as a file too many.
        private = next(v for k, v in volume.records_of(rd.PRIVATE_DIR) if k[7] >> 4 == rd.INODE)
        test.assertEqual(struct.unpack_from("<H", private, 80)[0] & IFMT, IFDIR)

    def read(at: int, length: int) -> bytes:
        return os.pread(file.fileno(), length, offset + at)

    marked = {block for start, end in apfs_space.allocated(read, container.sb["block_count"] * BLOCK)
              for block in range(start // BLOCK, end // BLOCK)}
    pool = marked - used  # the space manager's own blocks, which are in none of the trees
    test.assertFalse(used - marked, "blocks in use are marked as free")
    test.assertEqual(max(pool) - min(pool) + 1, len(pool), "blocks nobody uses are marked as used")
    return container


class ImageCase(unittest.TestCase):
    def image(self, blocks: int = ODD, name: str = "image"):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        file = open(Path(folder.name, name), "wb+", buffering=0)
        self.addCleanup(file.close)
        file.truncate(blocks * BLOCK)
        return file


class WriteTest(ImageCase):
    def test_round_trip(self):
        file, root, group = self.image(ODD + 256), sample(), uuid.uuid4()
        writer = wr.ContainerWriter(file, 256 * BLOCK, ODD)
        want = flat(root)
        writer.volume("Data", wr.DATA, root, group, group)
        writer.volume("VM", wr.VM)
        free = writer.finish()
        container = recount(self, file, 256 * BLOCK)
        data, vm = container.volumes
        self.assertEqual((data.name, data.sb["role"], data.sb["volume_group"]), ("Data", wr.DATA, group.bytes))
        self.assertEqual((vm.name, vm.sb["role"], vm.sb["volume_group"]), ("VM", wr.VM, bytes(16)))
        got = load(data)
        self.assertEqual(flat(got), want)
        self.assertIs(got.children[b"hello.txt\0"][0], got.children[b"folder\0"][0].children[b"hard\0"][0])
        self.assertEqual(flat(load(vm)), {"": flat(load(vm))[""]})
        self.assertLess(free, ODD)
        self.assertEqual(os.pread(file.fileno(), 256 * BLOCK, 0), bytes(256 * BLOCK), "wrote in front of the container")

    def test_nothing_points_at_an_unfinished_container(self):
        file = self.image()
        old = wr.ContainerWriter(file, 0, ODD, xid=900)  # what was on the drive before
        old.volume("Old", wr.DATA)
        old.finish()
        self.assertEqual(rd.Container(file).volumes[0].name, "Old")
        writer = wr.ContainerWriter(file, 0, ODD)
        with self.assertRaises(rd.ApfsError):
            rd.Container(file)
        writer.volume("New", wr.DATA, sample())
        with self.assertRaises(rd.ApfsError):
            rd.Container(file)
        writer.finish()
        self.assertEqual([v.name for v in rd.Container(file).volumes], ["New"])  # not the old, higher transaction

    def test_queue_limits_are_what_macos_uses(self):
        for blocks, pool, want in ((786_432, 75, (1, 347)), (524_288, 51, (1, 231)), (7_340_032, 678, (1, 512)),
                                   (7_026_427, 651, (1, 512)), (488_112_128, 45_045, (40, 512))):
            self.assertEqual(wr.queue_limits(blocks, pool), want, blocks)

    def test_name_hashes_are_what_macos_writes(self):
        for name, crc in (("private-dir", 0x2B29A3), ("root", 0x2D9C79), (".fseventsd", 0x272F85), ("a", 0x1E55EC),
                          ("Ünïcode ß.txt", 0xEAA4F), ("0000000007b03ae1", 0x1AAE94)):
            raw = name.encode() + b"\0"
            self.assertEqual(rd.name_field(raw), crc << 10 | len(raw), name)
        self.assertEqual(rd.name_field("É\0".encode()) >> 10, rd.name_field("e\u0301\0".encode()) >> 10)
        self.assertNotEqual(rd.name_field(b"A\0", fold=False), rd.name_field(b"a\0", fold=False))

    def test_refuses_what_it_cannot_do(self):
        file = self.image()
        for blocks in (wr.MIN_BLOCKS - 1, wr.MAX_BLOCKS + 1):
            with self.assertRaises(rd.ApfsError):
                wr.ContainerWriter(file, 0, blocks)
        writer = wr.ContainerWriter(file, 0, ODD)
        with self.assertRaises(rd.ApfsError):
            writer.write(ODD - 1, bytes(2 * BLOCK))
        with self.assertRaises(rd.ApfsError):
            writer.space.mark(0)  # the superblock's
        with self.assertRaisesRegex(rd.ApfsError, "too small"):
            writer.space.take(ODD)
        pipe = File(0o010644)
        root = File(IFDIR | 0o755)
        root.children[b"pipe\0"] = (pipe, 0)
        with self.assertRaisesRegex(rd.ApfsError, "neither a file"):
            writer.volume("Data", wr.DATA, root)


class AdoptTest(ImageCase):
    OLD = 600_000

    def setUp(self):
        self.source = self.image(self.OLD, "source")
        writer = wr.ContainerWriter(self.source, 0, self.OLD, xid=40)
        root = sample()
        new_file(root, "Extensions", None, IFDIR | 0o755)
        writer.volume("System", wr.SYSTEM, root)
        writer.finish()
        self.before = flat(load(rd.Container(self.source).volumes[0]))
        self.target = self.image()
        for at in range(0, self.OLD * BLOCK, 1 << 24):
            chunk = os.pread(self.source.fileno(), 1 << 24, at)
            if any(chunk):
                os.pwrite(self.target.fileno(), chunk, at)

    def writer(self) -> tuple:
        old = rd.Container(self.target)
        return old.volumes[0], wr.ContainerWriter(self.target, 0, ODD, old.sb["block_count"], old.sb["next_xid"],
                                                  old.sb["next_oid"])

    def test_adopts_and_adds(self):
        volume, writer = self.writer()
        bundle, group = File(IFDIR | 0o755), uuid.uuid4()
        for i in range(200):
            new_file(bundle, f"part {i}", bytes([i]) * 6000)
        writer.adopt(volume, group, {"Extensions": {b"New.bundle\0": bundle}})
        writer.volume("Data", wr.DATA, sample(), group, group)
        writer.finish()
        system, data = recount(self, self.target).volumes
        self.assertEqual((system.sb["volume_group"], data.sb["uuid"]), (group.bytes, group.bytes))
        after = flat(load(system))
        added = {name for name in after if name.startswith("/Extensions/New.bundle")}
        self.assertEqual(len(added), 201)
        self.assertEqual(after["/Extensions/New.bundle/part 7"][5], bytes([7]) * 6000)
        rest = {name: value for name, value in after.items() if name not in added}
        for tree in (rest, self.before):
            tree["/Extensions"] = tree["/Extensions"][:4]  # its times change
        self.assertEqual(rest, self.before)

    def test_adopts_unchanged(self):
        volume, writer = self.writer()
        writer.adopt(volume, uuid.uuid4())
        writer.finish()
        self.assertEqual(flat(load(recount(self, self.target).volumes[0])), self.before)

    def test_refuses_a_name_that_exists(self):
        volume, writer = self.writer()
        with self.assertRaisesRegex(rd.ApfsError, "already in"):  # the volume doesn't tell upper from lower case
            writer.adopt(volume, uuid.uuid4(), {"": {b"EXTENSIONS\0": File(IFDIR | 0o755)}})

    def test_refuses_numbers_that_would_be_used_again(self):
        volume, _ = self.writer()
        with self.assertRaisesRegex(rd.ApfsError, "used again"):
            wr.ContainerWriter(self.target, 0, ODD, self.OLD).adopt(volume, uuid.uuid4())


class DamageTest(ImageCase):
    def setUp(self):
        self.file = self.image()
        writer = wr.ContainerWriter(self.file, 0, ODD)
        writer.volume("Data", wr.DATA, sample())
        writer.finish()

    def damage(self, block: int, at: int, reseal: bool, value: bytes = b"\xff\xff") -> None:
        data = bytearray(os.pread(self.file.fileno(), BLOCK, block * BLOCK))
        data[at:at + len(value)] = value
        os.pwrite(self.file.fileno(), rd.seal(data) if reseal else data, block * BLOCK)

    def test_flipped_bytes_are_noticed(self):
        for find in (lambda v: v.root(), lambda v: v.omap.number, lambda v: v.sb["extentref_tree_oid"]):
            volume = rd.Container(self.file).volumes[0]
            block = find(volume)
            good = os.pread(self.file.fileno(), BLOCK, block * BLOCK)
            self.damage(block, 700, reseal=False, value=bytes([good[700] ^ 1]))
            with self.assertRaises(rd.ApfsError):
                volume = rd.Container(self.file).volumes[0]
                load(volume)
                list(volume.data_blocks())
            os.pwrite(self.file.fileno(), good, block * BLOCK)

    def test_entries_outside_a_node_are_noticed(self):
        volume = rd.Container(self.file).volumes[0]
        for at in (36, 40, 42, 58, 62):  # count of keys, table of contents, first entry
            good = os.pread(self.file.fileno(), BLOCK, volume.root() * BLOCK)
            self.damage(volume.root(), at, reseal=True)
            with self.assertRaises(rd.ApfsError, msg=str(at)):
                list(rd.Container(self.file).volumes[0].records())
            os.pwrite(self.file.fileno(), good, volume.root() * BLOCK)

    def test_short_and_foreign_images(self):
        os.ftruncate(self.file.fileno(), 100 * BLOCK)
        with self.assertRaises(rd.ApfsError):
            rd.Container(self.file)
        with self.assertRaises(rd.ApfsError):
            rd.Container(self.image())


class TreePathTest(unittest.TestCase):
    def setUp(self):
        self.root = TreePath(sample())

    def test_reads_and_changes(self):
        path = self.root / "a/b" / "c.plist"
        path.parent.mkdir(parents=True)
        path.write_bytes(b"one")
        path.write_text("two")
        path.chmod(0o600)
        self.assertEqual([str(each) for each in (self.root / "a").rglob("*")], ["/a/b", "/a/b/c.plist"])
        path.chown(501, 20)
        self.assertEqual((path.read_bytes(), oct(path.file().mode), path.file().uid), (b"two", "0o100600", 501))
        self.assertTrue((self.root / "HELLO.txt").is_file() and (self.root / "link").is_symlink())
        self.assertFalse((self.root / "hello.txt/x").exists())
        self.assertEqual(str(path), "/a/b/c.plist")

    def test_refuses(self):
        with self.assertRaises(FileExistsError):
            (self.root / "Folder").mkdir()
        with self.assertRaises(FileNotFoundError):
            (self.root / "folder").read_bytes()
        with self.assertRaises(IsADirectoryError):
            (self.root / "folder").write_bytes(b"")
        with self.assertRaises(FileNotFoundError):
            (self.root / "no/file").write_bytes(b"")
        packed = (self.root / "empty").file()
        packed.bsd_flags |= 0x20
        with self.assertRaisesRegex(rd.ApfsError, "compressed"):
            (self.root / "empty").read_bytes()


if __name__ == "__main__":
    unittest.main()
