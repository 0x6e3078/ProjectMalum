#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the files for a physical Raspberry Pi 3's boot partition. Writes a folder; never touches a card.

The output contains Apple's kernel and ramdisk: keep it to yourself."""
from __future__ import annotations

import argparse
import hashlib
import tempfile
import shutil
import zlib
from pathlib import Path

import boot_vma2_pi3_qemu as base

TIMER_HZ = 19200000  # the crystal, as set by the firmware's armstub8
PAYLOAD = "malum.img"
# With gpu_mem=16, bootcode.bin loads the cut-down (_cd) firmware.
# raspberrypi/firmware 12eeaa12865869b07db760f4bbb7507ec6f1976c, boot/
FIRMWARE = {
    "bootcode.bin": "e8b59fe10a4daa3cd2b127479f40b9856cfe3677154e8f24ae2aa70e3bb7c8eb",
    "fixup_cd.dat": "283dbb7ef237dd7c3da5adf34264cfb1883905dc74f34cd19d405257658f5a61",
    "start_cd.elf": "bd0bfa1759339e5b89478d5aa3cecdcacf018ad72a2b6c2f0c32845c3ef936f8",
}
FIRMWARE_DIR = base.REPO_ROOT / "build/downloads/rpi-firmware"

CONFIG = f"""\
# Project Malum on a Raspberry Pi 3B (1 GB). Written by build_sd_pi3.py.
arm_64bit=1
kernel=kernel8.img
kernel_address=0x80000
# "initramfs" has no equals sign. The address is fixed by pi3_layout.h.
initramfs {PAYLOAD} {base.PHYS_BASE:#010x}
# macOS is told it has everything below 0x3E000000, so the GPU must stay in the last 16 MB.
gpu_mem=16
# No Linux device tree: it is not used, and could be placed on top of the kernel.
device_tree=
# Serial console: 115200 8N1 on GPIO 14 (TX, pin 8) and 15 (RX, pin 10).
enable_uart=1
init_uart_clock=48000000
# Nothing here asks the firmware for a higher clock later, so start at full speed.
force_turbo=1
"""

# The LCDWiki MPI5008 (5 inch, 800x480). Other HDMI screens usually scale this mode.
CONFIG_SCREEN = """\
# Custom 800x480 mode for the MPI5008 panel.
hdmi_force_hotplug=1
hdmi_group=2
hdmi_mode=87
hdmi_cvt=800 480 60 6 0 0 0
hdmi_drive=1
config_hdmi_boost=7
framebuffer_ignore_alpha=1
disable_overscan=1
"""

README_SCREEN = """\
Project Malum: Raspberry Pi 3 boot files, HDMI screen version
=============================================================
Contains Apple software. Do not share these files.

Needs: Raspberry Pi 3B, a microSD card of 1 GB or more, and an HDMI screen (made for the 5 inch
800x480 LCDWiki MPI5008). The MPI5008's GPIO socket carries only power and touch, so connect HDMI too.

1. Format the card as MS-DOS (FAT32) with a Master Boot Record. This erases it.
2. Copy every file in this folder to the top level of the card, then eject it.
3. Connect the screen, put the card in the Pi and power it.
4. Wait: the screen stays black until the firmware has read about 460 MB from the card.

White capitals are Malum's own checks. Smaller text after that is macOS, ending at "root#". Text on red
means Malum had to stop: take a photo of it. macOS has no driver here for a keyboard or for touch.
"""

README = """\
Project Malum: Raspberry Pi 3 boot files
========================================
Contains Apple software. Do not share these files.

Needs: Raspberry Pi 3B, a microSD card of 1 GB or more, and a 3.3 V USB serial adapter (never 5 V).

1. Format the card as MS-DOS (FAT32) with a Master Boot Record. This erases it.
2. Copy every file in this folder to the top level of the card, then eject it.
3. With the Pi unplugged: adapter GND to pin 6, adapter RX to pin 8, adapter TX to pin 10.
   Do not connect the adapter's power wire.
4. Open the serial port at 115200, for example: screen /dev/cu.usbserial-XXXX 115200
5. Power the Pi. Nothing appears until the firmware has read about 460 MB from the card.

The first lines come from Malum and say whether each part was loaded intact. There is no HDMI picture.
Changes made in the shell are lost at power-off: the system runs from RAM.
"""


def write_payload(out: Path, parts: list[tuple[str, int, Path]]) -> list[tuple[str, int, int, int]]:
    """Place each part at its physical address, relative to PHYS_BASE. Returns (name, address, length, crc32)."""
    manifest = []
    end = base.PHYS_BASE
    for name, pa, path in parts:
        size = path.stat().st_size
        if pa < end or not 0 < size <= base.PANIC_PA - pa:
            raise SystemExit(f"invalid {name} placement at {pa:#x}, size {size:#x}, previous end {end:#x}")
        end = pa + size
    with out.open("xb") as f:
        for name, pa, path in parts:
            f.seek(pa - base.PHYS_BASE)
            crc = length = 0
            with open(path, "rb") as src:
                while chunk := src.read(1 << 22):
                    f.write(chunk)
                    crc = zlib.crc32(chunk, crc)
                    length += len(chunk)
            end = pa + length
            manifest.append((name, pa, length, crc))
    if end > base.PANIC_PA:
        raise SystemExit(f"the payload ends at {end:#x}, past the RAM macOS is given")
    return manifest


