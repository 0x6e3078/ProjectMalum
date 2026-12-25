#!/usr/bin/env python3
"""Pick a removable drive and write a Malum disk image to it, then read it back.

The macOS selection rules and the privilege handling follow Pectin's drive writer (Drive.swift and
apfs.py, github.com/Cosmo/pectin, 093ac1c) by Cosmo; used with permission. The Linux rules (lsblk)
are Malum's own and apply the same idea.

Only whole disks with 512-byte sectors and at least 28 GiB (cards sold as 32 GB) are offered, and never
a disk that holds the running system or a protected path (the cache, the IPSW, the base image).
- macOS: physical and external, or a Mac's built-in SD reader.
- Linux: on a USB bus (sticks, card readers, NVMe enclosures) or an SD card in a built-in reader,
  and with nothing on it mounted or in use by LVM, RAID or disk encryption.
The write runs under sudo: it opens the raw disk, then drops back to the invoking user before
reading any input.
"""
from __future__ import annotations

import argparse
import contextlib
import errno
import hashlib
import json
import os
import plistlib
import re
import signal
import stat
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

import apfs_space
import apfs_xart
import gpt
import install_events as events

DISKUTIL = "/usr/sbin/diskutil"
SYSTEM_VOLUMES = Path("/System/Volumes")
# Cards sold as 32 GB hold less than 32,000,000,000 bytes: 31,914,983,424 is common, 30,908,350,464 exists.
# 28 GiB takes them all, and a base image made with --size 28g fits every drive that is accepted.
AUTOMOUNTS = ("/media/", "/run/media/")  # where a Linux desktop mounts drives that are plugged in
MIN_BYTES = 28 << 30
SECTOR = 512
MIB = 1 << 20
CHUNK = 4 * MIB
GAP = MIB  # holes shorter than this are written as zeros instead of seeking past them
HEAD = 34 * SECTOR  # protective MBR, primary GPT header and entries
TAIL = 33 * SECTOR  # backup GPT entries and header
APFS_TYPES = {"7C3457EF-0000-11AA-AA11-00306543ECAC", "69646961-6700-11AA-AA11-00306543ECAC"}
EFI_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
TEST_IMAGES_ENV = "MALUM_INSTALL_TEST_DISK_IMAGES"
PROTECTED = "holds the running system or a source file"


class DriveError(Exception):
    def __init__(self, message: str, code: int = events.WRITE) -> None:
        super().__init__(message)
        self.code = code


def refused(message: str) -> DriveError:
    return DriveError(message, events.REFUSED)


def diskutil(*args: str) -> dict:
    r = subprocess.run([DISKUTIL, *args], capture_output=True)
    if r.returncode:
        raise DriveError(f"diskutil {' '.join(args)} failed: {r.stdout.decode(errors='replace').strip()}",
                         events.PREFLIGHT)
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

    def as_dict(self) -> dict:
        return {"name": self.name, "device": device_path(self.name), "model": self.model, "bus": self.bus,
                "size": self.size, "partitions": list(self.volumes), "fingerprint": self.fingerprint}


def host() -> str:
    return "darwin" if sys.platform == "darwin" else "linux" if sys.platform.startswith("linux") else sys.platform


def normalize(name: str) -> str:
    """diskN, /dev/diskN, /dev/rdiskN, sdb or /dev/sdb -> the bare name."""
    name = name.strip()
    if name.startswith("/dev/"):
        name = name[5:]
    if host() == "darwin" and re.fullmatch(r"rdisk[0-9]+", name):
        name = name[1:]
    return name


def device_path(name: str) -> str:
    return f"/dev/r{name}" if host() == "darwin" else f"/dev/{name}"


# ---- macOS's question about removable volumes ------------------------------------------------

TERMINALS = {"com.apple.Terminal": "Terminal", "com.googlecode.iterm2": "iTerm", "com.mitchellh.ghostty": "Ghostty",
             "com.microsoft.VSCode": "Visual Studio Code"}
NOT_LET = "macOS didn't let "  # how the message of check_access starts; installer_ui looks for it
LIKELY = "Most likely its question about files on a removable volume was answered with \"Don't Allow\""


