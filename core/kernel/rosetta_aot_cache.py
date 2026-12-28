#!/usr/bin/env python3
"""Translate the Intel system libraries again, with the patched Rosetta translator (run on a Mac with Rosetta).

Apple ships the x86_64 shared cache with finished translations, aot_shared_cache.0 to .6 in the Rosetta cryptex.
Apple's translator made them, so they lack the changes of rosetta_nep_patch.py and libm, Accelerate and the rest
compute wrong values on the Cortex-A76. This runs the Mac's own oahd-helper with the patched libRosettaAot.dylib
over the caches in your copy of the cryptex and writes replacements. Nothing of Apple's is included or fetched.

    python3 malum-xlate/rosetta_aot_cache.py --translator libRosettaAot.dylib CRYPTEX OUT

CRYPTEX is the cryptex's disk image, or a folder with its files. See docs/ROSETTA.md for putting OUT on the Pi.
The method is Pectin's (github.com/Cosmo/pectin, tools/rosetta/adapt.py, MIT).
"""

from __future__ import annotations

import argparse
import contextlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Iterator

sys.path.insert(0, str(Path(__file__).resolve().parent))
import rosetta_nep_patch  # noqa: E402

HELPER = Path("/usr/libexec/rosetta/oahd-helper")
MAC_TRANSLATOR = "/Library/Apple/usr/lib/libRosettaAot.dylib"
CACHES = "System/Library/dyld"
LIBRARY = "dyld_shared_cache_x86_64"
MAGIC = b"AotCache"
# Magic, the translation's own UUID, the library cache's UUID, Rosetta's version, then sizes and mappings. Rosetta's
# runtime compares the library's UUID and the version. The first UUID changes with the content.
HEADER = 0xC0
LIBRARY_UUID = slice(0x18, 0x28)
VERSION = slice(0x28, 0x48)
# u64: the size of the mapped part and of the rest. Three mappings of address, size, file offset and protections:
# branch tables, data, code.
SIZES = 0x48
MAPPINGS = (0x60, 0x80, 0xA0)
# Each library cache and its translation share 4 GB of addresses.
WINDOW = 1 << 32


class CacheError(Exception):
    pass


def libraries(dyld: Path) -> list[Path]:
    """The caches in the order that numbers their translations: the main one, then .01, .02, ..."""
    found = sorted(p for p in dyld.glob(LIBRARY + "*") if p.name == LIBRARY or p.suffix[1:].isdigit())
    if not found or found[0].name != LIBRARY:
        raise CacheError(f"{dyld}: no {LIBRARY}")
    return found


def read_header(path: Path) -> bytes:
    with path.open("rb") as f:
        head = f.read(HEADER)
    if len(head) != HEADER or not head.startswith(MAGIC):
        raise CacheError(f"{path}: not a translated shared cache")
    return head


def check(new: Path, apple: Path) -> None:
    """The replacement must describe the same caches and the same Rosetta. Its code is a little longer than Apple's."""
    ours, theirs = read_header(new), read_header(apple)
    if ours[VERSION] != theirs[VERSION]:
        raise CacheError("this Mac's Rosetta is another version than the cryptex's: the Pi would refuse the result")
    if ours[LIBRARY_UUID] != theirs[LIBRARY_UUID]:
        raise CacheError(f"{new.name}: a translation of other libraries")
    if sum(struct.unpack_from("<2Q", ours, SIZES)) != new.stat().st_size:
        raise CacheError(f"{new.name}: incomplete")
    for at in MAPPINGS:
        (address, size), (apples, _) = (struct.unpack_from("<2Q", head, at) for head in (ours, theirs))
        if address // WINDOW != apples // WINDOW or address % WINDOW + size > WINDOW:
            raise CacheError(f"{new.name}: the layout doesn't fit between the libraries")
    with new.open("rb") as a, apple.open("rb") as b:
        while True:
            x, y = a.read(1 << 24), b.read(1 << 24)
            if x != y:
                return
            if not x:
                raise CacheError(f"{new.name}: the same as Apple's translation, so the patch had no effect")


