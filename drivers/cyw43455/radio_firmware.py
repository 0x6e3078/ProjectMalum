#!/usr/bin/env python3
"""Wi-Fi and Bluetooth firmware for the Pi 5's CYW43455, and the slot in kernel_2712.img that carries it.

The firmware belongs to its vendor and is never part of this repository. malum_pack.py reserves an empty slot in
every image; malum-install fetches the files Raspberry Pi OS ships, checks their SHA-256 and writes them into the
slot of the user's own copy (or malum_pack.py does, from files the user names). Stage-1 copies the slot to boot
RAM, and the kext reads the two descriptors in /chosen. An empty slot has all-zero descriptors, which the kext
treats as "no firmware": the radio stays off and the boot goes on.

The file names, sources and pins are those of Pectin's tools/prepare/sources.py (github.com/Cosmo/pectin,
3c57ff2) by Cosmo; load_wifi_firmware is ported from the same project (60541f9); used with permission.
"""
from __future__ import annotations

import hashlib
import struct
import zlib
from pathlib import Path

WIFI_FW_PA = 0x42E00000  # CYW43455 Wi-Fi firmware in boot RAM (radio_boot_data.hpp has the same addresses)
BT_HCD_PA = 0x42EF0000  # BCM4345C0.hcd, 64 KiB at most
RADIO_FW_LIMIT = 0x42F00000

WIFI_FW_NAMES = ("brcmfmac43455-sdio.bin", "brcmfmac43455-sdio.txt", "brcmfmac43455-sdio.clm_blob")
WIFI_FW_SHA256 = (
    "d608f866582519c0a28d86db43040f4f1b98dd1d153e72e9752586546b4a36c3",
    "ca709be81a78bdb6932936374f39943acbd7af07fae6151011127599a3ce9e3d",
    "9823842cae9fb9a5dd1e5fb31f595516ec7deee341354bef30bb3026eee29cc1",
)
BT_HCD_NAME = "BCM4345C0.hcd"
BT_HCD_SHA256 = "51c45e77ddad91a19e96dc8fb75295b2087c279940df2634b23baf71b6dea42c"

_WIFI_REPO = ("https://raw.githubusercontent.com/RPi-Distro/firmware-nonfree/"
              "ebc0604ca8fdb9be70de35de546a665c4b150788/debian/added-firmware/")
_BT_REPO = "https://raw.githubusercontent.com/RPi-Distro/bluez-firmware/6851250bf9d51ff50e3c5b2cf2111e2419d4335b/"
# name: (URL, SHA-256)
SOURCES = {
    WIFI_FW_NAMES[0]: (_WIFI_REPO + "cypress/cyfmac43455-sdio-standard.bin", WIFI_FW_SHA256[0]),
    WIFI_FW_NAMES[1]: (_WIFI_REPO + "brcm/brcmfmac43455-sdio.txt", WIFI_FW_SHA256[1]),
    WIFI_FW_NAMES[2]: (_WIFI_REPO + "cypress/cyfmac43455-sdio.clm_blob", WIFI_FW_SHA256[2]),
    BT_HCD_NAME: (_BT_REPO + "broadcom/BCM4345C0.hcd", BT_HCD_SHA256),
}

WIFI_DESC_BYTES = 32
HCD_DESC_BYTES = 24
SLOT_BYTES = RADIO_FW_LIMIT - WIFI_FW_PA
HCD_SLOT_OFFSET = BT_HCD_PA - WIFI_FW_PA
# The 64 bytes before the slot: magic, then u64 slot offset, slot size, Wi-Fi and HCD descriptor offsets, all
# from the start of the unpacked image. The slot is the last thing in the image.
SLOT_MAGIC = b"MALUM-RADIO-SLOT"
HEADER_BYTES = 64


def align64(x: int) -> int:
    return (x + 63) & ~63