def asking_app(env=None) -> tuple:
    """(bundle ID, name) of the terminal app this runs in, which is the one macOS asks about. None: not known."""
    env = os.environ if env is None else env
    found = "" if "SSH_CONNECTION" in env or "SSH_TTY" in env else env.get("__CFBundleIdentifier", "")
    if len(found) > 155 or not re.fullmatch(r"[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+", found):
        return None, None
    return found, TERMINALS.get(found)


def question_note(env=None) -> str:
    return (f"If macOS asks whether {asking_app(env)[1] or 'your terminal app'} may access files on a removable volume, "
            "that's Malum looking at your drive: click Allow.")


def ask_again_command(env=None) -> str | None:
    """Makes macOS ask once more. It needs no password and changes only this answer of this app."""
    app = asking_app(env)[0]
    return f"tccutil reset SystemPolicyRemovableVolumes {app}" if app else None


def refusal(name: str) -> str | None:
    """The system's words if macOS keeps this app away from the drive. Even root can't open it then.

    Opened for reading and without sudo: that writes nothing and asks for no password. After "Don't Allow" it's EPERM.
    Otherwise it opens, or it's EACCES, which is only the ordinary protection that sudo gets past."""
    if host() != "darwin":
        return None
    try:
        os.close(os.open(device_path(name), os.O_RDONLY | os.O_NONBLOCK))
    except OSError as error:
        return error.strerror if error.errno == errno.EPERM else None
    return None


def check_access(name: str, code: int = events.PREFLIGHT) -> None:
    words = refusal(name)
    if words is None:
        return
    command = ask_again_command()
    raise events.InstallError(
        f"{NOT_LET}{asking_app()[1] or 'your terminal app'} open {name}. {LIKELY}. The system says: {words}", code,
        f"{command}   brings the question back. Then start the installer again and click Allow" if command else
        "turn on the app you're using in System Settings > Privacy & Security > Full Disk Access, start the installer "
        "again, and turn it off afterwards")


# ---- macOS (diskutil) ------------------------------------------------------------------------

def eligible(info: dict, name: str, protected: set, images_only: bool = False) -> str | None:
    """None if the disk may be erased, else the reason it may not."""
    if not re.fullmatch(r"disk[0-9]+", name) or info.get("DeviceIdentifier") != name or not info.get("WholeDisk"):
        return "not a whole disk"
    if name in protected:
        return PROTECTED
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
                raise DriveError("cannot identify an APFS physical store", events.PREFLIGHT)
            found.add(part[:part.rindex("s")])
        return found
    parent = volume.get("ParentWholeDisk")
    if not parent:
        raise DriveError("cannot identify the disk behind a source path; keep sources on a local disk",
                         events.PREFLIGHT)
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
        raise DriveError(f"{path} is not on a local disk. Keep the cache and the IPSW on a local disk",
                         events.PREFLIGHT)
    return device


def protected_disks(paths: list, run=diskutil) -> set:
    found = backing(run("info", "-plist", "/"))
    for path in paths:
        path = Path(path)
        while not path.exists():
            path = path.parent
        found |= backing(run("info", "-plist", volume_device(path.resolve())))
    # A Pi with two Malum drives can start from one and keep its keys on the other.
    for path in sorted(SYSTEM_VOLUMES.glob("*")):
        if path.is_mount():
            try:
                found |= backing(run("info", "-plist", str(path)))
            except DriveError:  # not a disk, e.g. an automounter
                pass
    return found


def list_drives(protect: list, run=diskutil) -> tuple:
    """macOS: (eligible drives, [(name, reason)] for the rest)."""
    images_only = os.environ.get(TEST_IMAGES_ENV) == "1"
    protected = protected_disks(protect, run)
    drives, refusals = [], []
    for item in run("list", "-plist")["AllDisksAndPartitions"]:
        name = item.get("DeviceIdentifier", "")
        if not re.fullmatch(r"disk[0-9]+", name) or "APFSPhysicalStores" in item:
            continue  # synthesized APFS container disks are not drives
        info = run("info", "-plist", name)
        why = eligible(info, name, protected, images_only)
        if why:
            refusals.append((name, why))
            continue
        names = [str(p.get("VolumeName") or p.get("Content") or p.get("DeviceIdentifier"))
                 for p in item.get("Partitions", [])]
        model = re.sub(r"[\x00-\x1f\x7f]", " ", str(info.get("MediaName", "unknown"))).strip()
        drives.append(Drive(name, int(info["TotalSize"]), model, str(info.get("BusProtocol", "?")),
                            tuple(names), fingerprint(info)))
    return drives, refusals


