"""Shared fixtures for the installer tests: a small synthetic base image and lsblk trees.

The base image has the layout malum-install builds (EFI/BOOT, APFS, iSC at the end), with
container superblocks and a checksummed xART volume superblock, but no real file systems inside
APFS. It is enough for the GPT, BOOT, copy and role checks; real images are tested on the Air.
"""
from __future__ import annotations

import os
import struct
import sys
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import apfs_xart  # noqa: E402
import fat32  # noqa: E402
import gpt  # noqa: E402

MIB = 1 << 20
EFI_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
APFS_TYPE = "7C3457EF-0000-11AA-AA11-00306543ECAC"
ISC_TYPE = "69646961-6700-11AA-AA11-00306543ECAC"
BOOT_FILES = {"kernel_2712.img": b"K" * 70000, "config.txt": b"armstub=malum-24mhz.bin\n",
              "malum-24mhz.bin": b"A" * 5000, "bcm2712-rpi-5-b.dtb": b"D" * 3000}


def container(blocks: int) -> bytearray:
    nx = bytearray(4096)
    nx[32:36] = b"NXSB"
    struct.pack_into("<I", nx, 36, 4096)
    struct.pack_into("<IIQQ", nx, 0x68, 4, 8, 1, 5)  # checkpoint descriptor 1-4, data 5-12
    return nx


def volume_superblock(name: str, role: int, vol: uuid.UUID) -> bytes:
    block = bytearray(4096)
    block[32:36] = b"APSB"
    block[apfs_xart.UUID_OFFSET:apfs_xart.UUID_OFFSET + 16] = vol.bytes
    block[apfs_xart.NAME_OFFSET:apfs_xart.NAME_OFFSET + len(name) + 1] = name.encode() + b"\0"
    struct.pack_into("<H", block, apfs_xart.ROLE_OFFSET, role)
    block[:8] = apfs_xart.checksum(block)
    return bytes(block)


def make_base(path: Path, xart_role: int = apfs_xart.XART_ROLE, boot: dict | None = None) -> dict:
    """A 64 MiB base image: EFI 40 MiB at 1 MiB, APFS 16 MiB, iSC 4 MiB at the end."""
    size = 64 * MIB
    sectors = size // 512
    efi = (2048, 2048 + 40 * 2048 - 1)
    apfs = (efi[1] + 1, efi[1] + 16 * 2048)
    isc_first = (sectors - 34 + 1 - 4 * 2048) // 2048 * 2048
    isc = (isc_first, isc_first + 4 * 2048 - 1)
    parts = [{"type": EFI_TYPE, "guid": str(uuid.uuid4()).upper(), "first_lba": efi[0], "last_lba": efi[1],
              "name": "EFI System Partition"},
             {"type": APFS_TYPE, "guid": str(uuid.uuid4()).upper(), "first_lba": apfs[0], "last_lba": apfs[1],
              "name": "MalumTmp"},
             {"type": ISC_TYPE, "guid": str(uuid.uuid4()).upper(), "first_lba": isc[0], "last_lba": isc[1],
              "name": "iSC"}]
    payload = os.urandom(3 * MIB)
    with path.open("xb") as f:
        f.truncate(size)
        gpt.write_table(f, sectors, parts, uuid.uuid4())
        fat32.write(f, efi[0] * 512, (efi[1] - efi[0] + 1) * 512, dict(boot or BOOT_FILES), "BOOT", 0x1234)
        f.seek(apfs[0] * 512)
        f.write(container(4096))
        f.seek(apfs[0] * 512 + 5 * MIB)
        f.write(payload)
        f.seek(isc[0] * 512)
        f.write(container(1024))
        for i, (name, role) in enumerate((("iSCPreboot", 1), ("xART", xart_role), ("Hardware", 128))):
            f.seek(isc[0] * 512 + (20 + i) * 4096)
            f.write(volume_superblock(name, role, uuid.uuid4()))
    return {"size": size, "parts": parts, "payload": payload, "payload_at": apfs[0] * 512 + 5 * MIB}


def lsblk_dev(name: str, kind: str = "disk", tran: str | None = "usb", size: int = 64_000_000_000,
              children: list | None = None, mounts: list | None = None, **extra) -> dict:
    dev = {"name": name, "kname": name, "maj:min": extra.pop("majmin", "8:16"), "type": kind, "tran": tran,
           "rm": True, "hotplug": True, "ro": False, "size": size, "log-sec": 512, "model": "Test Stick",
           "serial": "S" + name, "wwn": None, "fstype": None, "label": None, "mountpoints": mounts or [None]}
    dev.update(extra)
    if children is not None:
        dev["children"] = children
    return dev


def part(name: str, mounts: list | None = None, kind: str = "part", children: list | None = None) -> dict:
    p = {"name": name, "type": kind, "mountpoints": mounts or [None], "fstype": "vfat", "label": "OLD"}
    if children is not None:
        p["children"] = children
    return p


# Real lsblk -J -b output shape from WSL2 (Hyper-V virtual disks, no transport), trimmed.
WSL_TREE = {"blockdevices": [
    lsblk_dev("sda", tran=None, size=758038528, ro=True, model="Virtual Disk", rm=False, hotplug=False),
    lsblk_dev("sdc", tran=None, size=8589938688, mounts=["[SWAP]"], model="Virtual Disk", rm=False, hotplug=False),
    lsblk_dev("sdd", tran=None, size=2000398934016, model="ST2000DX002-2DV1", rm=False, hotplug=False,
              children=[part("sdd1", ["/mnt/build"])]),
]}


def mixed_tree() -> dict:
    """One of each case the Linux rules decide on."""
    return {"blockdevices": [
        lsblk_dev("nvme0n1", tran="nvme", size=1_000_204_886_016, model="Samsung 990", rm=False, hotplug=False,
                  children=[part("nvme0n1p1", ["/boot"]), part("nvme0n1p2", ["/"])]),
        lsblk_dev("nvme1n1", tran="nvme", size=2_000_398_934_016, rm=False, hotplug=False),
        lsblk_dev("sda", tran="sata", size=4_000_787_030_016, rm=False, hotplug=False),
        lsblk_dev("sdb", majmin="8:16", size=64_000_000_000, children=[part("sdb1")]),
        lsblk_dev("sdc", majmin="8:32", size=128_000_000_000, model="NVMe enclosure", rm=False,
                  children=[part("sdc1", ["/media/cam/STICK"])]),
        lsblk_dev("sdd", majmin="8:48", size=16_000_000_000),
        lsblk_dev("sde", majmin="8:64", size=256_000_000_000, children=[part("sde1", kind="part", children=[
            part("luks-1", kind="crypt")])]),
        lsblk_dev("sdf", majmin="8:80", size=0),
        lsblk_dev("sdg", majmin="8:96", size=64_000_000_000, ro=True),
        lsblk_dev("sdh", majmin="8:112", size=64_000_000_000, **{"log-sec": 4096}),
        lsblk_dev("mmcblk0", tran=None, majmin="179:0", size=64_000_000_000, model=None),
        lsblk_dev("mmcblk1", tran=None, majmin="179:32", size=32_010_928_128, model=None),
        lsblk_dev("loop0", kind="loop", tran=None, majmin="7:0", size=40_000_000_000),
        lsblk_dev("sr0", kind="rom", tran="sata", size=1_073_741_312),
    ]}


def fake_sysfs(backing: str | None = None):
    values = {("mmcblk0", "device/type"): "SD", ("mmcblk1", "device/type"): "MMC",
              ("loop0", "loop/backing_file"): backing}
    return lambda name, rel: values.get((name, rel))
