#!/usr/bin/env python3
"""The source archive of a release, and its pin in install.sh.

    release_source.py make v0.3.0 OUT_DIR     OUT_DIR/malum-v0.3.0.tar.gz from that tag, always the same bytes
    release_source.py pin v0.3.0 ARCHIVE      write the version and the archive's SHA-256 into install.sh
    release_source.py check                   download what install.sh points to and compare it

GitHub's own "Source code" archives may change their bytes, so the release gets this file instead. The checksum can't
be inside the archive it belongs to: tag, make, upload, pin, commit install.sh to main, check. The one line in the
README always takes install.sh from main.
"""
from __future__ import annotations

import gzip
import hashlib
import io
import re
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INSTALL = ROOT / "install.sh"
PINS = re.compile(r"^(    local pinned=)(\S*)\n(    local sha256=)(\S*)$", re.M)
NEEDED = (
    "malum-install",
    "boards/raspberry-pi-5/installer/malum_install.py",
    "boards/raspberry-pi-5/installer/COMMIT",
    "boards/raspberry-pi-5/config/pi5-usb.txt",
    "LICENSE",
    "boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Info.plist",
    "boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPi5.icns",
    "boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPiCM5.icns",
    "boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPi500.icns",
    "boards/raspberry-pi-5/types/MalumTypes.bundle/Contents/Resources/RaspberryPi500Plus.icns",
)


def name(version: str) -> str:
    if not re.fullmatch(r"v\d+\.\d+\.\d+[\w.-]*", version):
        raise SystemExit(f"{version!r} isn't a version like v0.3.0")
    return f"malum-{version}.tar.gz"


def make(version: str, directory: Path, commit: str | None = None) -> Path:
    """The archive of a tag (or, to try it, of any commit)."""
    out = directory / name(version)
    r = subprocess.run(["git", "-C", str(ROOT), "archive", "--format=tar", f"--prefix=malum-{version}/",
                        f"{commit or 'refs/tags/' + version}^{{commit}}"], capture_output=True)
    if r.returncode:
        raise SystemExit(r.stderr.decode().strip())
    with tarfile.open(fileobj=io.BytesIO(r.stdout)) as tar:
        found = {m.name.split("/", 1)[-1] for m in tar.getmembers()}
        missing = [n for n in NEEDED if n not in found]
        if missing:
            raise SystemExit(f"{version} has no {', '.join(missing)}, so it can't be installed from an archive")
    directory.mkdir(parents=True, exist_ok=True)
    out.write_bytes(gzip.compress(r.stdout, 9, mtime=0))
    return out


def pinned(text: str) -> tuple:
    found = PINS.search(text)
    if not found:
        raise SystemExit("install.sh has no pins")
    return found.group(2), found.group(4)


def pin(version: str, archive: Path, script: Path = INSTALL) -> str:
    if archive.name != name(version):
        raise SystemExit(f"{archive.name} isn't {name(version)}")
    sha = hashlib.sha256(archive.read_bytes()).hexdigest()
    text = script.read_text()
    pinned(text)
    script.write_text(PINS.sub(lambda m: f"{m.group(1)}{version}\n{m.group(3)}{sha}", text))
    return sha


def check() -> None:
    version, sha = pinned(INSTALL.read_text())
    if not sha:
        raise SystemExit(f"install.sh has no SHA-256 for {version} yet")
    url = f"https://github.com/Cam396/ProjectMalum/releases/download/{version}/{name(version)}"
    with urllib.request.urlopen(url, timeout=60) as r:
        got = hashlib.sha256(r.read()).hexdigest()
    if got != sha:
        raise SystemExit(f"{url}\n  is       {got}\n  expected {sha}")
    print(f"{url} is the pinned file, SHA-256 {sha}")


def main(argv: list) -> None:
    if argv[:1] == ["make"] and len(argv) in (3, 4):
        out = make(argv[1], Path(argv[2]), *argv[3:])
        print(f"{out}  {out.stat().st_size} bytes  SHA-256 {hashlib.sha256(out.read_bytes()).hexdigest()}")
    elif argv[:1] == ["pin"] and len(argv) == 3:
        print(f"install.sh now installs {argv[1]}, SHA-256 {pin(argv[1], Path(argv[2]))}. Commit it to main.")
    elif argv == ["check"]:
        check()
    else:
        raise SystemExit(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