# ---- Linux (lsblk) ---------------------------------------------------------------------------

LSBLK = "lsblk"
LSBLK_COLUMNS = "NAME,KNAME,MAJ:MIN,TYPE,TRAN,RM,HOTPLUG,RO,SIZE,LOG-SEC,MODEL,SERIAL,WWN,FSTYPE,LABEL"


def lsblk() -> dict:
    """lsblk -J -b with the columns the rules need. Older util-linux has MOUNTPOINT only."""
    for mounts in ("MOUNTPOINTS", "MOUNTPOINT"):
        r = subprocess.run([LSBLK, "-J", "-b", "-o", f"{LSBLK_COLUMNS},{mounts}"], capture_output=True, text=True)
        if r.returncode == 0:
            return json.loads(r.stdout)
    raise DriveError(f"lsblk failed: {r.stderr.strip()}. Install util-linux", events.PREFLIGHT)


def sysfs(name: str, rel: str) -> str | None:
    try:
        return Path("/sys/block", name, rel).read_text().strip()
    except OSError:
        return None


def _flag(value) -> bool:
    return value in (True, 1, "1", "true")


def _num(value) -> int:
    try:
        return int(value)
    except (TypeError, ValueError):
        return 0


def _mounts(dev: dict) -> list:
    found = [m for m in (dev.get("mountpoints") or [dev.get("mountpoint")]) if m]
    for child in dev.get("children") or []:
        found += _mounts(child)
    return found


def release(name: str) -> None:
    """Unmount what a desktop mounted by itself when the drive was plugged in."""
    for place in _mounts(lsblk_device(name) or {}):
        if place.startswith(AUTOMOUNTS):
            r = subprocess.run(["umount", place], capture_output=True, text=True)
            if r.returncode:
                raise refused(f"{place} is in use ({r.stderr.strip()}). Close what uses it and try again")


def _holders(dev: dict) -> list:
    """Children that aren't plain partitions: LVM, dm-crypt, RAID members and the like."""
    found = []
    for child in dev.get("children") or []:
        if child.get("type") != "part":
            found.append(child.get("type") or "?")
        found += _holders(child)
    return found


def eligible_linux(dev: dict, protected: set, images_only: bool = False, read=None) -> str | None:
    """None if the lsblk device may be erased, else the reason it may not."""
    read = read or sysfs
    name, kind = str(dev.get("name") or ""), dev.get("type")
    if not re.fullmatch(r"[a-z][a-z0-9]*", name):
        return "not a whole disk"
    if images_only:
        if kind != "loop":
            return "not a loop device (test mode)"
        backing_file = (read(name, "loop/backing_file") or "").replace(" (deleted)", "")
        if not backing_file or not Path(backing_file).is_file():
            return "loop device without a backing file (test mode)"
    elif kind == "loop":
        return "loop device, not a drive"
    elif kind != "disk":
        return "not a whole disk"
    if name in protected:
        return PROTECTED
    mounts = [m for m in _mounts(dev) if not m.startswith(AUTOMOUNTS)]
    if mounts:
        return f"mounted at {', '.join(sorted(mounts)[:3])}; unmount it first"
    holders = _holders(dev)
    if holders:
        return f"in use ({', '.join(sorted(set(holders)))}); stop LVM, RAID or encryption on it first"
    if not images_only:
        tran = str(dev.get("tran") or "").lower()
        if tran == "usb":
            pass
        elif name.startswith("mmcblk") or tran == "mmc":
            card = read(name, "device/type")
            if card != "SD":
                return f"built-in {card or 'MMC'} storage, not an SD card"
        elif tran == "nvme" or name.startswith("nvme"):
            return "internal NVMe disk (an NVMe drive in a USB enclosure shows up as USB)"
        else:
            return f"not on a USB or SD bus ({tran or 'no transport'})"
    if _flag(dev.get("ro")):
        return "read-only"
    sector = _num(dev.get("log-sec"))
    if sector != SECTOR:
        return f"{sector}-byte sectors (512 needed)"
    size = _num(dev.get("size"))
    if size == 0:
        return "no medium"
    if size < MIN_BYTES:
        return "smaller than 32 GB"
    return None