def manifest_header(manifest: list[tuple[str, int, int, int]]) -> str:
    rows = ", ".join(f'{{"{n}", {pa:#x}ULL, {length:#x}ULL, {crc:#010x}u}}' for n, pa, length, crc in manifest)
    return (f"#define PI3_SD_PARTS {rows}\n#define PI3_SD_TIMER_HZ {TIMER_HZ}ULL\n"
            f'#define PI3_SD_PAYLOAD_NAME "{PAYLOAD}"\n')


def copy_firmware(src: Path, out: Path) -> None:
    for name, digest in FIRMWARE.items():
        path = src / name
        if not path.is_file() or not 0 < path.stat().st_size <= 1 << 20:
            raise SystemExit(f"missing or invalid firmware: {path}")
        data = path.read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            raise SystemExit(f"unexpected {name}, use raspberrypi/firmware 12eeaa1")
        (out / name).write_bytes(data)


def build_test(out: Path) -> None:
    """The same configuration without the payload. Contains nothing from Apple."""
    work = base.WORK / "sd_test"
    work.mkdir(parents=True, exist_ok=True)
    manifest = '#define PI3_SD_SCREEN 1\n#define PI3_SD_TEST 1\n' + manifest_header([("none", base.PHYS_BASE, 0, 0)])
    (work / "sd_manifest.h").write_text(manifest)
    base.build_el2(work, "kernel8.img", ("-DMALUM_PI3_SD", f"-I{work}"))
    shutil.copyfile(work / "kernel8.img", out / "kernel8.img")
    config = "".join(line for line in (CONFIG + CONFIG_SCREEN).splitlines(True) if not line.startswith("initramfs "))
    (out / "config.txt").write_text(config)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, help="default: build/sdcard")
    ap.add_argument("--kc", type=Path, default=base.KC_DEFAULT)
    ap.add_argument("--ramdisk", type=Path, default=base.RD_DEFAULT)
    ap.add_argument("--firmware", type=Path, default=FIRMWARE_DIR,
                    help="folder with " + ", ".join(FIRMWARE) + " (default: %(default)s)")
    ap.add_argument("--console", choices=("serial", "screen"), default="serial",
                    help="serial takes input and shows nothing on HDMI; screen is output only (default: %(default)s)")
    ap.add_argument("--test", action="store_true",
                    help="only a small kernel8.img that tests the board and screen; default folder build/sdcard-test")
    args = ap.parse_args()
    dest = args.out or base.REPO_ROOT / ("build/sdcard-test" if args.test else "build/sdcard")
    if dest.exists() or dest.is_symlink():
        ap.error(f"choose a new output directory, {dest} already exists")
    dest.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
        out = Path(tmp) / "boot"
        out.mkdir()
        copy_firmware(args.firmware, out)
        if args.test:
            build_test(out)
        else:
            build_shell(out, args)
        out.rename(dest)
    print(f"[PI3-SD] boot files ready in {dest}")


def build_shell(out: Path, args: argparse.Namespace) -> None:
    screen = args.console == "screen"

    work = base.WORK / "sd"
    work.mkdir(parents=True, exist_ok=True)

    tc = base.build_trustcache(work)
    dt_blob, ba_blob = base.build_tables(tc.stat().st_size, args.ramdisk.stat().st_size, TIMER_HZ,
                                         serial=not screen)
    dt, ba = work / "devicetree.bin", work / "boot_args.bin"
    dt.write_bytes(dt_blob)
    ba.write_bytes(ba_blob)

    manifest = write_payload(out / PAYLOAD, [
        ("trust cache", base.TC_PA, tc),
        ("kernel", base.KC_PA, args.kc),
        ("device tree", base.DT_PA, dt),
        ("boot args", base.BA_PA, ba),
        ("ramdisk", base.RD_PA, args.ramdisk),
    ])
    (work / "sd_manifest.h").write_text(manifest_header(manifest) + ("#define PI3_SD_SCREEN 1\n" if screen else ""))
    el2 = base.build_el2(work, "kernel8.img", ("-DMALUM_PI3_SD", f"-I{work}"))
    shutil.copyfile(work / "kernel8.img", out / "kernel8.img")
    (out / "config.txt").write_text(CONFIG + (CONFIG_SCREEN if screen else ""))
    (out / "README.txt").write_text(README_SCREEN if screen else README)


    print(f"[PI3-SD] kernel8.img {len(el2)} bytes, {PAYLOAD} {(out / PAYLOAD).stat().st_size} bytes")
    for name, pa, length, crc in manifest:
        print(f"[PI3-SD]   {name:<12} {pa:#010x} {length:>10} bytes crc32 {crc:08x}")


if __name__ == "__main__":
    main()
