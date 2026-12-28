"""Host tests for the NVRAM store: core/kext/nvram_store.cpp and nvram_vars.hpp on FAT32 and FAT16 disk images.

The images are built here from the FAT specification, with the file's clusters placed on purpose, so the test
knows which blocks the store may touch without asking the code under test. fsck.fat runs too where installed.
"""

import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
from pathlib import Path

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

import nvram  # noqa: E402


FILE = 64 * 1024
NAME = b"PI5NVRAMBIN"
FIRST = 2048  # partition start, in blocks
BASIC = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
APFS = uuid.UUID("7C3457EF-0000-11AA-AA11-00306543ECAC")


def fat_image(path, *, fat32=True, block=512, spc=1, start=5, layout=None, size=FILE, name=NAME, data=None, gpt=True,
              attr=0x20, dir_pad=0, end=None):
    """One disk with an APFS-typed partition of noise and a FAT partition holding the file. Returns the disk blocks
    of the file's data, in file order. layout: the file's clusters (default: contiguous from `start`)."""
    clusters = 65600 if fat32 else 5000
    width = 4 if fat32 else 2
    reserved, fats = (32, 2) if fat32 else (1, 2)
    fat_blocks = -(-(clusters + 2) * width // block)
    root_blocks = 0 if fat32 else 512 * 32 // block
    data_start = reserved + fats * fat_blocks + root_blocks
    total = data_start + clusters * spc
    count = -(-size // (spc * block))
    chain = layout or list(range(start, start + count))
    fat = [0] * (clusters + 2)
    eoc = 0x0FFFFFFF if fat32 else 0xFFFF
    fat[0], fat[1] = eoc & ~7, eoc
    root_chain = []
    entries = struct.pack("<11sB20x", b"BOOT       ", 8)
    # Unrelated entries first, among them a deleted file and a long name that carry our name's letters.
    entries += b"\xe5" + NAME[1:] + bytes(21) + NAME[:11] + b"\x0f" + bytes(20)
    entries += b"".join(struct.pack("<11sB20x", b"F%07dTXT" % i, 0x20) for i in range(dir_pad))
    entries += struct.pack("<11sB8xH4xHI", name, attr, chain[0] >> 16, chain[0] & 0xFFFF, size)
    if fat32:
        need = -(-(len(entries) + 32) // (spc * block))
        root_chain = [2] + list(range(3000, 3000 + need - 1))
    for c in (root_chain, chain):
        for a, b in zip(c, c[1:]):
            fat[a] = b
        if c:
            fat[c[-1]] = eoc
    if end is not None:
        fat[chain[-1]] = end

    boot = bytearray(block)
    boot[0:3], boot[3:11] = b"\xeb\x58\x90", b"MSWIN4.1"
    struct.pack_into("<HBHBHHBHHHII", boot, 11, block, spc, reserved, fats, 0 if fat32 else 512,
                     total if total < 65536 and not fat32 else 0, 0xF8, 0 if fat32 else fat_blocks, 63, 255, FIRST,
                     0 if total < 65536 and not fat32 else total)
    if fat32:
        struct.pack_into("<IHHIHH", boot, 36, fat_blocks, 0, 0, 2, 1, 6)
        struct.pack_into("<BBBI11s8s", boot, 64, 0x80, 0, 0x29, 0x1234, b"BOOT       ", b"FAT32   ")
    else:
        struct.pack_into("<BBBI11s8s", boot, 36, 0x80, 0, 0x29, 0x1234, b"BOOT       ", b"FAT16   ")
    boot[510:512] = b"\x55\xaa"

    with path.open("wb") as f:
        f.truncate((FIRST + total + 4096) * block)

        def put(lba, raw):
            f.seek(lba * block)
            f.write(raw)

        cluster = lambda c: FIRST + data_start + (c - 2) * spc  # noqa: E731
        put(FIRST, boot)
        if fat32:
            info = bytearray(block)
            struct.pack_into("<I", info, 0, 0x41615252)
            used = sum(1 for v in fat[2:] if v)
            struct.pack_into("<III", info, 484, 0x61417272, clusters - used, 4000)
            struct.pack_into("<I", info, 508, 0xAA550000)
            put(FIRST + 1, info)
            put(FIRST + 6, boot)
            put(FIRST + 7, info)
        for i in range(fats):
            put(FIRST + reserved + i * fat_blocks, struct.pack(f"<{len(fat)}{'I' if fat32 else 'H'}", *fat))
        if fat32:
            raw = entries.ljust(len(root_chain) * spc * block, b"\0")
            for i, c in enumerate(root_chain):
                put(cluster(c), raw[i * spc * block:(i + 1) * spc * block])
        else:
            put(FIRST + data_start - root_blocks, entries)
        blocks = [cluster(c) + i for c in chain for i in range(spc)][:size // block]
        for i, lba in enumerate(blocks if data else []):
            put(lba, data[i * block:(i + 1) * block])

        table = bytearray(block)
        table[510:512] = b"\x55\xaa"
        noise = FIRST + total + 8
        if gpt:
            table[446 + 4] = 0xEE
            header = bytearray(block)
            header[0:8] = b"EFI PART"
            struct.pack_into("<QII", header, 72, 2, 128, 128)
            put(1, header)
            rows = [(APFS, noise, noise + 1000), (BASIC, FIRST, FIRST + total - 1)]
            put(2, b"".join(t.bytes_le + uuid.uuid4().bytes_le + struct.pack("<QQ", a, b) + bytes(80)
                            for t, a, b in rows))
        else:
            table[446 + 4] = 0x83
            struct.pack_into("<II", table, 446 + 8, noise, 1000)
            table[462 + 4] = 0x0C if fat32 else 0x0E
            struct.pack_into("<II", table, 462 + 8, FIRST, total)
        put(0, table)
        put(noise, random.Random(3).randbytes(1000 * block))
    return blocks


def scattered(spc, block, pieces, base=100):
    """The file's clusters in `pieces` runs, later runs at lower addresses."""
    count = FILE // (spc * block)
    cuts = [count * i // pieces for i in range(pieces + 1)]
    return [base + (pieces - 1 - p) * (count + 3) + i for p in range(pieces) for i in range(cuts[p + 1] - cuts[p])]


class Store(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.dir = Path(cls.tmp.name)
        cls.exe = cls.dir / "driver"
        kext = source_tree.KEXT
        subprocess.run([cxx, "-std=c++20", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", *kext.includes, kext / "nvram_store.cpp",
                        TESTS / "nvram_store_driver.cpp", "-o", cls.exe], check=True)

    def run_driver(self, *args):
        r = subprocess.run([self.exe, *map(str, args)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r.stdout.strip()

    def fsck(self, path):
        """fsck.fat's findings for the FAT partition, or None where it isn't installed."""
        tool = shutil.which("fsck.fat")
        if not tool:
            return None
        part = self.dir / "part.img"
        with path.open("rb") as f:
            f.seek(FIRST * 512)
            part.write_bytes(f.read())
        r = subprocess.run([tool, "-n", part], capture_output=True, text=True)
        return r.returncode, r.stdout

    VARIANTS = {
        "fat32": {},
        "fat32 mbr": {"gpt": False},
        "fat32 8 per cluster": {"spc": 8},
        "fat32 fragmented": {"layout": scattered(1, 512, 16)},
        "fat32 fragmented, uneven": {"spc": 8, "layout": scattered(8, 512, 5)},
        "fat32 long directory": {"dir_pad": 200},
        "fat32 4096-byte blocks": {"block": 4096},
        "fat16": {"fat32": False, "spc": 4},
        "fat16 mbr fragmented": {"fat32": False, "spc": 4, "gpt": False, "layout": scattered(4, 512, 7)},
        "fat16 large clusters": {"fat32": False, "spc": 64},
    }

    def test_commits_touch_only_the_file(self):
        for label, options in self.VARIANTS.items():
            with self.subTest(label):
                img = self.dir / "disk.img"
                block = options.get("block", 512)
                own = fat_image(img, **options)
                before, checked = img.read_bytes(), self.fsck(img) if block == 512 else None
                if checked:
                    self.assertEqual(checked[0], 0, checked[1])
                self.assertIn("ok sequence=0 copy=0 bytes=0", self.run_driver("open", img, block))
                for i in range(1, 4):
                    blob = random.Random(i).randbytes(0x4000)
                    (self.dir / "blob").write_bytes(blob)
                    written = [int(x) for x in self.run_driver("commit", img, block, self.dir / "blob").split()]
                    half = len(own) // 2
                    copy = own[half * ((i + 1) % 2):][:20480 // block]
                    self.assertEqual(written, copy)
                    self.assertIn(f"ok sequence={i} copy={(i + 1) % 2} bytes=16384 crc={zlib_crc(blob)}",
                                  self.run_driver("open", img, block))
                after = bytearray(img.read_bytes())
                for lba in own:
                    after[lba * block:(lba + 1) * block] = before[lba * block:(lba + 1) * block]
                self.assertTrue(after == before, "a block outside the file changed")
                if checked:
                    self.assertEqual(self.fsck(img), checked)

    def test_partition_number(self):
        img = self.dir / "number.img"
        for gpt in (True, False):
            fat_image(img, gpt=gpt)
            self.assertIn(" partition=2", self.run_driver("open", img, 512))

    def test_power_cuts(self):
        for label in ("fat32", "fat32 fragmented", "fat32 4096-byte blocks", "fat16 mbr fragmented"):
            with self.subTest(label):
                img = self.dir / "disk.img"
                fat_image(img, **self.VARIANTS[label])
                out = self.run_driver("powercut", img, self.VARIANTS[label].get("block", 512))
                self.assertRegex(out, r"^cuts=\d{3} ")

    def committed(self, path, n, **options):
        own = fat_image(path, **options)
        for i in range(n):
            (self.dir / "blob").write_bytes(bytes([i + 1]) * 100)
            self.run_driver("commit", path, 512, self.dir / "blob")
        return own

    def test_damaged_copies(self):
        img = self.dir / "disk.img"
        own = self.committed(img, 2)
        good = img.read_bytes()

        def damage(*offsets):
            raw = bytearray(good)
            for o in offsets:
                raw[own[o // 512] * 512 + o % 512] ^= 1
            img.write_bytes(raw)
            return self.run_driver("open", img, 512)

        self.assertIn("sequence=2 copy=1", damage())
        for offset in (0, 8, 16, 20, 4096, 20479):  # magic, sequence, length, CRC, blob, unused tail
            self.assertIn("sequence=1 copy=0", damage(32768 + offset))
            self.assertIn("sequence=2 copy=1", damage(offset))
        self.assertEqual(damage(100, 32868), "none: PI5NVRAM.BIN has no usable copy")

    def test_refuses_what_it_does_not_understand(self):
        cases = {
            "no PI5NVRAM.BIN on the startup disk": [{"name": b"OTHER   BIN"}, {"attr": 0x10}],
            "PI5NVRAM.BIN is not 64 KiB": [{"size": FILE - 512}, {"size": 2 * FILE}, {"size": 0, "layout": [5]}],
            "PI5NVRAM.BIN is in too many pieces": [{"layout": scattered(1, 512, 17)}],
            "PI5NVRAM.BIN has a broken cluster chain": [
                {"end": 0}, {"end": 5}, {"end": 0x0FFFFFF7}, {"end": 4000}, {"layout": [70000] * 128},
                {"start": 0}],
            "PI5NVRAM.BIN has no usable copy": [{"data": b"somebody else's 64 KiB file ....".ljust(32) * 2048}],
        }
        img = self.dir / "disk.img"
        for reason, variants in cases.items():
            for options in variants:
                with self.subTest(reason, options=str(options)[:60]):
                    try:
                        fat_image(img, **options)
                    except IndexError:  # the chain starts outside the FAT: only the directory entry can say so
                        fat_image(img)
                        raw = img.read_bytes()
                        entry = raw.index(NAME + b"\x20")
                        with img.open("r+b") as f:
                            f.seek(entry + 20)
                            f.write(struct.pack("<H4xH", 1, 4464))
                    self.assertEqual(self.run_driver("open", img, 512), f"none: {reason}")
        img.write_bytes(bytes(1 << 20))
        self.assertEqual(self.run_driver("open", img, 512), "none: no usable partition table")

    def test_file_changed_under_a_running_system(self):
        img, other = self.dir / "disk.img", self.dir / "other.img"
        layout = list(range(200, 328))
        self.committed(img, 2, layout=layout)
        good = img.read_bytes()

        def behind(raw):
            other.write_bytes(raw)
            return self.run_driver("behind", img, 512, other)

        self.assertEqual(behind(good), "committed writes=40")
        # deleted: the directory entry goes first, the clusters still hold our data
        deleted = bytearray(good)
        deleted[good.index(NAME + b"\x20")] = 0xE5
        self.assertEqual(behind(deleted), "no PI5NVRAM.BIN on the startup disk writes=0")
        # deleted, and the clusters now belong to another file whose directory entry is not written yet
        own = fat_image(other, layout=layout)
        reused = bytearray(good)
        reused[own[3] * 512:own[3] * 512 + 512] = b"x" * 512
        self.assertEqual(behind(reused), "PI5NVRAM.BIN was moved or changed by something else writes=0")
        # copied to a new place
        self.committed(other, 2, layout=list(range(900, 1028)))
        self.assertEqual(self.run_driver("behind", img, 512, other),
                         "PI5NVRAM.BIN was moved or changed by something else writes=0")


def zlib_crc(data):
    import zlib
    return f"{zlib.crc32(data):08x}"


class Variables(Store):
    """nvram_vars.hpp on banks as XNU writes them: name=value NUL, 0xFF n for runs of 0x00 or 0xFF."""

    for _name in [n for n in dir(Store) if n.startswith("test_")]:
        locals()[_name] = None

    def bank(self, common=b"", system=b""):
        spec = nvram.NVRAMBootSpec()
        raw = bytearray(nvram.empty_bank(spec))
        raw[0x30:0x30 + len(common)] = common
        raw[spec.common_end + 16:spec.common_end + 16 + len(system)] = system
        path = self.dir / "bank"
        path.write_bytes(raw)
        return self.run_driver("vars", path).split("\n")

    def test_values(self):
        self.assertEqual(self.bank(), ["end"])
        self.assertEqual(
            self.bank(b"SystemAudioVolume=\x40\0blob=a\xff\x03b\xff\x82\0text=a=b\0", b"boot-volume=x\0"),
            ["common SystemAudioVolume keep 40", "common blob keep 6100000062ffff", "common text keep 613d62",
             "system boot-volume keep 78", "end"])

    def test_never_restored(self):
        names = ("boot-args csr-active-config csr-data amfi_get_out auto-boot auto-boot-once recovery-boot-mode "
                 "ResetNVRam ObliterateNVRam IONVRAM-DELETE-PROPERTY IONVRAM-FORCESYNCNOW-PROPERTY boot-command "
                 "com.apple.System.boot-nonce one-time-boot-command debug-enabled").split()
        kept = "boot-args2 boot-volume boot-arg bluetoothActiveControllerInfo wifi-country LocationServicesEnabled".split()
        lines = self.bank(b"".join(n.encode() + b"=1\0" for n in names + kept))
        self.assertEqual([x.split()[2] for x in lines[:-1]], ["drop"] * len(names) + ["keep"] * len(kept))
        # another GUID's prefix or a control character must not reach IODTNVRAM
        self.assertEqual([x.split(" ")[2] for x in self.bank(b"40A0:boot-args=1\0a\x07b=1\0")[:-1]], ["drop", "drop"])

    def test_malformed(self):
        self.assertEqual(self.bank(b"a=\xff\0"), ["common a keep malformed", "end"])
        self.assertEqual(self.bank(b"novalue\0"), ["broken"])
        self.assertEqual(self.bank(b"x" * 100 + b"=1\0b=2\0"), ["common b keep 32", "end"])
        path = self.dir / "bank"
        good = nvram.empty_bank(nvram.NVRAMBootSpec())
        rng = random.Random(7)
        for _ in range(60):  # must not read or write out of bounds (ASan)
            raw = bytearray(good)
            for _ in range(rng.randrange(1, 200)):
                raw[rng.choice((rng.randrange(80), rng.randrange(len(raw))))] = rng.randrange(256)
            path.write_bytes(raw[:rng.randrange(1, len(raw) + 1)])
            self.assertIn(self.run_driver("vars", path).split("\n")[-1], ("end", "broken"))


if __name__ == "__main__":
    unittest.main()
