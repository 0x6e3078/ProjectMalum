#!/usr/bin/env python3
"""Put a Metal plug-in build on an installed Malum drive that is attached to a Mac.

    sudo boards/raspberry-pi-5/installer/update_metal_bundle.py /dev/diskN MalumV3DMetal.bundle

The bundle goes to the drive's System volume, the one place every process can load it from, Safari's GPU
process included (see METAL_BUNDLE_DIR in build_nvme_image.py). The running Malum system can't write that volume.
A copy in /Library/GPUBundles on the Data volume would hide it and is removed, but only once the new one is in
place. The kernel image on the drive must trust both CDHashes, which are printed.
"""
from __future__ import annotations

import argparse
import os
import plistlib
import shutil
import sys
from pathlib import Path

import build_nvme_image as bni

BUNDLE_NAME = "MalumV3DMetal.bundle"


def replace_bundle(bundle: Path, system: Path, data: Path) -> None:
    """Swap the System copy, then drop the one on Data. Interrupted at any point, a rerun finishes the job."""
    dest = system / bni.METAL_BUNDLE_DIR / BUNDLE_NAME
    new, old = dest.with_name(BUNDLE_NAME + ".new"), dest.with_name(BUNDLE_NAME + ".old")
    if old.exists():  # an earlier run stopped here
        if dest.exists():
            shutil.rmtree(old)
        else:
            old.rename(dest)
    shutil.rmtree(new, ignore_errors=True)
    bni.run("ditto", str(bundle), str(new))
    bni.run("chown", "-R", "0:0", str(new))
    bni.run("chmod", "-R", "u+rwX,go+rX,go-w", str(new))
    bni.run("codesign", "--verify", "--strict", "--all-architectures", str(new))
    if dest.exists():
        dest.rename(old)
    new.rename(dest)
    bni.run("sync")
    shutil.rmtree(old, ignore_errors=True)
    override = data / bni.METAL_OVERRIDE_DIR / BUNDLE_NAME
    if override.is_symlink():
        override.unlink()
    elif override.exists():
        shutil.rmtree(override)
    bni.install_types_bundle(data)


def malum_volumes(disk: str) -> tuple[str, str]:
    """The System and Data volumes of the one APFS container on disk, never those this Mac is running from."""
    container = bni.container_for_store(bni.apfs_partition(disk))
    devices = {v["DeviceIdentifier"] for v in container["Volumes"]}
    running = bni.plist("diskutil", "info", "-plist", "/")
    if running.get("APFSContainerReference") == container["ContainerReference"] or \
            running["DeviceIdentifier"] in devices:
        sys.exit(f"{disk} holds the system this Mac is running from")
    system, data = bni.volume_with_role(container, "System"), bni.volume_with_role(container, "Data")
    if not system or not data:
        sys.exit(f"{disk} has no System and Data volume")
    return system, data


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("disk", help="whole disk of the Malum drive, for example /dev/disk4 (see diskutil list)")
    ap.add_argument("bundle", type=Path, help="signed " + BUNDLE_NAME)
    args = ap.parse_args()
    if os.geteuid() != 0:
        sys.exit("run it with sudo")
    if not (args.bundle / "Contents/MacOS/MalumV3DMetal").is_file():
        sys.exit(f"{args.bundle} is not a {BUNDLE_NAME}")
    bni.run("codesign", "--verify", "--strict", "--all-architectures", str(args.bundle))
    system, data = malum_volumes(args.disk)
    try:
        system_mnt, data_mnt = bni.mount(system), bni.mount(data)
        # only a drive that already has a plug-in: anything else is probably the wrong disk
        if not any((root / BUNDLE_NAME).exists() for root in
                   (system_mnt / bni.METAL_BUNDLE_DIR, data_mnt / bni.METAL_OVERRIDE_DIR)):
            sys.exit(f"no {BUNDLE_NAME} on {args.disk}: is this the Malum drive?")
        version = plistlib.loads((system_mnt / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
        print(f"macOS {version['ProductVersion']} ({version['ProductBuildVersion']}) on {args.disk}")
        bni.run("mount", "-uw", str(system_mnt))
        replace_bundle(args.bundle, system_mnt, data_mnt)
    finally:
        bni.run("diskutil", "unmountDisk", args.disk)
    for arch in ("arm64", "arm64e"):
        out = bni.subprocess.run(["codesign", "-dvvv", "--arch", arch, str(args.bundle)], capture_output=True,
                                 text=True).stderr
        print(f"{arch} CDHash {next((x[7:] for x in out.splitlines() if x.startswith('CDHash=')), 'none')}")
    print("Installed. The kernel image must trust both CDHashes, or the desktop won't start.")


if __name__ == "__main__":
    main()
