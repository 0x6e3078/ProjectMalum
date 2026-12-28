"""rosetta_aot_cache.py with made-up files: order, checks, and what stays on disk. Nothing of Apple's is used."""

from __future__ import annotations

import contextlib
import hashlib
import io
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import rosetta_aot_cache as rc  # noqa: E402


def translation(number: int, version: int = 1, body: bytes = b"apple", code: int = 0x1000) -> bytes:
    head = bytearray(rc.HEADER)
    head[:8] = rc.MAGIC
    head[8:0x18] = hashlib.md5(body).digest()
    head[rc.LIBRARY_UUID] = bytes([number]) * 16
    head[rc.VERSION] = bytes([version]) * 32
    struct.pack_into("<2Q", head, rc.SIZES, rc.HEADER, len(body))
    for i, (at, size) in enumerate(zip(rc.MAPPINGS, (0x1000, 0x1000, code))):
        struct.pack_into("<2Q", head, at, number * rc.WINDOW + 0x80000000 + 0x1000 * i, size)
    return bytes(head) + body


class TestAotCache(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.dyld = self.root / "cryptex" / rc.CACHES
        self.dyld.mkdir(parents=True)
        for i, suffix in enumerate(("", ".01", ".02")):
            (self.dyld / (rc.LIBRARY + suffix)).write_bytes(bytes([i]))
            (self.dyld / f"aot_shared_cache.{i}").write_bytes(translation(i))
        for suffix in (".map", ".atlas"):
            (self.dyld / (rc.LIBRARY + suffix)).write_bytes(b"text")
        self.translator = self.root / "libRosettaAot.dylib"
        self.translator.write_bytes(b"x")
        self.out = self.root / "out"
        self.state = "patched"
        self.made: list[str] = []
        self.version = 1
        self.body = b"longer than apple's"
        self.code = 0x2000
        self.cut = 0
        self.other = 0

    def translate(self, helper: Path, library: Path, out: Path) -> None:
        self.made.append(library.name)
        self.assertEqual([p.name for p in out.parent.glob("aot_shared_cache.*")], [])  # one at a time
        data = translation(library.read_bytes()[0] + self.other, self.version, self.body, self.code)
        out.write_bytes(data[: len(data) - self.cut])

    def run_tool(self) -> None:
        with (
            mock.patch.object(rc.rosetta_nep_patch, "plan", lambda data: (self.state,)),
            mock.patch.object(rc, "prepare_helper", lambda work, translator: work / "helper"),
            mock.patch.object(rc, "translate", self.translate),
            mock.patch.object(rc, "compress", lambda a, folder: Path(shutil.copy(a, folder))),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            rc.run(self.dyld, self.translator, self.out)

    def test_numbers_follow_the_order_of_the_caches(self) -> None:
        self.run_tool()
        self.assertEqual(self.made, [rc.LIBRARY, rc.LIBRARY + ".01", rc.LIBRARY + ".02"])
        self.assertEqual({p.name: p.read_bytes() for p in self.out.iterdir()},
                         {f"aot_shared_cache.{i}": translation(i, body=self.body, code=self.code) for i in range(3)})

    def test_goes_on_where_it_stopped(self) -> None:
        self.run_tool()
        (self.out / "aot_shared_cache.1").unlink()
        self.made.clear()
        self.run_tool()
        self.assertEqual(self.made, [rc.LIBRARY + ".01"])

    def test_refuses_an_unpatched_translator(self) -> None:
        for self.state in ("unpatched", "patched-v1"):
            with self.assertRaisesRegex(rc.CacheError, "not patched"):
                self.run_tool()
        self.assertEqual(self.made, [])

    def test_refuses_another_rosetta_version(self) -> None:
        self.version = 2
        with self.assertRaisesRegex(rc.CacheError, "another version"):
            self.run_tool()
        self.assertEqual(list(self.out.iterdir()), [])

    def test_refuses_a_translation_without_the_patch(self) -> None:
        self.body, self.code = b"apple", 0x1000
        with self.assertRaisesRegex(rc.CacheError, "no effect"):
            self.run_tool()

    def test_refuses_other_libraries(self) -> None:
        self.other = 1
        with self.assertRaisesRegex(rc.CacheError, "other libraries"):
            self.run_tool()

    def test_refuses_another_layout(self) -> None:
        self.code = 0x80000000  # into the next library cache
        with self.assertRaisesRegex(rc.CacheError, "layout"):
            self.run_tool()

    def test_refuses_half_a_file(self) -> None:
        self.cut = 1
        with self.assertRaisesRegex(rc.CacheError, "incomplete"):
            self.run_tool()

    def test_needs_every_cache_and_translation(self) -> None:
        (self.dyld / "aot_shared_cache.2").unlink()
        with self.assertRaises(OSError):
            self.run_tool()
        self.assertEqual(self.made, [])
        (self.dyld / rc.LIBRARY).unlink()
        with self.assertRaisesRegex(rc.CacheError, "no dyld_shared_cache_x86_64"):
            self.run_tool()

    def test_stops_when_space_runs_out(self) -> None:
        with mock.patch.object(rc.shutil, "disk_usage", return_value=mock.Mock(free=10)):
            with self.assertRaisesRegex(rc.CacheError, "free space"):
                self.run_tool()
        self.assertEqual(list(self.out.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