def fingerprint_linux(dev: dict, read=None) -> str:
    read = read or sysfs
    keys = ("name", "maj:min", "size", "model", "serial", "wwn", "tran", "log-sec", "type")
    extra = read(dev.get("name", ""), "loop/backing_file") if dev.get("type") == "loop" else None
    return hashlib.sha256(json.dumps([dev.get(k) for k in keys] + [extra], default=str).encode()).hexdigest()[:16]


def disks_behind(path: Path, sys_root: Path = Path("/sys")) -> set:
    """Whole disks under the file system holding path (partitions and device-mapper resolved)."""
    st = os.stat(path)
    node = sys_root / "dev/block" / f"{os.major(st.st_dev)}:{os.minor(st.st_dev)}"
    if not node.exists():
        return set()  # btrfs, overlay, network: the mounted-disk rule still covers these
    found, todo = set(), [node.resolve()]
    while todo:
        real = todo.pop()
        slaves = sorted((real / "slaves").glob("*")) if (real / "slaves").is_dir() else []
        if (real / "partition").exists():
            found.add(real.parent.name)
        elif slaves:
            todo += [s.resolve() for s in slaves]
        else:
            found.add(real.name)
    return found


def list_drives_linux(protect: list, tree=None, read=None, behind=None) -> tuple:
    """Linux: (eligible drives, [(name, reason)] for the rest)."""
    read, behind = read or sysfs, behind or disks_behind
    images_only = os.environ.get(TEST_IMAGES_ENV) == "1"
    protected = set()
    for path in [Path("/"), *map(Path, protect)]:
        while not path.exists():
            path = path.parent
        protected |= behind(path)
    tree = tree if tree is not None else lsblk()
    drives, refusals = [], []
    for dev in tree.get("blockdevices", []):
        name = str(dev.get("name") or "")
        if dev.get("type") in ("rom",) or name.startswith(("zram", "ram")):
            continue  # not disks anyone would pick
        why = eligible_linux(dev, protected, images_only, read)
        if why:
            refusals.append((name, why))
            continue
        parts = [str(c.get("label") or c.get("fstype") or c.get("name")) for c in dev.get("children") or []]
        bus = "loop" if dev.get("type") == "loop" else \
            "SD" if name.startswith("mmcblk") else str(dev.get("tran") or "?").upper()
        model = re.sub(r"[\x00-\x1f\x7f]", " ", str(dev.get("model") or "unknown")).strip()
        drives.append(Drive(name, _num(dev.get("size")), model, bus, tuple(parts), fingerprint_linux(dev, read)))
    return drives, refusals


def lsblk_device(name: str, tree=None) -> dict | None:
    tree = tree if tree is not None else lsblk()
    return next((d for d in tree.get("blockdevices", []) if d.get("name") == name), None)


# ---- either ----------------------------------------------------------------------------------

def drives(protect: list) -> tuple:
    if host() == "darwin":
        return list_drives(protect)
    if host() == "linux":
        return list_drives_linux(protect)
    raise DriveError(f"listing drives isn't supported on {sys.platform}", events.PREFLIGHT)


def find(name: str, size: int, print_id: str, protect: list, run=None) -> Drive:
    found, refusals = (list_drives(protect, run) if run else drives(protect))
    for d in found:
        if d.name == name:
            if (d.size, d.fingerprint) != (size, print_id):
                raise refused(f"{name} is now a different disk. Nothing was written. Start over")
            return d
    why = dict(refusals).get(name, "not connected")
    raise refused(f"{name} can't be used: {why}. Nothing was written")


# ---- write plan ------------------------------------------------------------------------------

def data_extents(image: Path) -> list:
    """Allocated (offset, end) ranges of a sparse file."""
    found = []
    with image.open("rb") as f:
        fd, size, pos = f.fileno(), os.fstat(f.fileno()).st_size, 0
        while pos < size:
            try:
                start = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError as error:
                if error.errno != errno.ENXIO:  # ENXIO: no data after pos
                    raise
                break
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
    """Byte ranges to copy: the image's data, the blocks APFS uses (some are holes: they are all zeros) and other
    regions that must not keep old drive contents."""
    size = image.stat().st_size
    if size % SECTOR:
        raise DriveError(f"{image} is not a whole number of sectors")
    with image.open("rb") as f:
        parts = gpt.partitions(f)
        forced, used = [(0, HEAD), (size - TAIL, size)], []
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
                used += _apfs_used(f, start, end)
    data = data_extents(image) + forced
    extra = _total(merge(data + used, size, 0)) - _total(merge(data, size, 0))
    events.CURRENT.info("write", f"{extra / 1e6:.1f} MB that APFS uses are holes in the image; writing them too")
    return merge(data + used, size)


