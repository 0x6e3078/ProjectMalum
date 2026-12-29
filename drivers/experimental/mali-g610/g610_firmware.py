# SPDX-License-Identifier: MIT
"""Fetch the arch10.8 CSF image and its license (LICENCE.mali_csffw) from linux-firmware."""
import argparse
import hashlib
import tempfile
import urllib.request
from pathlib import Path

# A fixed commit, so that an update of the firmware there doesn't break the checksums.
URL = "https://gitlab.com/kernel-firmware/linux-firmware/-/raw/930ef9046e3848df688d98b7d5e68154b031dc66/"
SHA256 = "a27847ea11f8efb3136340c3ba8aab413ae25145eeb4a7f64ff5edd829a2405b"
SIZE = 0x45000
LICENSE = "LICENCE.mali_csffw"
LICENSE_SHA256 = "ebedc86d1767186a66dcb59ce8dcb97c5fd9ac10de2adaacad226714e4712f6d"
LICENSE_SIZE = 9690


def verify(blob: bytes) -> None:
    if len(blob) != SIZE or hashlib.sha256(blob).hexdigest() != SHA256:
        raise ValueError("unexpected arch10.8 mali_csffw.bin size or SHA-256")


def fetch(path: str, size: int) -> bytes:
    with urllib.request.urlopen(URL + path, timeout=30) as response:
        return response.read(size + 1)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=Path("build/downloads/mali_csffw.bin"))
    dest = parser.parse_args().out
    blob = fetch("arm/mali/arch10.8/mali_csffw.bin", SIZE)
    verify(blob)
    text = fetch(LICENSE, LICENSE_SIZE)
    if hashlib.sha256(text).hexdigest() != LICENSE_SHA256:
        raise ValueError(f"unexpected {LICENSE} SHA-256")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        # The license first: the firmware must never be there without it.
        for name, content in ((LICENSE, text), (dest.name, blob)):
            path = Path(tmp) / name
            path.write_bytes(content)
            path.replace(dest.parent / name)
    print(f"{SHA256}  {dest}\nIts license, to be passed on with it: {dest.parent / LICENSE}")


if __name__ == "__main__":
    main()
