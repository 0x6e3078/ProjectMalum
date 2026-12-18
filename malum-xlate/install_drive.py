#!/usr/bin/env python3
"""Pick a removable drive and write a Malum disk image to it, then read it back.

The selection rules and the privilege handling follow Pectin's drive writer (Drive.swift and
apfs.py, github.com/Cosmo/pectin, 093ac1c) by Cosmo; used with permission.

Only whole, physical, writable disks with 512-byte sectors and at least 32 GB are offered, and
never the disk behind the running macOS or behind a protected path (the cache and the IPSW). A
Mac's built-in SD reader is allowed. The write runs under sudo: it opens the raw disk, then drops
back to the invoking user before reading any input.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import plistlib
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

import apfs_xart
import gpt

DISKUTIL = "/usr/sbin/diskutil"
MIN_BYTES = 32_000_000_000
SECTOR = 512
MIB = 1 << 20
CHUNK = 4 * MIB
GAP = MIB  # holes shorter than this are written as zeros instead of seeking past them
HEAD = 34 * SECTOR  # protective MBR, primary GPT header and entries
TAIL = 33 * SECTOR  # backup GPT entries and header
APFS_TYPES = {"7C3457EF-0000-11AA-AA11-00306543ECAC", "69646961-6700-11AA-AA11-00306543ECAC"}
EFI_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
TEST_IMAGES_ENV = "MALUM_INSTALL_TEST_DISK_IMAGES"


class DriveError(Exception):
    pass


def diskutil(*args: str) -> dict:
    r = subprocess.run([DISKUTIL, *args], capture_output=True)
    if r.returncode:
        raise DriveError(f"diskutil {' '.join(args)} failed: {r.stdout.decode(errors='replace').strip()}")
    return plistlib.loads(r.stdout)


@dataclass(frozen=True)
class Drive:
    name: str
    size: int
    model: str
    bus: str
    volumes: tuple
    fingerprint: str

    @property
    def label(self) -> str:
        return f"{self.name}  {self.model}  {self.bus}  {self.size / 1e9:.1f} GB"


def eligible(info: dict, name: str, protected: set, images_only: bool = False) -> str | None:
    """None if the disk may be erased, else the reason it may not."""
    if not re.fullmatch(r"disk[0-9]+", name) or info.get("DeviceIdentifier") != name or not info.get("WholeDisk"):
        return "not a whole disk"
    if name in protected:
        return "holds the running macOS or a source file"
    if images_only:
        # Test mode: only attached disk images qualify, never hardware.
        if info.get("BusProtocol") != "Disk Image":
            return "not a disk image (test mode)"
    else:
        if info.get("VirtualOrPhysical") != "Physical" or info.get("BusProtocol") == "Disk Image":
            return "not a physical disk"
        card = (info.get("Internal") is True and info.get("BusProtocol") == "Secure Digital" and
                info.get("RemovableMedia") is True and info.get("Ejectable") is True and
                info.get("OSInternalMedia") is False)
        if info.get("Internal") is not False and not card:
            return "internal disk"
    if info.get("WritableMedia") is not True:
        return "read-only"
    if info.get("DeviceBlockSize") != SECTOR:
        return f"{info.get('DeviceBlockSize')}-byte sectors (512 needed)"
    if int(info.get("TotalSize", 0)) < MIN_BYTES:
        return "smaller than 32 GB"
    return None


def backing(volume: dict) -> set:
    """Whole disks behind a mounted volume, including the physical stores of an APFS container."""
    stores = volume.get("APFSPhysicalStores") or []
    if stores:
        found = set()
        for store in stores:
            part = store.get("APFSPhysicalStore", "")
            if not re.fullmatch(r"disk[0-9]+s[0-9]+", part):
                raise DriveError("cannot identify an APFS physical store")
            found.add(part[:part.rindex("s")])
        return found
    parent = volume.get("ParentWholeDisk")
    if not parent:
        raise DriveError("cannot identify the disk behind a source path; keep sources on a local disk")
    return {parent}


def fingerprint(info: dict) -> str:
    keys = ("DeviceIdentifier", "TotalSize", "MediaName", "BusProtocol", "DeviceTreePath", "IORegistryEntryName",
            "DeviceBlockSize", "Internal", "RemovableMedia")
    return hashlib.sha256(json.dumps([info.get(k) for k in keys], default=str).encode()).hexdigest()[:16]


def volume_device(path: Path) -> str:
    """The device node of the volume holding path, e.g. /dev/disk3s5 (diskutil needs a mount point)."""
    out = subprocess.run(["/bin/df", "-P", str(path)], capture_output=True, text=True)
    lines = out.stdout.splitlines()
    device = lines[1].split()[0] if out.returncode == 0 and len(lines) > 1 else ""
    if not device.startswith("/dev/disk"):
        raise DriveError(f"{path} is not on a local disk. Keep the cache and the IPSW on a local disk")
    return device


def protected_disks(paths: list, run=diskutil) -> set:
    found = backing(run("info", "-plist", "/"))
    for path in paths:
        path = Path(path)
        while not path.exists():
            path = path.parent
        found |= backing(run("info", "-plist", volume_device(path.resolve())))
    return found


def list_drives(protect: list, run=diskutil) -> tuple:
    """(eligible drives, [(name, reason)] for the rest)."""
    images_only = os.environ.get(TEST_IMAGES_ENV) == "1"
    protected = protected_disks(protect, run)
    drives, refused = [], []
    for item in run("list", "-plist")["AllDisksAndPartitions"]:
        name = item.get("DeviceIdentifier", "")
        if not re.fullmatch(r"disk[0-9]+", name) or "APFSPhysicalStores" in item:
            continue  # synthesized APFS container disks are not drives
        info = run("info", "-plist", name)
        why = eligible(info, name, protected, images_only)
        if why:
            refused.append((name, why))
            continue
        names = [str(p.get("VolumeName") or p.get("Content") or p.get("DeviceIdentifier"))
                 for p in item.get("Partitions", [])]
        model = re.sub(r"[\x00-\x1f\x7f]", " ", str(info.get("MediaName", "unknown"))).strip()
        drives.append(Drive(name, int(info["TotalSize"]), model, str(info.get("BusProtocol", "?")),
                            tuple(names), fingerprint(info)))
    return drives, refused


def find(name: str, size: int, print_id: str, protect: list, run=diskutil) -> Drive:
    drives, refused = list_drives(protect, run)
    for d in drives:
        if d.name == name:
            if (d.size, d.fingerprint) != (size, print_id):
                raise DriveError(f"{name} is now a different disk. Nothing was written. Start over")
            return d
    why = dict(refused).get(name, "not connected")
    raise DriveError(f"{name} can't be used: {why}. Nothing was written")


# ---- write plan ------------------------------------------------------------------------------

def data_extents(image: Path) -> list:
    """Allocated (offset, end) ranges of a sparse file."""
    found = []
    with image.open("rb") as f:
        fd, size, pos = f.fileno(), os.fstat(f.fileno()).st_size, 0
        while pos < size:
            try:
                start = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break  # ENXIO: no data after pos
            end = os.lseek(fd, start, os.SEEK_HOLE)
            found.append((start, end))
            pos = end
    return found


def merge(ranges: list, size: int, gap: int = GAP) -> list:
    """Sort, align to sectors, clip to size and join ranges closer than gap."""
    out = []
    for start, end in sorted(ranges):
        start, end = start // SECTOR * SECTOR, min(-(-end // SECTOR) * SECTOR, size)
        if end <= start:
            continue
        if out and start - out[-1][1] < gap:
            out[-1] = (out[-1][0], max(out[-1][1], end))
        else:
            out.append((start, end))
    return out


def plan(image: Path) -> list:
    """Byte ranges to copy: allocated data plus regions that must not keep old drive contents."""
    size = image.stat().st_size
    if size % SECTOR:
        raise DriveError(f"{image} is not a whole number of sectors")
    with image.open("rb") as f:
        parts = gpt.partitions(f)
        forced = [(0, HEAD), (size - TAIL, size)]
        for p in parts:
            start, end = p["first_lba"] * SECTOR, (p["last_lba"] + 1) * SECTOR
            if p["type"] == EFI_TYPE:
                forced.append((start, end))
            elif p["type"] in APFS_TYPES:
                f.seek(start)
                head = f.read(apfs_xart.BLOCK)
                areas = apfs_xart.checkpoint_ranges(head) if head[32:36] == b"NXSB" else []
                if not areas:
                    areas = [(0, min(64 * MIB, end - start))]  # unknown layout: cover the usual area
                forced.append((start, start + MIB))
                forced += [(start + off, start + off + length) for off, length in areas]
    return merge(data_extents(image) + forced, size)


# ---- transfer --------------------------------------------------------------------------------

def _copy(src_fd: int, dst_fd: int, ranges: list, label: str, verify: bool) -> None:
    total = sum(end - start for start, end in ranges)
    done, last = 0, -1
    for start, end in ranges:
        pos = start
        while pos < end:
            count = min(CHUNK, end - pos)
            data = os.pread(src_fd, count, pos)
            if len(data) != count:
                raise DriveError(f"short read from the image at {pos}")
            if verify:
                if os.pread(dst_fd, count, pos) != data:
                    raise DriveError(f"read-back mismatch at byte {pos}. The drive is not usable; write it again")
            elif os.pwrite(dst_fd, data, pos) != count:
                raise DriveError(f"short write at byte {pos}")
            pos += count
            done += count
            pct = 100 * done // total
            if pct != last and (sys.stdout.isatty() or pct % 10 == 0):
                print(f"\r{label}: {pct:3d}%  {done / 1e9:.2f}/{total / 1e9:.2f} GB", end="", flush=True)
                last = pct
    print(flush=True)


def transfer(image: Path, dst_fd: int, ranges: list, verify: bool = True) -> int:
    """Write ranges of image to dst_fd, primary GPT last, then read them back; returns bytes written."""
    size = image.stat().st_size
    if not ranges or ranges[0][0] != 0 or ranges[0][1] < HEAD or ranges[-1][1] != size:
        raise DriveError("the plan must cover both partition tables")
    with image.open("rb") as src:
        # Clear both partition tables first so an interrupted write leaves no valid-looking disk.
        os.pwrite(dst_fd, bytes(HEAD), 0)
        os.pwrite(dst_fd, bytes(TAIL), size - TAIL)
        first = ranges[0]
        body = [(HEAD, first[1])] if first[1] > HEAD else []
        _copy(src.fileno(), dst_fd, body + ranges[1:], "Writing", False)
        _copy(src.fileno(), dst_fd, [(0, HEAD)], "Writing the partition table", False)
        os.fsync(dst_fd)
        try:
            import fcntl
            fcntl.fcntl(dst_fd, getattr(fcntl, "F_FULLFSYNC", 51))
        except OSError:
            pass
        if verify:
            _copy(src.fileno(), dst_fd, ranges, "Verifying", True)
    return sum(end - start for start, end in ranges)


def write_main(argv: list) -> int:
    ap = argparse.ArgumentParser(prog="install_drive.py write")
    ap.add_argument("--disk", required=True)
    ap.add_argument("--size", type=int, required=True)
    ap.add_argument("--fingerprint", required=True)
    ap.add_argument("--image", type=Path, required=True)
    ap.add_argument("--protect", type=Path, action="append", default=[])
    ap.add_argument("--skip-verify", action="store_true")
    ap.add_argument("--result", type=Path, required=True)
    ap.add_argument("--test-disk-images", action="store_true",
                    help="accept only attached disk images (sudo drops the environment variable)")
    args = ap.parse_args(argv)
    if args.test_disk_images:
        os.environ[TEST_IMAGES_ENV] = "1"
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if os.geteuid() != 0 or not uid or not gid or int(uid) == 0:
        raise DriveError("run through sudo from your own account")
    if args.image.stat().st_size != args.size:
        raise DriveError(f"{args.image} is {args.image.stat().st_size} bytes; the disk is {args.size}")
    protect = [args.image, *args.protect]
    drive = find(args.disk, args.size, args.fingerprint, protect)
    ranges = plan(args.image)
    r = subprocess.run([DISKUTIL, "unmountDisk", drive.name], capture_output=True, text=True)
    if r.returncode:
        raise DriveError(f"could not unmount {drive.name}: {r.stdout.strip()}{r.stderr.strip()}. "
                         "Quit apps using it and try again")
    find(args.disk, args.size, args.fingerprint, protect)
    fd = os.open(f"/dev/r{drive.name}", os.O_RDWR | os.O_EXCL)
    try:
        find(args.disk, args.size, args.fingerprint, protect)
        os.setgroups([])
        os.setgid(int(gid))
        os.setuid(int(uid))
        if os.geteuid() == 0:
            raise DriveError("could not drop root privileges")
        print(f"Writing {sum(e - s for s, e in ranges) / 1e9:.1f} GB to {drive.label}", flush=True)
        written = transfer(args.image, fd, ranges, verify=not args.skip_verify)
    finally:
        os.close(fd)
    args.result.write_text(json.dumps({"disk": drive.name, "model": drive.model, "size": drive.size,
                                       "bytes_written": written, "verified": not args.skip_verify}))
    r = subprocess.run([DISKUTIL, "eject", drive.name], capture_output=True, text=True)
    print(f"Ejected {drive.name}." if r.returncode == 0 else
          f"Could not eject {drive.name}; eject it in Finder before unplugging.")
    return 0


if __name__ == "__main__":
    if sys.argv[1:2] != ["write"]:
        sys.exit("usage: sudo install_drive.py write ... (malum_install.py runs this)")
    try:
        sys.exit(write_main(sys.argv[2:]))
    except (DriveError, OSError, ValueError) as error:
        sys.exit(f"install_drive: {error}")
