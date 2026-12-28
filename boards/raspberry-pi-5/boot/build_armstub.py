#!/usr/bin/env python3
"""Build a Pi 5 EL3 armstub from a pinned Trusted Firmware-A source archive."""
from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parent
PROJECT = SOURCE.parents[2]
PLATFORM = SOURCE / "rpi5"
WORK = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
REVISION = "87cc230066271910096e025cf07376dba6c361d8"
SHA256 = "70d19ea79f677ea87b432b8954a3bbff8316776da927487eacde5e559e009008"
STUB = "malum-24mhz.bin"
NOTICES = "malum-24mhz-notices.txt"
# rpi5/malum-24mhz.bin is what build() makes from the archive above, for machines without an aarch64-linux-gnu
# toolchain (a Mac). PREBUILT_FROM covers the files of ours that go into it; build it again when they change.
PREBUILT = PLATFORM / STUB
PREBUILT_SHA256 = "340592b0b53fdef8396d2f3708ed377b0362b25d48309d210d381880ed9aefa8"
PREBUILT_FROM = "08df3d963d24c649a4b2c08e0fd1e72e7f430db32f572502508ee9b07c5a29dd"


def validate_stub(data: bytes) -> None:
    # TF-A armstub8_header.S jumps over the firmware handoff page to BL31.
    if not 0x1000 < len(data) <= 0x80000 or data[:4] != struct.pack("<I", 0x14000400):
        raise ValueError("Invalid Pi 5 armstub size or entry branch")
    if data[0xf0:0x100] != struct.pack("<4I", 0x5afe570b, 0, 0, 0):
        raise ValueError("Invalid Pi 5 armstub handoff header")


def notices() -> bytes:
    files = (PROJECT / "LICENSE", PROJECT / "licenses/pectin.txt", PLATFORM / "tf-a.txt",
             PLATFORM / "tf-a-runtime.txt", PROJECT / "licenses/llvm.txt")
    return b"\n\n".join(path.read_bytes() for path in files)


def sources_digest() -> str:
    parts = [REVISION.encode(), (PLATFORM / "syscnt.patch").read_bytes(), (PLATFORM / "rpi5_setup.c").read_bytes()]
    return hashlib.sha256(b"\0".join(parts)).hexdigest()


def write_prebuilt(output: Path) -> None:
    """Put the armstub that comes with the checkout and its notices into output."""
    data = PREBUILT.read_bytes()
    if hashlib.sha256(data).hexdigest() != PREBUILT_SHA256 or sources_digest() != PREBUILT_FROM:
        raise SystemExit(f"{PREBUILT} doesn't match its sources; build it again with build_armstub.py")
    output.mkdir(parents=True, exist_ok=True)
    (output / STUB).write_bytes(data)
    (output / NOTICES).write_bytes(notices())


def verify_boot_files(directory: Path, work: Path, stub: Path | None = None) -> None:
    """Require the staged armstub and its notices before replacing a TFTP kernel.

    stub is the armstub that was staged; the default is work/STUB.
    """
    config = (directory / "config.txt").read_text().splitlines()
    settings = [line.strip() for line in config if line.strip().startswith("armstub=")]
    if settings != [f"armstub={STUB}"]:
        raise ValueError(f"Expected a single armstub={STUB} in {directory / 'config.txt'}")
    firmware = (stub or work / STUB).read_bytes()
    validate_stub(firmware)
    if (directory / STUB).read_bytes() != firmware:
        raise ValueError(f"Expected the matching {STUB} at {directory}")
    if (directory / NOTICES).read_bytes() != notices():
        raise ValueError(f"Expected current {NOTICES} at {directory}")


def build(archive: Path, output: Path) -> None:
    with archive.open("rb") as stream:
        data = stream.read(16 * 1024 * 1024 + 1)
    if len(data) > 16 * 1024 * 1024 or hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError(f"Expected TF-A v2.16.0 codeload archive at {REVISION}")

    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as temp:
        stage = Path(temp).resolve()
        subprocess.run(["tar", "-xzf", "-", "-C", stage], input=data, check=True)
        tree = stage / f"arm-trusted-firmware-{REVISION}"
        subprocess.run(["patch", "-p1", "--fuzz=0", "--batch", "-i", PLATFORM / "syscnt.patch"],
                       cwd=tree, check=True)
        shutil.copyfile(PLATFORM / "rpi5_setup.c", tree / "plat/rpi/rpi5/rpi5_setup.c")
        subprocess.run(["make", "-j4", "PLAT=rpi5", "CROSS_COMPILE=aarch64-linux-gnu-",
                        "AR=aarch64-linux-gnu-ar", "OC=aarch64-linux-gnu-objcopy",
                        "OD=aarch64-linux-gnu-objdump", "BUILD_STRING=malum-24mhz",
                        'BUILD_MESSAGE_TIMESTAMP="TF-A v2.16.0"', "bl31"], cwd=tree, check=True)
        stub = tree / "build/rpi5/release/bl31.bin"
        validate_stub(stub.read_bytes())
        (stage / NOTICES).write_bytes(notices())
        (stage / NOTICES).replace(output / NOTICES)
        stub.replace(output / STUB)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path, help="TF-A v2.16.0 codeload tar.gz")
    parser.add_argument("--out-dir", type=Path, default=WORK)
    args = parser.parse_args()
    build(args.archive, args.out_dir)
    print(f"Built {args.out_dir / STUB} and {args.out_dir / NOTICES}")
