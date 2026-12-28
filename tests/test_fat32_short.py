"""fat32.read_files must not hand back half a file."""

import io
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import fat32  # noqa: E402

SIZE = 64 << 20


class TestShortChain(unittest.TestCase):
    def test_a_chain_that_ends_early_is_an_error(self) -> None:
        f = io.BytesIO(bytes(SIZE))
        fat32.write(f, 0, SIZE, {"kernel_2712.img": b"k" * 100_000}, "BOOT", 1)
        self.assertEqual(len(fat32.read_files(f, 0)["kernel_2712.img"]), 100_000)
        fat = fat32.bpb(f, 0)["reserved"] * fat32.SECTOR
        image = f.getbuffer()
        link = next(c for c in range(2, 1000) if struct.unpack_from("<I", image, fat + 4 * c)[0] == c + 1)
        struct.pack_into("<I", image, fat + 4 * link, 0x0FFFFFFF)
        del image
        with self.assertRaisesRegex(ValueError, "cut short"):
            fat32.read_files(f, 0)


if __name__ == "__main__":
    unittest.main()
