#!/usr/bin/env python3
"""Build a self-contained full macOS 27.2.1 SD card image for Radxa ROCK 5B (RK3588) on macOS.

Layout (GPT, all partitions 1 MiB aligned; zero overlap with Rockchip BootROM U-Boot):
  - LBA 64 .. 32767 (16 MiB gap) : U-Boot 2025.10 (u-boot-inindev-v2025.10-rock5b.bin)
  - Part 1 @ LBA 32768 (256 MiB) : FAT32 MALUM_RK5B (attrs=4, boot.scr + RK3588 kernel image)
  - Part 2 (Apple_APFS)          : Stock macOS 27.2.1 System + Data (volume-grouped) + Preboot + VM
  - Part 3 (Apple_APFS_ISC, 2G)  : iSCPreboot + offline-tagged xART + Hardware

Reuses build_nvme_image.py, apfs_xart.py, fat32.py, gpt.py, and macos_account.py without
modifying any Raspberry Pi 5 builder code. Requires macOS host with sudo.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import plistlib
import struct
import subprocess
import sys
import uuid
import zlib
from dataclasses import dataclass
from pathlib import Path

import apfs_xart
import build_nvme_image as nvme
import fat32
import gpt
import macos_account
import malum_pack_rk3588 as rk_pack

SECTOR = 512
ALIGN_1MIB = 1 << 20
UBOOT_LBA = 64
BOOT_FIRST_LBA = 32768  # 16 MiB offset (safe above 9.6 MiB U-Boot @ LBA 64)
DEFAULT_BOOT_BYTES = 256 << 20
MIN_APFS_BYTES = 18 << 30
BASIC_DATA_TYPE = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
DEFAULT_UBOOT = Path("build/downloads/rk3588/u-boot-inindev-v2025.10-rock5b.bin")
DEFAULT_KERNEL = Path("build/work/rk3588_macos27_12g.img")


@dataclass(frozen=True)
class SdLayout:
    total_bytes: int
    total_lbas: int
    boot_first_lba: int
    boot_last_lba: int
    apfs_first_lba: int
    apfs_last_lba: int
    isc_first_lba: int
    isc_last_lba: int


def parse_size_bytes(spec: str) -> int:
    s = spec.strip().lower()
    if not s:
        raise ValueError("empty size specification")
    mult = {"k": 1 << 10, "m": 1 << 20, "g": 1 << 30}.get(s[-1])
    num = int(s[:-1] if mult else s, 10)
    total = num * (mult or 1)
    if total <= 0 or total % ALIGN_1MIB != 0:
        raise ValueError(f"size {spec!r} must be a positive multiple of 1 MiB")
    return total


def compute_sd_layout(
    total_bytes: int,
    *,
    boot_bytes: int = DEFAULT_BOOT_BYTES,
    isc_bytes: int = nvme.ISC_BYTES,
) -> SdLayout:
    """Compute non-overlapping 1-MiB-aligned GPT LBAs leaving LBA 64..32767 free for U-Boot."""
    if total_bytes % ALIGN_1MIB != 0 or boot_bytes % ALIGN_1MIB != 0 or isc_bytes % ALIGN_1MIB != 0:
        raise ValueError("total, boot, and iSC sizes must be 1 MiB aligned")
    if boot_bytes < (64 << 20):
        raise ValueError("boot partition must be at least 64 MiB for FAT32 + kernel")
    total_lbas = total_bytes // SECTOR
    # Leave 1 MiB at tail so backup GPT (last 33 LBAs) never collides with 1-MiB-aligned iSC end.
    isc_sectors = isc_bytes // SECTOR
    isc_last_lba = total_lbas - (ALIGN_1MIB // SECTOR) - 1
    isc_first_lba = isc_last_lba - isc_sectors + 1

    boot_sectors = boot_bytes // SECTOR
    boot_first_lba = BOOT_FIRST_LBA
    boot_last_lba = boot_first_lba + boot_sectors - 1

    apfs_first_lba = boot_last_lba + 1
    apfs_last_lba = isc_first_lba - 1
    apfs_bytes = (apfs_last_lba - apfs_first_lba + 1) * SECTOR
    if apfs_bytes < MIN_APFS_BYTES:
        raise ValueError(
            f"APFS partition ({apfs_bytes >> 30} GiB) is below minimum {MIN_APFS_BYTES >> 30} GiB; "
            "increase --size (e.g. 28g or 32g)"
        )
    return SdLayout(
        total_bytes=total_bytes,
        total_lbas=total_lbas,
        boot_first_lba=boot_first_lba,
        boot_last_lba=boot_last_lba,
        apfs_first_lba=apfs_first_lba,
        apfs_last_lba=apfs_last_lba,
        isc_first_lba=isc_first_lba,
        isc_last_lba=isc_last_lba,
    )


def make_uboot_scr(cmd_text: bytes, name: str) -> bytes:
    """Wrap U-Boot script text in a CRC32-verified legacy uImage (IH_TYPE_SCRIPT=6, ARM64=22)."""
    payload = struct.pack(">II", len(cmd_text), 0) + cmd_text
    dcrc = zlib.crc32(payload) & 0xFFFFFFFF
    name_b = name.encode("ascii")[:32].ljust(32, b"\x00")
    hdr0 = struct.pack(">7I4B32s", 0x27051956, 0, 0, len(payload), 0, 0, dcrc, 5, 22, 6, 0, name_b)
    hcrc = zlib.crc32(hdr0) & 0xFFFFFFFF
    hdr = struct.pack(">7I4B32s", 0x27051956, hcrc, 0, len(payload), 0, 0, dcrc, 5, 22, 6, 0, name_b)
    return hdr + payload


def install_serial_console_shell(data_mnt: Path) -> None:
    """Install an opt-in bring-up UART2 root shell LaunchDaemon (remove once SSH/HDMI are active)."""
    plist_obj = {
        "Label": "local.malum.console-shell",
        "ProgramArguments": [
            "/bin/sh",
            "-c",
            "sleep 2; export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin PS1='rock5b# '; "
            "exec /bin/sh -i </dev/console >/dev/console 2>&1",
        ],
        "RunAtLoad": True,
        "KeepAlive": True,
        "StandardInPath": "/dev/console",
        "StandardOutPath": "/dev/console",
        "StandardErrorPath": "/dev/console",
    }
    nvme.root_file(
        data_mnt / "Library/LaunchDaemons/local.malum.console-shell.plist",
        plistlib.dumps(plist_obj),
    )


MALI_FW_STAGE_PA = 0x55000000
MALI_FW_MAX_BYTES = 0x80000  # 512 KiB stage window above VOP2 FB [0x54000000..0x55000000)


def inject_mali_fw_uboot_cmd(cmd_text: str, fw_name: str, fw_size: int) -> str:
    """Insert checked U-Boot fatload of mali_csffw.bin into Low-DRAM before booti."""
    if not fw_name or "/" in fw_name or fw_size <= 0 or fw_size > MALI_FW_MAX_BYTES:
        raise ValueError(f"invalid Mali CSF firmware spec: {fw_name!r} ({fw_size} B)")
    lines = cmd_text.splitlines()
    booti_idx = next((i for i, ln in enumerate(lines) if ln.startswith("booti ")), -1)
    if booti_idx < 0:
        raise ValueError("U-Boot script missing booti line")
    snippet = [
        f"if fatload mmc 1:1 {MALI_FW_STAGE_PA:#x} {fw_name}; then",
        f'  if test "${{filesize}}" != "{fw_size:x}"; then',
        f'    echo "WARN: {fw_name} size mismatch (expected {fw_size:#x}, got 0x${{filesize}})"',
        "  fi",
        "else",
        f'  echo "WARN: {fw_name} not loaded; continuing without CSF firmware"',
        "fi",
    ]
    return "\n".join([*lines[:booti_idx], *snippet, *lines[booti_idx:]]) + "\n"


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--rootfs-dir", type=Path, default=nvme.ROOTFS, help="Decrypted macOS 27.2.1 DMGs")
    ap.add_argument("--uboot", type=Path, default=DEFAULT_UBOOT, help="Verified RK3588 U-Boot 2025.10 binary")
    ap.add_argument("--kernel", type=Path, default=DEFAULT_KERNEL, help="Packed RK3588 macOS 27.2.1 kernel image")
    ap.add_argument("--fallback-kernel", type=Path, default=None, help="Optional second kernel (e.g. 3 GiB)")
    ap.add_argument("--tools-dir", type=Path, default=Path("build/rk3588-sd-tools"), help="apfs_grow tool dir")
    ap.add_argument("--size", default="28g", help="Raw SD image size (default: 28g; >= 22g)")
    ap.add_argument("--hostname", default="rock5b", help="macOS ComputerName/LocalHostName/HostName")
    ap.add_argument("--timezone", default=None, help="Optional timezone, e.g. Europe/Berlin")
    ap.add_argument("--root-ssh-key", type=Path, default=None, help="OpenSSH public key for root login")
    ap.add_argument("--account", type=Path, default=None, help="Account record plist from macos_account")
    ap.add_argument("--kcpassword", type=Path, default=None, help="Optional autologin kcpassword for --account")
    ap.add_argument("--user-ssh-key", type=Path, default=None, help="OpenSSH public key for --account")
    ap.add_argument(
        "--serial-shell",
        action="store_true",
        help="Install experimental bring-up root shell on /dev/console (for pre-Ethernet/pre-HDMI UART bring-up)",
    )
    ap.add_argument("--mali-fw", type=Path, default=None, help="Optional arm/mali/arch10.8/mali_csffw.bin for boot partition")
    ap.add_argument("--out", type=Path, default=Path("build/work/rock5b_macos27_sd.img"), help="Output SD image")
    return ap


def main(argv: list[str] | None = None) -> None:
    args = build_parser().parse_args(argv)
    if sys.platform != "darwin" or os.geteuid() != 0:
        sys.exit("run on macOS with sudo")

    for req in (args.uboot, args.kernel):
        if not req.is_file():
            sys.exit(f"missing required file: {req}")
    for dmg_name in (nvme.OS_DMG, nvme.SYSTEMOS_DMG, nvme.APPOS_DMG):
        if not (args.rootfs_dir / dmg_name).is_file():
            sys.exit(f"missing {args.rootfs_dir / dmg_name}")
    if args.out.exists():
        sys.exit(f"{args.out} already exists; remove it first")

    uboot_bytes = args.uboot.read_bytes()
    if b"U-Boot 2025.10" not in uboot_bytes:
        sys.exit(f"{args.uboot} does not contain verified U-Boot 2025.10 banner")
    if UBOOT_LBA * SECTOR + len(uboot_bytes) > BOOT_FIRST_LBA * SECTOR:
        sys.exit(f"U-Boot ({len(uboot_bytes)} B) exceeds LBA {UBOOT_LBA}..{BOOT_FIRST_LBA - 1} slot")

    layout = compute_sd_layout(parse_size_bytes(args.size))
    ssh_key = nvme.read_public_key(args.root_ssh_key) if args.root_ssh_key else None
    user_key = nvme.read_public_key(args.user_ssh_key) if args.user_ssh_key else None
    if args.account:
        macos_account.load_record(args.account)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.tools_dir.mkdir(parents=True, exist_ok=True)
    grow = args.tools_dir / "apfs_grow"
    grow_xart = args.tools_dir / "apfs_grow_xart"
    if not (grow.is_file() and grow_xart.is_file()):
        nvme.build_apfs_grow(grow, grow_xart)

    # 1. Measure source OS APFS container size so Partition 2 starts at that exact size with
    #    trailing free space (diskutil apfs resizeContainer requires GPT free space to grow into).
    os_ents = nvme.attach(args.rootfs_dir / nvme.OS_DMG, "-readonly", "-nomount")
    try:
        src = nvme.apfs_partition(nvme.whole_disk(os_ents))
        src_bytes = nvme.plist("diskutil", "info", "-plist", src)["TotalSize"]
        init_apfs_bytes = ((src_bytes + ALIGN_1MIB - 1) & ~(ALIGN_1MIB - 1)) + ALIGN_1MIB
        init_apfs_last_lba = layout.apfs_first_lba + (init_apfs_bytes // SECTOR) - 1
        if init_apfs_last_lba >= layout.isc_first_lba:
            sys.exit(f"source OS container ({init_apfs_bytes >> 30} GiB) does not fit before iSC; increase --size")

        nvme.run("mkfile", "-n", str(layout.total_bytes), str(args.out))
        boot_guid = str(uuid.uuid4()).upper()
        apfs_guid = str(uuid.uuid4()).upper()
        isc_guid = str(uuid.uuid4()).upper()
        disk_guid = uuid.uuid4()
        with args.out.open("r+b") as f:
            gpt.write_table(
                f,
                layout.total_lbas,
                [
                    {
                        "type": BASIC_DATA_TYPE,
                        "guid": boot_guid,
                        "first_lba": layout.boot_first_lba,
                        "last_lba": layout.boot_last_lba,
                        "attrs": 4,  # Legacy BIOS Bootable (required by U-Boot bootstd script bootmeth)
                        "name": "MALUM_RK5B",
                    },
                    {
                        "type": nvme.APFS_TYPE,
                        "guid": apfs_guid,
                        "first_lba": layout.apfs_first_lba,
                        "last_lba": init_apfs_last_lba,
                        "name": "MalumAPFS",
                    },
                    {
                        "type": nvme.ISC_TYPE,
                        "guid": isc_guid,
                        "first_lba": layout.isc_first_lba,
                        "last_lba": layout.isc_last_lba,
                        "name": "iSC",
                    },
                ],
                disk_guid,
            )
            f.seek(UBOOT_LBA * SECTOR)
            f.write(uboot_bytes)

            kernel_bytes = args.kernel.read_bytes()
            cmd_text = rk_pack.render_uboot_script(
                args.kernel.name, len(kernel_bytes), None, 0, init_dwc3_usb=True, init_pcie=True
            )
            boot_files: dict[str, bytes] = {
                args.kernel.name: kernel_bytes,
            }
            if args.mali_fw is not None:
                fw_bytes = args.mali_fw.read_bytes()
                cmd_text = inject_mali_fw_uboot_cmd(cmd_text, "mali_csffw.bin", len(fw_bytes))
                boot_files["mali_csffw.bin"] = fw_bytes
            boot_files["boot.scr"] = make_uboot_scr(cmd_text.encode("ascii"), "malum-rk3588-macos27")
            if args.fallback_kernel is not None:
                fb_bytes = args.fallback_kernel.read_bytes()
                fb_cmd = rk_pack.render_uboot_script(
                    args.fallback_kernel.name, len(fb_bytes), None, 0, init_dwc3_usb=True, init_pcie=True
                )
                boot_files["fallback.scr"] = make_uboot_scr(fb_cmd.encode("ascii"), "malum-rk3588-fallback")
                boot_files[args.fallback_kernel.name] = fb_bytes
            boot_size = (layout.boot_last_lba - layout.boot_first_lba + 1) * SECTOR
            fat32.write(
                f, layout.boot_first_lba * SECTOR, boot_size, boot_files, label="MALUM_RK5B", volume_id=0x524B3542
            )
            f.flush()

        # 2. Block-copy stock macOS 27.2.1 APFS System container into Partition 2
        ents = nvme.attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
        disk = nvme.whole_disk(ents)
        try:
            target = nvme.apfs_partition(disk)
            if nvme.plist("diskutil", "info", "-plist", target)["TotalSize"] < src_bytes:
                sys.exit(f"APFS partition {target} smaller than OS container ({src_bytes} B)")
            nvme.run("diskutil", "unmountDisk", "force", disk)
            subprocess.run(
                ["dd", f"if={nvme.raw(src)}", f"of={nvme.raw(target)}", "bs=4m", "status=progress"], check=True
            )
        finally:
            nvme.run("hdiutil", "detach", disk)
    finally:
        nvme.run("hdiutil", "detach", nvme.whole_disk(os_ents))

    # 3. Grow APFS container, add Data/Preboot/VM + iSC, seed Data, install Cryptexes, group System+Data
    ents = nvme.attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
    disk = nvme.whole_disk(ents)
    store = nvme.apfs_partition(disk)
    try:
        nvme.run("diskutil", "apfs", "resizeContainer", store, "0")
        xart_volume = nvme.make_isc(disk)
        c = nvme.container_for_store(store)
        cref = c["ContainerReference"]
        system = nvme.volume_with_role(c, "System")
        if not system:
            sys.exit("no System-role volume in OS container")
        for role, name in (("D", "Data"), ("B", "Preboot"), ("V", "VM")):
            if not nvme.volume_with_role(nvme.container_for_store(store), name):
                nvme.run("diskutil", "apfs", "addVolume", cref, "APFS", name, "-role", role, "-nomount")
        c = nvme.container_for_store(store)

        sys_mnt = nvme.mount(system)
        data_mnt = nvme.mount(nvme.volume_with_role(c, "Data"))
        nvme.run("ditto", str(sys_mnt / "System/Library/Templates/Data"), str(data_mnt))
        nvme.provision_data(
            data_mnt,
            ssh_key,
            None,
            args.hostname,
            args.timezone,
            nvme.DEFAULT_NTP_SERVER,
            enable_sshd=True,
            graphics=False,
        )
        if args.serial_shell:
            install_serial_console_shell(data_mnt)
            print("[RK3588-SD] Installed experimental UART2 console shell LaunchDaemon", flush=True)
        if args.account:
            acct_name = macos_account.install(data_mnt, sys_mnt, args.account, args.kcpassword, user_key)
            print(f"[RK3588-SD] Created administrator account {acct_name}", flush=True)

        nvme.run("mount", "-uw", str(sys_mnt))
        fips = sys_mnt / "usr/libexec/cc_fips_test"
        nvme.run("mv", str(fips), f"{fips}.orig")
        nvme.run("cp", str(sys_mnt / "usr/bin/true"), str(fips))
        nvme.run("cp", str(grow), str(sys_mnt / "usr/libexec/apfs_grow"))
        nvme.run("cp", str(grow_xart), str(sys_mnt / "usr/libexec/apfs_grow_xart"))

        preboot = nvme.mount(nvme.volume_with_role(c, "Preboot"))
        nvme.copy_cryptex(args.rootfs_dir / nvme.SYSTEMOS_DMG, preboot / "Cryptexes/OS")
        nvme.copy_cryptex(args.rootfs_dir / nvme.APPOS_DMG, preboot / "Cryptexes/App")
        grouped = nvme.group_system_data(grow, system)
        print(nvme.run("diskutil", "apfs", "list", cref), flush=True)
    finally:
        nvme.run("diskutil", "unmountDisk", "force", disk)
        nvme.run("hdiutil", "detach", disk)

    # 4. Tag xART role offline inside detached image
    isc_off = layout.isc_first_lba * SECTOR
    isc_len = (layout.isc_last_lba - layout.isc_first_lba + 1) * SECTOR
    copies = apfs_xart.assign_xart(args.out, xart_volume, isc_off, isc_len)
    print(f"[RK3588-SD] xART role set in {copies} superblock copies of {xart_volume}", flush=True)

    # 5. Final read-back verification (APFS verifyVolume + GPT attrs=4 + U-Boot & FAT32 SHA-256)
    ents = nvme.attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
    disk = nvme.whole_disk(ents)
    try:
        isc_ref = nvme.check_isc_roles(disk, True)
        nvme.run("diskutil", "verifyVolume", isc_ref)
        nvme.run("diskutil", "verifyVolume", nvme.container_for_store(nvme.apfs_partition(disk))["ContainerReference"])
    finally:
        nvme.run("hdiutil", "detach", disk)

    with args.out.open("rb") as f:
        gpt_ents = gpt.entries(f)
        if [p["type"] for p in gpt_ents] != [BASIC_DATA_TYPE, nvme.APFS_TYPE, nvme.ISC_TYPE]:
            sys.exit(f"unexpected GPT after APFS setup: {gpt_ents}")
        if gpt_ents[0]["attrs"] != 4 or gpt_ents[0]["first_lba"] != layout.boot_first_lba:
            sys.exit(f"BOOT partition modified unexpectedly: {gpt_ents[0]}")
        f.seek(UBOOT_LBA * SECTOR)
        if hashlib.sha256(f.read(len(uboot_bytes))).digest() != hashlib.sha256(uboot_bytes).digest():
            sys.exit("U-Boot SHA-256 mismatch at LBA 64 after APFS setup")
        rb_boot = fat32.read_files(f, layout.boot_first_lba * SECTOR)
        for name, expected in boot_files.items():
            if hashlib.sha256(rb_boot[name]).digest() != hashlib.sha256(expected).digest():
                sys.exit(f"FAT32 boot file SHA-256 mismatch: {name}")

    if os.environ.get("SUDO_UID"):
        os.chown(args.out, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
    print(
        f"[RK3588-SD] Ready & SHA-256 verified -> {args.out} ({layout.total_bytes >> 30} GiB, "
        f"grouped={grouped}, xart_copies={copies})"
    )


if __name__ == "__main__":
    main()
