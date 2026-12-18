#!/usr/bin/env python3
"""Guided installer: macOS 27.2.1 (26B131) for a Raspberry Pi 5, from an Apple silicon Mac.

Fetches and verifies the IPSW, decrypts the images, builds the disk with build_nvme_image.py
(xART role and System+Data group set on the Mac, BOOT with root=PARTUUID=), and writes it to an
image file or to a removable drive with read-back. Runs on the stock macOS python3 (3.9+).
See docs/INSTALL.md. Parts follow Pectin's installer (github.com/Cosmo/pectin, 093ac1c) by
Cosmo; used with permission.
"""
from __future__ import annotations

import argparse
import getpass
import gzip
import hashlib
import json
import os
import platform
import plistlib
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))

import build_armstub  # noqa: E402
import install_drive  # noqa: E402
import install_media as media  # noqa: E402
import macos_account  # noqa: E402

DEFAULT_KERNEL = ROOT / "build/work/kernel_2712_macos27.img"
DEFAULT_ARMSTUB = ROOT / "build/work" / build_armstub.STUB
DEFAULT_CONFIG = ROOT / "config/pi5-usb.txt"
KERNEL_LIMIT = 0x06000000 - 0x80000  # malum_pack.py: the image must end below the mailbox buffer
ROOT_MATCH_SYSTEM = b"<key>Role</key><array><string>System</string></array>"
HOST_TOOLS = ("/usr/bin/aea", "/usr/bin/openssl", "/usr/bin/curl", "/usr/bin/hdiutil", "/usr/sbin/diskutil",
              "/usr/bin/codesign", "/usr/bin/clang", "/sbin/newfs_msdos", "/usr/bin/sudo")
SPACE_IMAGES = 40e9  # decrypted OS, SystemOS and AppOS images, with headroom
SPACE_BUILD = 30e9  # allocated blocks of the built disk image


class InstallError(Exception):
    pass


def parse_size(text: str) -> int:
    m = re.fullmatch(r"([0-9]+)([kmgt]?)", text.strip().lower())
    if not m:
        raise InstallError(f"bad size {text!r}; use a number with k, m, g or t, e.g. 64g")
    return int(m.group(1)) * 1024 ** "_kmgt".index(m.group(2) or "_")


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(prog="malum-install", description="Install Project Malum on an image file or "
                                 "a removable drive from an Apple silicon Mac. See docs/INSTALL.md.")
    t = ap.add_argument_group("target (pick one)")
    t.add_argument("--out", type=Path, help="write a disk image file")
    t.add_argument("--disk", help="erase and write this drive, e.g. disk4 (see --list-drives)")
    t.add_argument("--list-drives", action="store_true", help="list drives that can be written and stop")
    ap.add_argument("--size", default="64g", help="size of the --out image (default 64g, at least 32g)")
    ap.add_argument("--ipsw", type=Path, help="use this IPSW instead of downloading it")
    ap.add_argument("--cache", type=Path, default=ROOT / "build/install",
                    help="downloads, decrypted images and work files (default build/install)")
    b = ap.add_argument_group("boot files (built with malum_pack.py and build_armstub.py)")
    b.add_argument("--kernel", type=Path, default=DEFAULT_KERNEL)
    b.add_argument("--armstub", type=Path, default=DEFAULT_ARMSTUB, help=f"{build_armstub.STUB}, with "
                   f"{build_armstub.NOTICES} next to it")
    b.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="config.txt for BOOT")
    a = ap.add_argument_group("account and access")
    a.add_argument("--account", help="create this administrator; the password is asked for")
    a.add_argument("--password-file", type=Path, help="read the --account password from this file's first line")
    a.add_argument("--auto-login", action="store_true",
                   help="sign --account in at startup (stores a recoverable password on the drive)")
    a.add_argument("--ssh-key", type=Path, help="OpenSSH public key for --account; enables SSH")
    a.add_argument("--root-ssh-key", type=Path, help="OpenSSH public key for root; enables SSH")
    s = ap.add_argument_group("system settings (passed to build_nvme_image.py)")
    s.add_argument("--hostname")
    s.add_argument("--timezone")
    s.add_argument("--ip", help="static en0 address, e.g. 10.0.2.250/24")
    s.add_argument("--ntp-server")
    s.add_argument("--no-ntp", action="store_true")
    s.add_argument("--metal-bundle", type=Path, help="RavynV3DMetal.bundle; its CDHashes must be in the kernel")
    ap.add_argument("--skip-verify", action="store_true", help="skip reading the drive back after writing")
    ap.add_argument("--keep-image", action="store_true", help="keep the work image after writing a drive")
    ap.add_argument("--confirm", help="the confirmation text, for scripts: ERASE <diskN>")
    ap.add_argument("--dry-run", action="store_true", help="print every step and disk it would touch, then stop")
    return ap