def _total(ranges: list) -> int:
    return sum(end - start for start, end in ranges)


def _apfs_used(f, start: int, end: int) -> list:
    """The ranges of the partition [start, end) that its APFS container uses; all of it if that can't be told."""
    def read(offset: int, length: int) -> bytes:
        f.seek(start + offset)
        return f.read(length)

    try:
        return [(start + a, start + b) for a, b in apfs_space.allocated(read, end - start)]
    except ValueError as error:
        events.CURRENT.warning("write", f"Can't read which blocks the APFS container at byte {start} uses ({error}). "
                                        "Writing the whole partition, holes as zeros")
        return [(start, end)]


# ---- transfer --------------------------------------------------------------------------------

def _copy(src_fd: int, dst_fd: int, ranges: list, label: str, verify: bool, step: str = "write") -> None:
    total = sum(end - start for start, end in ranges)
    done = 0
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
            events.CURRENT.progress(step, done, total, label)


def _flush(fd: int) -> None:
    os.fsync(fd)
    try:
        import fcntl
        fcntl.fcntl(fd, getattr(fcntl, "F_FULLFSYNC", 51))
    except OSError:
        pass
    if hasattr(os, "posix_fadvise"):
        try:  # Linux: drop the cached pages so the read-back comes from the drive
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        except OSError:
            pass


def _clear_tables(dst_fd: int, size: int) -> None:
    os.pwrite(dst_fd, bytes(HEAD), 0)
    os.pwrite(dst_fd, bytes(TAIL), size - TAIL)


def transfer(image: Path, dst_fd: int, ranges: list, verify: bool = True) -> int:
    """Write ranges of image to dst_fd, primary GPT last, then read them back; returns bytes written."""
    size = image.stat().st_size
    if not ranges or ranges[0][0] != 0 or ranges[0][1] < HEAD or ranges[-1][1] != size:
        raise DriveError("the plan must cover both partition tables")
    with image.open("rb") as src:
        # Clear both partition tables first so an interrupted write leaves no valid-looking disk.
        _clear_tables(dst_fd, size)
        first = ranges[0]
        body = [(HEAD, first[1])] if first[1] > HEAD else []
        _copy(src.fileno(), dst_fd, body + ranges[1:], "Writing", False, "write")
        try:
            _copy(src.fileno(), dst_fd, [(0, HEAD)], "Writing the partition table", False, "write.table")
            _flush(dst_fd)
            if verify:
                _copy(src.fileno(), dst_fd, ranges, "Verifying", True, "verify")
        except (DriveError, OSError):
            signal.signal(signal.SIGTERM, signal.SIG_IGN)  # _stop() must not interrupt this
            with contextlib.suppress(OSError):  # a drive that failed the check must not look usable
                _clear_tables(dst_fd, size)
                _flush(dst_fd)
            raise
    return sum(end - start for start, end in ranges)


def _check_node(name: str) -> None:
    """Linux: /dev/name must be the block device lsblk described."""
    dev = lsblk_device(name)
    st = os.stat(f"/dev/{name}")
    if dev is None or not stat.S_ISBLK(st.st_mode) or \
            f"{os.major(st.st_rdev)}:{os.minor(st.st_rdev)}" != dev.get("maj:min"):
        raise refused(f"/dev/{name} is not the device lsblk lists. Nothing was written")


def _stop(_number: int, _frame) -> None:
    """The installer is gone (install_helper.py). As an error, so that transfer() leaves no partition table."""
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    raise DriveError("malum-install has ended, so writing the drive stopped too", events.INTERRUPTED)


def invoking_user() -> tuple:
    """(uid, gid) of the person behind sudo."""
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if os.geteuid() != 0 or not uid or not gid or int(uid) == 0:
        raise DriveError("run through sudo from your own account", events.PREFLIGHT)
    return int(uid), int(gid)