def load_wifi_firmware(directory: Path, require_pinned: bool = True) -> tuple[bytes, bytes]:
    """The (payload, /chosen descriptor) of a CYW43455 bin, txt and clm_blob set.

    With require_pinned, every file must match WIFI_FW_SHA256, so an image never carries a
    firmware set the driver was not tested with.
    """
    files: list[bytes] = []
    remaining = HCD_SLOT_OFFSET
    for name, pin in zip(WIFI_FW_NAMES, WIFI_FW_SHA256):
        path = directory / name
        with path.open("rb") as source:
            contents = source.read(remaining + 1)
        if not contents or len(contents) > remaining:
            raise ValueError(f"Empty or oversized Wi-Fi firmware file: {path}")
        digest = hashlib.sha256(contents).hexdigest()
        if require_pinned and digest != pin:
            raise ValueError(f"{path} is not the pinned Pi 5 Wi-Fi firmware (sha256 {digest}); "
                             "use the Raspberry Pi OS set")
        files.append(contents)
        remaining -= len(contents)
    payload = b"".join(files)
    checksum = zlib.crc32(payload) & 0xFFFFFFFF
    return payload, struct.pack("<QQIIII", WIFI_FW_PA, len(payload), *map(len, files), checksum)


def load_bluetooth_hcd(path: Path, require_pinned: bool = False) -> tuple[bytes, bytes]:
    """The (payload, /chosen descriptor) of a CYW43455 .hcd file.

    With require_pinned, it must match BT_HCD_SHA256.
    """
    payload = path.read_bytes()
    if require_pinned and (digest := hashlib.sha256(payload).hexdigest()) != BT_HCD_SHA256:
        raise ValueError(f"{path} is not the pinned Pi 5 Bluetooth firmware (sha256 {digest}); "
                         "use the Raspberry Pi OS file")
    max_bytes = RADIO_FW_LIMIT - BT_HCD_PA
    if not payload or align64(len(payload)) > max_bytes:
        raise ValueError(f"Bluetooth HCD {path} must be 1..{max_bytes} bytes (aligned); got {len(payload)} bytes")
    return payload, struct.pack("<QQII", BT_HCD_PA, len(payload), zlib.crc32(payload) & 0xFFFFFFFF, 0)


def slot_header(slot: int, wifi_desc: int, hcd_desc: int) -> bytes:
    return (SLOT_MAGIC + struct.pack("<QQQQ", slot, SLOT_BYTES, wifi_desc, hcd_desc)).ljust(HEADER_BYTES, b"\0")


def find_slot(image: bytes) -> tuple[int, int, int] | None:
    """(slot, Wi-Fi descriptor, HCD descriptor) offsets, or None for an image without a slot."""
    slot = len(image) - SLOT_BYTES
    header = slot - HEADER_BYTES
    if header < 0 or image[header:header + len(SLOT_MAGIC)] != SLOT_MAGIC:
        return None
    where, size, wifi_desc, hcd_desc = struct.unpack_from("<QQQQ", image, header + len(SLOT_MAGIC))
    if where != slot or size != SLOT_BYTES or wifi_desc + WIFI_DESC_BYTES > header or \
            hcd_desc + HCD_DESC_BYTES > header:
        raise ValueError("the image's radio firmware slot header is damaged")
    return slot, wifi_desc, hcd_desc


def filled(image: bytes) -> tuple[bool, bool]:
    """Whether the image already carries (Wi-Fi, Bluetooth) firmware."""
    found = find_slot(image)
    if not found:
        return False, False
    _, wifi_desc, hcd_desc = found
    return any(image[wifi_desc:wifi_desc + WIFI_DESC_BYTES]), any(image[hcd_desc:hcd_desc + HCD_DESC_BYTES])


def embed(image: bytes, wifi: tuple[bytes, bytes] | None, hcd: tuple[bytes, bytes] | None) -> bytes:
    """A copy of an unpacked image with these (payload, descriptor) pairs in its slot. None leaves that half as is."""
    found = find_slot(image)
    if not found:
        raise ValueError("this kernel image has no radio firmware slot; pack it again with this malum_pack.py")
    slot, wifi_desc, hcd_desc = found
    out = bytearray(image)
    for pair, start, room, desc in ((wifi, slot, HCD_SLOT_OFFSET, wifi_desc),
                                    (hcd, slot + HCD_SLOT_OFFSET, SLOT_BYTES - HCD_SLOT_OFFSET, hcd_desc)):
        if pair is None:
            continue
        payload, descriptor = pair
        if len(payload) > room:
            raise ValueError("the radio firmware doesn't fit its slot")
        out[start:start + room] = payload.ljust(room, b"\0")
        out[desc:desc + len(descriptor)] = descriptor
    return bytes(out)