def check_host() -> str:
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        raise InstallError("run this on an Apple silicon Mac")
    if os.geteuid() == 0:
        raise InstallError("run as your own user; the installer asks for sudo when it needs it")
    missing = [t for t in HOST_TOOLS if not Path(t).exists()]
    if missing or subprocess.run(["/usr/bin/xcode-select", "-p"], capture_output=True).returncode:
        raise InstallError(f"missing {', '.join(missing) or 'Xcode command line tools'}. "
                           "Install the command line tools with: xcode-select --install")
    return platform.mac_ver()[0]


def boot_args(kernel: bytes) -> str:
    start = kernel.find(b"debug=0x14e")
    if start < 0:
        raise InstallError("no boot-args in the kernel; is it from malum_pack.py?")
    end = kernel.find(b"\0", start, start + 1024)
    return kernel[start:end].decode(errors="replace")


def kernel_bytes(path: Path) -> bytes:
    """The packed image, gunzipped if needed (the Pi 5 firmware accepts a gzip kernel)."""
    data = path.read_bytes()
    if data[:2] == b"\x1f\x8b":
        with gzip.open(path) as f:
            data = f.read(KERNEL_LIMIT + 1)
    return data


def check_kernel(path: Path) -> dict:
    if not path.is_file():
        raise InstallError(f"no kernel at {path}. Build it with malum_pack.py (docs/INSTALL.md, step 1) "
                           "and copy it here, or pass --kernel")
    data = kernel_bytes(path)
    if data[0x38:0x3C] != b"ARM\x64" or not 0x2000 < len(data) <= KERNEL_LIMIT:
        raise InstallError(f"{path} is not a kernel_2712 image from malum_pack.py")
    args = boot_args(data)
    tokens = args.split()
    if "-s" in tokens:
        raise InstallError(f"{path} boots single-user (-s). The installer sets xART on the Mac; "
                           "repack without -s")
    warnings = []
    if ROOT_MATCH_SYSTEM in data:
        warnings.append("this kernel was packed with --root-dev system, so it ignores root=PARTUUID= in "
                        "cmdline.txt and mounts the first System volume it finds. Repack without --root-dev "
                        "to boot the drive named on BOOT")
    return {"path": str(path), "sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "boot_args": args,
            "warnings": warnings}


def check_armstub(path: Path) -> None:
    notices = path.with_name(build_armstub.NOTICES)
    if not path.is_file() or not notices.is_file():
        raise InstallError(f"need {path} and {notices}. Build them with build_armstub.py (docs/INSTALL.md)")
    build_armstub.validate_stub(path.read_bytes())
    if notices.read_bytes() != build_armstub.notices():
        raise InstallError(f"{notices} does not match this checkout's notices; rebuild the armstub from it")


def bundle_cdhashes(bundle: Path) -> list:
    binary = bundle / "Contents/MacOS" / bundle.stem
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--all-architectures", str(bundle)], check=True)
    found = []
    for arch in ("arm64", "arm64e"):
        r = subprocess.run(["/usr/bin/codesign", "-dvvv", "--arch", arch, str(binary)], capture_output=True, text=True)
        m = re.search(r"^CDHash=([0-9a-f]{40})$", r.stderr, re.M)
        if r.returncode or not m:
            raise InstallError(f"no {arch} code signature in {binary}")
        found.append(m.group(1))
    return found


def read_password(args) -> str:
    if args.password_file:
        lines = args.password_file.read_text().splitlines()
        return macos_account.check_password(lines[0] if lines else "")
    if not sys.stdin.isatty():
        raise InstallError("--account needs a terminal for the password, or --password-file")
    first = getpass.getpass(f"Password for {args.account}: ")
    if first != getpass.getpass("Repeat it: "):
        raise InstallError("the passwords did not match")
    return macos_account.check_password(first)