def prepare_helper(work: Path, translator: Path) -> Path:
    """A copy of the Mac's oahd-helper that loads the patched translator. Signing drops Apple's restrictions."""
    helper = work / "oahd-helper"
    shutil.copyfile(HELPER, helper)
    shutil.copyfile(translator, work / "translator.dylib")
    helper.chmod(0o755)
    for command in (
        ["install_name_tool", "-change", MAC_TRANSLATOR, "@executable_path/translator.dylib"],
        ["codesign", "-f", "-s", "-"],
    ):
        subprocess.run([*command, str(helper)], check=True, capture_output=True)
    return helper


def translate(helper: Path, library: Path, out: Path) -> None:
    with library.open("rb") as source, out.open("xb+") as target:
        fds = (source.fileno(), target.fileno())
        subprocess.run([str(helper), *map(str, fds)], pass_fds=fds, check=True)


def compress(source: Path, folder: Path) -> Path:
    """Copy into folder with APFS compression, as Apple stores these files: about a third of the size."""
    pack = ["tar", "-C", str(source.parent), "-cf", "-", source.name]
    with subprocess.Popen(pack, stdout=subprocess.PIPE) as archive:
        unpack = ["tar", "-C", str(folder), "--no-fflags", "--hfsCompression", "-xf", "-"]
        subprocess.run(unpack, stdin=archive.stdout, check=True)
    if archive.returncode:
        raise CacheError(f"could not copy {source}")
    return folder / source.name


@contextlib.contextmanager
def caches_of(cryptex: Path) -> Iterator[Path]:
    if cryptex.is_dir():
        yield cryptex / CACHES if (cryptex / CACHES).is_dir() else cryptex
        return
    with tempfile.TemporaryDirectory() as mount:
        attach = ["hdiutil", "attach", "-quiet", "-readonly", "-nobrowse", "-noverify"]
        subprocess.run([*attach, "-imagekey", "diskimage-class=CRawDiskImage", "-mountpoint", mount, str(cryptex)],
                       check=True)
        try:
            yield Path(mount) / CACHES
        finally:
            subprocess.run(["hdiutil", "detach", "-quiet", mount], check=True)


def run(dyld: Path, translator: Path, out: Path) -> None:
    if rosetta_nep_patch.plan(translator.read_bytes())[0] != "patched":
        raise CacheError(f"{translator} is not patched: run rosetta_nep_patch.py --sign on it first")
    todo = [(library, dyld / f"aot_shared_cache.{i}") for i, library in enumerate(libraries(dyld))]
    for _, apple in todo:
        read_header(apple)
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as directory:
        work, small = Path(directory), Path(directory) / "small"
        small.mkdir()
        helper = prepare_helper(work, translator)
        for library, apple in todo:
            done = out / apple.name
            if done.exists():
                check(done, apple)
                print(f"{done.name}: already there")
                continue
            # One at a time: uncompressed they are over 1 GB each.
            if shutil.disk_usage(out).free < 2 * apple.stat().st_size:
                raise CacheError(f"not enough free space for {apple.name}. Run this again to go on from there")
            raw = work / apple.name
            translate(helper, library, raw)
            check(raw, apple)
            packed = compress(raw, small)
            raw.unlink()
            packed.chmod(0o755)
            os.replace(packed, done)
            print(f"{done.name}: {done.stat().st_blocks * 512 / 1e6:.0f} MB on disk", flush=True)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("cryptex", type=Path, help="the Rosetta cryptex: its disk image or a folder with its files")
    ap.add_argument("out", type=Path, help="folder for the new aot_shared_cache files")
    ap.add_argument("--translator", type=Path, required=True, help="libRosettaAot.dylib from rosetta_nep_patch.py")
    args = ap.parse_args(argv)
    if sys.platform != "darwin" or not HELPER.exists():
        print("needs a Mac with Rosetta: softwareupdate --install-rosetta", file=sys.stderr)
        return 1
    try:
        with caches_of(args.cryptex) as dyld:
            run(dyld, args.translator, args.out)
    except (CacheError, rosetta_nep_patch.PatchError, OSError, struct.error) as e:
        print(e, file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as e:
        print(f"{e.cmd[0]} failed ({e.returncode}) {(e.stderr or b'').decode(errors='replace')}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
