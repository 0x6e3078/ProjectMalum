"""rosetta_nep_patch.py on synthetic Mach-O files. test_rosetta_hook.py runs the hook."""
from pathlib import Path
import contextlib
import io
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import rosetta_nep_patch as rp  # noqa: E402

def build_macho(n_emitters=1, cave_room=0x1000, junk_in_cave=False, fat=False, allocator=True):
    """A thin (or universal) arm64 MH_DYLIB: __TEXT = header + __text (filler, the emitter,
    the register allocator) + zero padding."""
    filler = [0xD503201F] * 64  # nop
    body = []
    for i in range(n_emitters):
        words = [w if w is not None else 0x94000000 | (0x100 + i) for w in rp.EMIT_WORD]
        body += filler + words
    body += filler
    if allocator:
        body += [rp.ALLOCATOR_ALL] + rp.ALLOCATOR + filler
    text_off = 0x1000
    text = struct.pack(f"<{len(body)}I", *body)
    seg_size = text_off + len(text) + cave_room
    sect = struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", text_off, len(text), text_off, 2, 0, 0, 0x80000400,
                       0, 0, 0)
    seg = struct.pack("<II16sQQQQiiII", 0x19, 72 + 80, b"__TEXT", 0, seg_size, 0, seg_size, 5, 5, 1, 0) + sect
    hdr = struct.pack("<IiiIIIII", rp.MH_MAGIC_64, rp.CPU_TYPE_ARM64, 0, 6, 1, len(seg), 0, 0)
    data = bytearray(seg_size)
    data[: len(hdr) + len(seg)] = hdr + seg
    data[text_off : text_off + len(text)] = text
    if junk_in_cave:
        data[(text_off + len(text) + 15) & ~15] = 0xAA
    if not fat:
        return bytes(data)
    head = struct.pack(">II", rp.FAT_MAGIC, 2)
    head += struct.pack(">iiIII", 0x01000007, 3, 0x4000, 0x10, 14)  # x86_64 placeholder slice
    head += struct.pack(">iiIII", rp.CPU_TYPE_ARM64, 0, 0x8000, len(data), 14)
    out = bytearray(0x8000 + len(data))
    out[: len(head)] = head
    out[0x8000:] = data
    return bytes(out)


def old_patched(data, words=rp.OLD_WORDS_V1):
    """`data` as an earlier version of the script left it, and as this one patches it."""
    new, _, emitter, cave = rp.patch_bytes(data)
    out = bytearray(new)
    out[cave : cave + 4 * len(rp.HOOK_WORDS)] = bytes(4 * len(rp.HOOK_WORDS))
    old = rp.cave_bytes(cave, emitter, words)
    out[cave : cave + len(old)] = old
    return bytes(out), new


class TestPatch(unittest.TestCase):
    def test_patch_and_idempotence(self):
        data = build_macho()
        new, state, emitter, cave = rp.patch_bytes(data)
        self.assertEqual(state, "unpatched")
        self.assertEqual(len(new), len(data))
        (first,) = struct.unpack_from("<I", new, emitter)
        self.assertEqual(first, rp.branch(emitter, cave))
        self.assertEqual(new[cave : cave + 4 * len(rp.HOOK_WORDS)], rp.cave_bytes(cave, emitter))
        self.assertEqual(cave % 16, 0)
        # Only the emitter's first word and the hook changed.
        diff = [i for i in range(len(data)) if data[i] != new[i]]
        self.assertTrue(all(emitter <= i < emitter + 4 or cave <= i < cave + 4 * len(rp.HOOK_WORDS) for i in diff))
        again, state2, _, _ = rp.patch_bytes(new)
        self.assertEqual(state2, "patched")
        self.assertEqual(again, new)

    def test_universal_file(self):
        data = build_macho(fat=True)
        new, state, emitter, cave = rp.patch_bytes(data)
        self.assertEqual(state, "unpatched")
        self.assertEqual(new[:0x8000], data[:0x8000])
        (first,) = struct.unpack_from("<I", new, 0x8000 + emitter)
        self.assertEqual(first, rp.branch(emitter, cave))

    def test_refusals(self):
        for data, msg in (
            (build_macho(n_emitters=0), "exactly one"),
            (build_macho(n_emitters=2), "exactly one"),
            (build_macho(cave_room=0), "no room"),
            (build_macho(junk_in_cave=True), "not empty"),
            (build_macho(allocator=False), "register allocator"),
            (b"\x7fELF" + bytes(60), "not an arm64"),
        ):
            with self.assertRaisesRegex(rp.PatchError, msg):
                rp.patch_bytes(data)
        data = bytearray(build_macho())
        _, _, emitter, _ = rp.plan(bytes(data))
        struct.pack_into("<I", data, emitter, 0x14000010)  # some other branch
        with self.assertRaisesRegex(rp.PatchError, "neither"):
            rp.patch_bytes(bytes(data))

    def test_cli_in_place(self):
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(io.StringIO()):
            f = Path(td) / "libRosettaAot.dylib"
            f.write_bytes(build_macho())
            f.chmod(0o755)
            self.assertEqual(rp.main([str(f)]), 0)
            self.assertTrue((Path(td) / "libRosettaAot.dylib.nep-orig").exists())
            self.assertEqual(rp.main(["--check", str(f)]), 0)
            self.assertEqual(f.stat().st_mode & 0o777, 0o755)
            self.assertEqual(rp.plan(f.read_bytes())[0], "patched")
            self.assertEqual(rp.main([str(f)]), 0)  # already patched: no change
            self.assertEqual((Path(td) / "libRosettaAot.dylib.nep-orig").read_bytes(), build_macho())

    def test_check_exit_codes(self):
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(io.StringIO()):
            f = Path(td) / "lib"
            f.write_bytes(build_macho())
            self.assertEqual(rp.main(["--check", str(f)]), 2)
            f.write_bytes(old_patched(build_macho())[0])
            self.assertEqual(rp.main(["--check", str(f)]), 2)
            self.assertEqual(f.read_bytes(), old_patched(build_macho())[0])  # --check writes nothing

    def test_upgrade_first_version(self):
        old, want = old_patched(build_macho())
        self.assertEqual(rp.plan(old)[0], "patched-v1")
        new, state, _, _ = rp.patch_bytes(old)
        self.assertEqual(state, "patched-v1")
        self.assertEqual(new, want)
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(io.StringIO()):
            f = Path(td) / "lib"
            f.write_bytes(old)
            self.assertEqual(rp.main([str(f)]), 0)
            self.assertEqual(f.read_bytes(), want)
            self.assertFalse((Path(td) / "lib.nep-orig").exists())  # the backup is of an original only
        # Something after the old hook where the new one needs room.
        junk = bytearray(old)
        _, _, _, cave = rp.plan(old)
        junk[cave + 4 * len(rp.HOOK_WORDS) - 4] = 0xAA
        with self.assertRaisesRegex(rp.PatchError, "earlier version"):
            rp.patch_bytes(bytes(junk))
        old, want = old_patched(build_macho(), rp.OLD_WORDS_V2)
        self.assertEqual(rp.plan(old)[0], "patched-v2")
        self.assertEqual(rp.patch_bytes(old)[0], want)


if __name__ == "__main__":
    unittest.main()