def public_key(path: Path) -> str:
    key = path.read_text().strip()
    if "\n" in key or not key.startswith(("ssh-", "ecdsa-", "sk-")):
        raise InstallError(f"{path} is not a single OpenSSH public key")
    return key


def choose_target(args, drives: list) -> None:
    """Interactive choice when neither --out nor --disk was given."""
    print("\nWhere should Malum go?")
    print("  0. an image file (asks for a path)")
    for i, d in enumerate(drives, 1):
        print(f"  {i}. {d.label}")
    answer = input("Choice: ").strip()
    if answer == "0":
        args.out = Path(input("Image file path: ").strip()).expanduser()
    elif answer.isdigit() and 1 <= int(answer) <= len(drives):
        args.disk = drives[int(answer) - 1].name
    else:
        raise InstallError("no target chosen. Nothing was changed")


def confirm_erase(drive, args) -> None:
    phrase = f"ERASE {drive.name}"
    print(f"\n{drive.label}\nPartitions now: {', '.join(drive.volumes) or 'none'}")
    print(f"Everything on {drive.name} will be erased.")
    if args.confirm is not None:
        if args.confirm != phrase:
            raise InstallError(f"--confirm must be exactly {phrase!r}. Nothing was changed")
        return
    if not sys.stdin.isatty():
        raise InstallError(f"no terminal to confirm; pass --confirm {shlex.quote(phrase)}")
    answer = input(f"Type {phrase} to continue, or press Return to cancel: ").strip()
    if answer != phrase:
        raise InstallError("cancelled. Nothing was changed")


def build_command(args, image: Path, size: str, boot: Path, work: Path, private: Path | None) -> list:
    cmd = ["/usr/bin/sudo", "--", sys.executable, str(HERE / "build_nvme_image.py"),
           "--rootfs-dir", str(args.cache / "images"), "--out", str(image), "--size", size,
           "--tools-dir", str(work / "tools"), "--boot-dir", str(boot), "--receipt", str(work / "receipt.json"),
           "--require-group"]
    if args.account:
        cmd += ["--account", str(private / "account.plist")]
        if args.auto_login:
            cmd += ["--kcpassword", str(private / "kcpassword")]
        if args.ssh_key:
            cmd += ["--user-ssh-key", str(args.ssh_key)]
    for flag in ("root_ssh_key", "hostname", "timezone", "ip", "ntp_server", "metal_bundle"):
        value = getattr(args, flag)
        if value:
            cmd += ["--" + flag.replace("_", "-"), str(value)]
    if args.no_ntp:
        cmd.append("--no-ntp")
    return cmd


def stage_boot(boot: Path, args) -> list:
    if boot.exists():
        shutil.rmtree(boot)
    boot.mkdir(parents=True)
    shutil.copyfile(args.kernel, boot / "kernel_2712.img")
    shutil.copyfile(args.armstub, boot / build_armstub.STUB)
    shutil.copyfile(args.armstub.with_name(build_armstub.NOTICES), boot / build_armstub.NOTICES)
    shutil.copyfile(args.config, boot / "config.txt")
    for name in media.fetch_dtbs(args.cache / "firmware"):
        shutil.copyfile(args.cache / "firmware" / name, boot / name)
    build_armstub.verify_boot_files(boot, args.armstub.parent)
    return sorted(p.name for p in boot.iterdir())