def drop_privileges(uid: int, gid: int) -> None:
    os.setgroups([])
    os.setgid(gid)
    os.setuid(uid)
    if os.geteuid() == 0:
        raise DriveError("could not drop root privileges")


@contextlib.contextmanager
def opened(name: str, size: int, print_id: str, protect: list):
    """Linux: the drive's file descriptor, for linux_build.py. This process isn't root any more afterwards."""
    uid, gid = invoking_user()
    drive = find(name, size, print_id, protect)
    _check_node(drive.name)
    release(drive.name)
    fd = os.open(device_path(drive.name), os.O_RDWR | os.O_EXCL)  # refuses a disk that is mounted or claimed
    try:
        find(name, size, print_id, protect)
        drop_privileges(uid, gid)
        yield fd
    finally:
        os.close(fd)


def write_main(argv: list) -> int:
    signal.signal(signal.SIGTERM, _stop)
    ap = argparse.ArgumentParser(prog="install_drive.py write")
    ap.add_argument("--disk", required=True)
    ap.add_argument("--size", type=int, required=True)
    ap.add_argument("--fingerprint", required=True)
    ap.add_argument("--image", type=Path, required=True)
    ap.add_argument("--protect", type=Path, action="append", default=[])
    ap.add_argument("--skip-verify", action="store_true")
    ap.add_argument("--result", type=Path, required=True)
    ap.add_argument("--json", action="store_true", help="progress as JSON lines (malum_install.py --json)")
    ap.add_argument("--test-disk-images", action="store_true",
                    help="accept only attached disk images or file-backed loop devices "
                         "(sudo drops the environment variable)")
    args = ap.parse_args(argv)
    rep = events.set_reporter(events.Reporter(args.json))
    if args.test_disk_images:
        os.environ[TEST_IMAGES_ENV] = "1"
    uid, gid = invoking_user()
    if args.image.stat().st_size != args.size:
        raise DriveError(f"{args.image} is {args.image.stat().st_size} bytes; the disk is {args.size}", events.BUILD)
    protect = [args.image, *args.protect]
    drive = find(args.disk, args.size, args.fingerprint, protect)
    ranges = plan(args.image)
    if host() == "darwin":
        r = subprocess.run([DISKUTIL, "unmountDisk", drive.name], capture_output=True, text=True)
        if r.returncode:
            raise DriveError(f"could not unmount {drive.name}: {r.stdout.strip()}{r.stderr.strip()}. "
                             "Quit apps using it and try again", events.REFUSED)
    else:
        _check_node(drive.name)
        release(drive.name)
    find(args.disk, args.size, args.fingerprint, protect)
    # O_EXCL: Linux refuses a disk that is mounted or claimed. macOS lets a second writer in all the same; the locks
    # on the cache (install_media.Lock) are what keeps one away.
    fd = os.open(device_path(drive.name), os.O_RDWR | os.O_EXCL)
    try:
        find(args.disk, args.size, args.fingerprint, protect)
        drop_privileges(uid, gid)
        rep.info("write", f"Writing {sum(e - s for s, e in ranges) / 1e9:.1f} GB to {drive.label}")
        written = transfer(args.image, fd, ranges, verify=not args.skip_verify)
    finally:
        os.close(fd)
    result = {"disk": drive.name, "model": drive.model, "size": drive.size, "bytes_written": written,
              "verified": not args.skip_verify}
    args.result.write_text(json.dumps(result))
    if host() == "darwin":
        r = subprocess.run([DISKUTIL, "eject", drive.name], capture_output=True, text=True)
        rep.info("eject", f"Ejected {drive.name}." if r.returncode == 0 else
                 f"Could not eject {drive.name}; eject it in Finder before unplugging.")
    else:
        rep.info("eject", f"{drive.name} is written and synced. Unplug it; Linux still shows the old partitions "
                 "until it's plugged in again.")
    return 0


if __name__ == "__main__":
    if sys.argv[1:2] != ["write"]:
        sys.exit("usage: sudo install_drive.py write ... (malum_install.py runs this)")
    try:
        sys.exit(write_main(sys.argv[2:]))
    except DriveError as error:
        events.CURRENT.result(error.code, f"install_drive: {error}")
        sys.exit(error.code)
    except (OSError, ValueError) as error:
        events.CURRENT.result(events.WRITE, f"install_drive: {error}")
        sys.exit(events.WRITE)
