"""dmg_to_raw.py on a tiny hand-made UDIF image."""

import contextlib
import io
import plistlib
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import dmg_to_raw  # noqa: E402


def dmg(data: bytes) -> bytes:
    """One raw run of one sector, stored as data."""
    mish = bytearray(244)
    mish[:4] = b"mish"
    struct.pack_into(">I", mish, 200, 1)
    struct.pack_into(">IIQQQQ", mish, 204, 1, 0, 0, 1, 0, len(data))
    xml = plistlib.dumps({"resource-fork": {"blkx": [{"Data": bytes(mish)}]}})
    koly = bytearray(512)
    koly[:4] = b"koly"
    struct.pack_into(">QQ", koly, 216, len(data), len(xml))
    struct.pack_into(">Q", koly, 492, 1)
    return data + xml + bytes(koly)


class TestRuns(unittest.TestCase):
    def convert(self, data: bytes) -> bytes:
        with tempfile.TemporaryDirectory() as tmp, contextlib.redirect_stdout(io.StringIO()):
            src, dst = Path(tmp, "a.dmg"), Path(tmp, "a.raw")
            src.write_bytes(dmg(data))
            dst.write_bytes(b"old")
            dmg_to_raw.convert_dmg(src, dst)
            return dst.read_bytes()

    def test_a_whole_run_replaces_the_old_image(self) -> None:
        self.assertEqual(self.convert(b"d" * 512), b"d" * 512)

    def test_a_short_run_is_an_error(self) -> None:
        with self.assertRaisesRegex(ValueError, "expected 512"):
            self.convert(b"d" * 100)


if __name__ == "__main__":
    unittest.main()