def git_commit() -> str | None:
    r = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def run(args) -> int:
    if args.out and args.disk:
        raise InstallError("pick one target: --out or --disk")
    if (args.auto_login or args.ssh_key or args.password_file) and not args.account:
        raise InstallError("--auto-login, --ssh-key and --password-file need --account")
    if args.account:
        macos_account.check_name(args.account)
    for key in (args.ssh_key, args.root_ssh_key):
        if key:
            public_key(key)
    args.cache = args.cache.expanduser().resolve()
    mac_version = check_host()
    protect = [args.cache] + ([args.ipsw] if args.ipsw else [])

    if args.list_drives:
        drives, refused = install_drive.list_drives(protect)
        for d in drives:
            print(f"{d.label}  [{', '.join(d.volumes) or 'no partitions'}]")
        for name, why in refused:
            print(f"{name}: not offered ({why})")
        if not drives:
            print("No drive can be written. Connect an SD card, USB or NVMe drive of 32 GB or more.")
        return 0

    kernel = check_kernel(args.kernel)
    check_armstub(args.armstub)
    if not args.config.is_file():
        raise InstallError(f"no config.txt at {args.config}")
    cdhashes = []
    if args.metal_bundle:
        cdhashes = bundle_cdhashes(args.metal_bundle)
        data = kernel_bytes(args.kernel)
        if not all(bytes.fromhex(h) in data for h in cdhashes):
            raise InstallError("the kernel's TrustCache lacks the Metal bundle's CDHashes. Repack with "
                               "--extra-bins <bundle executable> (malum-xlate/README.md)")

    drive = None
    if not args.out and not args.disk:
        if not sys.stdin.isatty() or args.dry_run:
            raise InstallError("pick a target: --out FILE or --disk diskN (see --list-drives)")
        choose_target(args, install_drive.list_drives(protect)[0])
    if args.disk:
        drives, refused = install_drive.list_drives(protect)
        drive = next((d for d in drives if d.name == args.disk), None)
        if drive is None:
            why = dict(refused).get(args.disk, "not connected")
            raise InstallError(f"{args.disk} can't be used: {why}. Run --list-drives")
        size_bytes = drive.size
        image = args.cache / "work" / f"{drive.name}.img"
    else:
        args.out = args.out.expanduser().resolve()
        size_bytes = parse_size(args.size)
        if size_bytes < install_drive.MIN_BYTES:
            raise InstallError("--size must be at least 32g")
        if args.out.exists():
            raise InstallError(f"{args.out} exists. Remove it or pick another path")
        image = args.out
    work = args.cache / "work"
    ipsw = args.ipsw.expanduser().resolve() if args.ipsw else media.ipsw_path(args.cache)
    receipts = args.cache / "receipts"

    print(f"Malum installer on macOS {mac_version}. Cache: {args.cache}")
    for w in kernel["warnings"]:
        print(f"WARNING: {w}")
    if args.ipsw or ipsw.exists():
        get = f"use {ipsw}"
    elif ipsw.with_name(ipsw.name + ".part").exists():
        get = f"resume the download of {media.IPSW_URL} into {ipsw}"
    else:
        get = f"download {media.IPSW_URL} to {ipsw}"
    steps = [
        f"IPSW: {get} ({media.IPSW_BYTES / 1e9:.1f} GB) and check its SHA-256 and BuildManifest",
        f"Images: decrypt {', '.join(n for n, _ in media.IMAGES.values())} into {args.cache / 'images'} "
        "with /usr/bin/aea and check their pinned digests",
        f"DTBs: fetch {len(media.DTBS)} pinned device trees into {args.cache / 'firmware'}",
        f"BOOT: stage kernel ({kernel['sha256'][:16]}..., boot-args \"{kernel['boot_args']}\"), "
        f"{build_armstub.STUB}, notices, config.txt from {args.config} and the DTBs in {work / 'boot'}",
        f"Account: {args.account + (' with automatic login' if args.auto_login else '') if args.account else 'none'}"
        f"; SSH: {'key for ' + args.account if args.ssh_key else ''}"
        f"{' and ' if args.ssh_key and args.root_ssh_key else ''}{'key for root' if args.root_ssh_key else ''}"
        f"{'off' if not (args.ssh_key or args.root_ssh_key) else ''}",
        f"Build {image} ({size_bytes / 1e9:.1f} GB, sparse) with sudo: set the xART role and group "
        "System+Data on the Mac, write cmdline.txt root=PARTUUID=<APFS partition>",
    ]
    if drive:
        steps.append(f"Write: erase {drive.label} after you type ERASE {drive.name}; write the image's data "
                     f"and partition tables, then {'skip the read-back' if args.skip_verify else 'read it back'} "
                     "and eject")
    steps.append(f"Receipt: {receipts}/<time>.json and BOOT/malum-install.json")
    for i, step in enumerate(steps, 1):
        print(f"{i:2d}. {step}")
    print(f"Disks this run touches: {drive.name + ' (' + drive.model + ')' if drive else 'none; output is a file'}")
    if args.dry_run:
        print("\nBuild command:\n  " + " ".join(shlex.quote(c) for c in
                                                 build_command(args, image, str(size_bytes), work / "boot", work,
                                                               work / "private")))
        print("Dry run: nothing was downloaded, built or written.")
        return 0

    if drive:
        confirm_erase(drive, args)
    secret = read_password(args) if args.account else None

    with media.Lock(args.cache):
        work.mkdir(parents=True, exist_ok=True)
        private = Path(tempfile.mkdtemp(prefix="private.", dir=work)) if args.account else None
        try:
            if private:
                macos_account.write_private(private / "account.plist",
                                            plistlib.dumps(macos_account.record(args.account, secret)))
                if args.auto_login:
                    macos_account.write_private(private / "kcpassword", macos_account.kcpassword(secret))
                secret = None
            ipsw = media.check_ipsw(ipsw) if args.ipsw else media.download_ipsw(args.cache)
            free = shutil.disk_usage(args.cache).free
            if free < SPACE_IMAGES:
                missing = [n for n, _ in media.IMAGES.values() if not (args.cache / "images" / n).is_file()]
                if missing:
                    raise InstallError(f"{free / 1e9:.0f} GB free in {args.cache}; the images need about "
                                       f"{SPACE_IMAGES / 1e9:.0f} GB")
            images = media.extract_images(ipsw, args.cache / "images")
            boot_files = stage_boot(work / "boot", args)
            if drive and image.exists():
                image.unlink()
            if shutil.disk_usage(image.parent).free < SPACE_BUILD:
                raise InstallError(f"building needs about {SPACE_BUILD / 1e9:.0f} GB free in {image.parent}")
            receipt = {"format": 1, "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                       "malum_commit": git_commit(), "host_macos": mac_version,
                       "release": {"version": media.VERSION, "build": media.BUILD, "ipsw": media.IPSW_DIGEST},
                       "images": images, "kernel": {k: kernel[k] for k in ("sha256", "boot_args")},
                       "staged_boot_files": boot_files, "metal_bundle_cdhashes": cdhashes,
                       "target": {"disk": drive.name, "model": drive.model, "size": drive.size} if drive
                       else {"file": str(image), "size": size_bytes},
                       "options": {"account": args.account, "auto_login": args.auto_login,
                                   "ssh_user_key": bool(args.ssh_key), "ssh_root_key": bool(args.root_ssh_key),
                                   "hostname": args.hostname, "timezone": args.timezone, "ip": args.ip}}
            (work / "receipt.json").write_text(json.dumps(receipt, indent=2, sort_keys=True))
            cmd = build_command(args, image, str(size_bytes), work / "boot", work, private)
            print("Building the disk image. sudo may ask for your Mac password.", flush=True)
            if subprocess.run(cmd).returncode:
                raise InstallError(f"the image build failed; see the output above. {image} may be incomplete; "
                                   "delete it before running again")
        finally:
            if private:
                shutil.rmtree(private, ignore_errors=True)
        receipt = json.loads((work / "receipt.json").read_text())
        if drive:
            result = work / "write-result.json"
            result.unlink(missing_ok=True)
            cmd = ["/usr/bin/sudo", "--", sys.executable, str(HERE / "install_drive.py"), "write",
                   "--disk", drive.name, "--size", str(drive.size), "--fingerprint", drive.fingerprint,
                   "--image", str(image), "--result", str(result), "--protect", str(args.cache)]
            if args.ipsw:
                cmd += ["--protect", str(ipsw)]
            if args.skip_verify:
                cmd.append("--skip-verify")
            if os.environ.get(install_drive.TEST_IMAGES_ENV) == "1":
                cmd.append("--test-disk-images")
            if subprocess.run(cmd).returncode:
                raise InstallError(f"writing {drive.name} failed; see above. Run again to rebuild and rewrite it")
            receipt["write"] = json.loads(result.read_text())
            if not args.keep_image:
                image.unlink()
        receipts.mkdir(parents=True, exist_ok=True)
        saved = receipts / (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + ".json")
        saved.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")

    print(f"\nDone. Receipt: {saved}")
    print(f"Root partition: PARTUUID={receipt['layout']['root_partuuid']}")
    if drive:
        print("Put the drive in the Pi and power it on.")
    else:
        print(f"{image} is a whole-disk image of {size_bytes / 1e9:.1f} GB. To install on a drive instead, "
              "run malum-install --disk diskN; the cached downloads are reused.")
    return 0


def main() -> None:
    args = build_parser().parse_args()
    try:
        sys.exit(run(args))
    except (InstallError, media.MediaError, install_drive.DriveError, ValueError) as error:
        sys.exit(f"malum-install: {error}")
    except KeyboardInterrupt:
        sys.exit("\nmalum-install: interrupted. Downloads resume on the next run")


if __name__ == "__main__":
    main()
