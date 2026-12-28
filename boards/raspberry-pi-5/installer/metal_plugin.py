#!/usr/bin/env python3
"""The Metal plug-in as a release file: pack it, or fetch the pinned one.

    metal_plugin.py fetch [DIR]          download it (default build/downloads), check it, print the bundle's path
    metal_plugin.py pack BUNDLE OUT      make the release file from a bundle (release_plugin.py does)

Building MalumV3DMetal.bundle needs Homebrew's LLVM and about 1 GB, so malum-install uses this file instead. The
kernel has to trust the plug-in's two CDHashes; they are pinned here with the file, so an install can pack the
kernel before it downloads anything.
"""
from __future__ import annotations

import gzip
import hashlib
import io
import shutil
import sys
import tarfile
import tempfile
from pathlib import Path

NAME = "MalumV3DMetal.bundle"
# drivers/v3d71/metal/release_plugin.py builds the bundle and writes the three pins. Set the tag in the URL by hand.
URL = "https://github.com/Cam396/ProjectMalum/releases/download/v0.3.6/MalumV3DMetal.bundle.tar.gz"
BYTES = 19128667
SHA256 = "37ca511ec9b348b1ccd8b0b89d835989438dbb00a09ca5efcc998d2ab7775170"
CDHASHES = ("73695d256f3d36610a774be85306bca877501714", "dd562bd18030259c58943752bbc4a4df5d25d120")  # arm64, arm64e
FILES = {"Contents/Info.plist": 0o644, "Contents/MacOS/MalumV3DMetal": 0o755,
         "Contents/Resources/THIRD_PARTY_NOTICES.txt": 0o644, "Contents/_CodeSignature/CodeResources": 0o644}


def pack(bundle: Path) -> bytes:
    """The release file: always the same bytes for the same bundle."""
    found = sorted(str(p.relative_to(bundle)) for p in bundle.rglob("*") if not p.is_dir())
    if bundle.name != NAME or found != sorted(FILES):
        raise ValueError(f"{bundle} holds {found}, not the files of a {NAME}")
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for name in sorted(FILES):
            data = (bundle / name).read_bytes()
            entry = tarfile.TarInfo(f"{NAME}/{name}")
            entry.size, entry.mode = len(data), FILES[name]
            tar.addfile(entry, io.BytesIO(data))
    return gzip.compress(raw.getvalue(), 9, mtime=0)


def unpack(archive: Path, directory: Path) -> Path:
    """The bundle inside a release file whose SHA-256 has been checked, unpacked into directory."""
    bundle = directory / NAME
    staged = Path(tempfile.mkdtemp(prefix=".plugin.", dir=directory))
    try:
        with tarfile.open(archive, "r:gz") as tar:
            entries = {e.name: e for e in tar.getmembers()}
            if sorted(entries) != sorted(f"{NAME}/{n}" for n in FILES) or not all(e.isreg() for e in entries.values()):
                raise ValueError(f"{archive} doesn't hold a {NAME}")
            for name, mode in FILES.items():
                out = staged / NAME / name
                out.parent.mkdir(parents=True, exist_ok=True)
                with tar.extractfile(entries[f"{NAME}/{name}"]) as source, out.open("wb") as target:
                    shutil.copyfileobj(source, target)
                out.chmod(mode)
        if bundle.exists():
            shutil.rmtree(bundle)
        (staged / NAME).replace(bundle)
    finally:
        shutil.rmtree(staged, ignore_errors=True)
    return bundle


def main() -> None:
    if len(sys.argv) in (2, 3) and sys.argv[1] == "fetch":
        import install_media

        where = Path(sys.argv[2]) if len(sys.argv) == 3 else Path(__file__).resolve().parents[3] / "build/downloads"
        try:
            print(install_media.fetch_plugin(where))
        except (install_media.MediaError, OSError) as error:
            sys.exit(f"metal_plugin: {error}")
    elif len(sys.argv) == 4 and sys.argv[1] == "pack":
        data = pack(Path(sys.argv[2]))
        Path(sys.argv[3]).write_bytes(data)
        print(f"{len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
