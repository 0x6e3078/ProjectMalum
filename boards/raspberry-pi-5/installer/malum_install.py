#!/usr/bin/env python3
"""Installer: macOS 27.2.1 (26B131) for a Raspberry Pi 5, from a Mac or from Linux.

On a Mac it fetches and verifies the IPSW, decrypts the images and builds the disk
with build_nvme_image.py (xART role and System+Data group set on the Mac, BOOT with
root=PARTUUID=). On Linux (or on a Mac, to skip the build) it takes a base image a Mac built and
composes the disk for one drive (install_compose.py). Either way the result goes to an image file
or to a removable drive with read-back. Runs on python3 3.9+ with the standard library only.
See docs/INSTALL.md. Parts follow Pectin's installer (github.com/Cosmo/pectin, 093ac1c) by Cosmo;
used with permission.
"""
from __future__ import annotations

import argparse
import atexit
import contextlib
import copy
import errno
import getpass
import gzip
import hashlib
import json
import os
import platform
import plistlib
import re
import secrets
import shlex
import shutil
import signal
import subprocess
import sys
import time
import traceback
import zlib
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import url2pathname

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(HERE.parent))

import malum_paths  # noqa: E402
import build_armstub  # noqa: E402
import build_kernel  # noqa: E402
import fat32  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive  # noqa: E402
import install_events as events  # noqa: E402
import install_linux  # noqa: E402
import install_media as media  # noqa: E402
import installer_ui  # noqa: E402
import macos_account  # noqa: E402
import metal_plugin  # noqa: E402
import radio_firmware  # noqa: E402
from install_events import InstallError, usage  # noqa: E402

DEFAULT_KERNEL = ROOT / "build/work/kernel_2712_macos27.img"
DEFAULT_ARMSTUB = ROOT / "build/work" / build_armstub.STUB
DEFAULT_CONFIG = ROOT / "boards/raspberry-pi-5/config/pi5-usb.txt"
DEFAULT_CACHE = ROOT / "build/install"
KERNEL_LIMIT = 0x06000000 - 0x80000  # malum_pack.py: the image must end below the mailbox buffer
ROOT_MATCH_SYSTEM = b"<key>Role</key><array><string>System</string></array>"
HOST_TOOLS = ("/usr/bin/aea", "/usr/bin/openssl", "/usr/bin/curl", "/usr/bin/hdiutil", "/usr/sbin/diskutil",
              "/usr/bin/codesign", "/usr/bin/clang", "/sbin/newfs_msdos", "/usr/bin/sudo")
SUDO = "/usr/bin/sudo"
CAFFEINATE = "/usr/bin/caffeinate"
SPACE_IMAGES = 40e9  # decrypted OS, SystemOS and AppOS images, with headroom
SPACE_BUILD = 30e9  # allocated blocks of the built disk image
SPACE_COMPOSE_MIN = 2e9
# Smallest --out image: the build writes about 18 GB, so 24g leaves a little room. A 28g base (30.1 GB) fits
# every drive the installer accepts (install_drive.MIN_BYTES).
MIN_OUT = 24 << 30
MAKES_VOLUMES = ("build", "direct")  # the flows that make macOS's volumes: on a Mac, and on Linux without a base image
COMMANDS = ("install", "doctor", "list-drives", "clean")
# Options that change what goes inside APFS. Only a Mac build can apply them.
CARD_WRITES = "malum_sdhci_rw=1"  # without this boot-arg the microSD driver is read-only
BUILD_ONLY = ("ipsw", "account", "password_file", "auto_login", "ssh_key", "root_ssh_key", "hostname", "timezone",
              "ip", "ntp_server", "no_ntp", "metal_bundle", "no_metal_bundle")
CODE_FILES = ("build_nvme_image.py", "macos_account.py", "apfs_xart.py", "gpt.py", "fat32.py", "install_compose.py")
WKMS_HOST = "https://wkms-public.apple.com/"


# ---- arguments -------------------------------------------------------------------------------

class Parser(argparse.ArgumentParser):
    def error(self, message: str) -> None:
        raise usage(message, "malum-install --help")


def parse_size(text: str) -> int:
    m = re.fullmatch(r"([0-9]+)([kmgt]?)", text.strip().lower())
    if not m:
        raise usage(f"bad size {text!r}; use a number with k, m, g or t, e.g. 64g", "--size 64g")
    return int(m.group(1)) * 1024 ** "_kmgt".index(m.group(2) or "_")


def build_parser() -> argparse.ArgumentParser:
    ap = Parser(prog="malum-install", formatter_class=argparse.RawDescriptionHelpFormatter,
                description="Install Project Malum on an image file or a removable drive, on a Mac "
                            "or on Linux. See docs/INSTALL.md.",
                epilog=events.EXIT_CODE_HELP + "\n\nFor agents: add --json --non-interactive. Every prompt has a "
                       "flag, and a missing one stops with exit 2 and names it.")
    ap.add_argument("command", nargs="?", default="install", choices=COMMANDS,
                    help="install (default), doctor (check this machine), list-drives, clean")
    t = ap.add_argument_group("target (pick one)")
    t.add_argument("--out", type=Path, help="write a disk image file")
    t.add_argument("--disk", help="erase and write this drive: disk4 on macOS, sdb on Linux (see list-drives)")
    t.add_argument("--size", help="size of the --out image (default 64g on a Mac, 28g on Linux, the base image's size with "
                                  "--base-image); at least 24g on a Mac, 28g for an image that fits any drive")
    t.add_argument("--list-drives", action="store_true", help=argparse.SUPPRESS)
    c = ap.add_argument_group("prompts and output")
    c.add_argument("--confirm-erase", metavar="DISK", help="confirm erasing DISK; must match --disk")
    c.add_argument("--confirm", metavar="TEXT", help="older form of --confirm-erase: 'ERASE diskN'")
    c.add_argument("-y", "--yes", action="store_true",
                   help="don't ask 'Continue?'. Never confirms erasing a drive: that needs --confirm-erase")
    c.add_argument("--non-interactive", action="store_true",
                   help="never prompt; stop with exit 2 naming the missing flag instead. Implied by --json and "
                        "by stdin not being a terminal")
    c.add_argument("--json", action="store_true", help="JSON events on stdout, one per line (docs/INSTALL.md)")
    c.add_argument("--plain", action="store_true", help="plain text instead of the screens with the logo; also used "
                                                        "with NO_COLOR and when the output isn't a terminal")
    c.add_argument("--dry-run", action="store_true", help="check everything, print each step and every disk it "
                                                          "would touch, then stop")
    c.add_argument("-v", "--verbose", action="store_true", help="show the image build's own output")
    k = ap.add_argument_group("cache and resuming")
    k.add_argument("--cache", type=Path, default=DEFAULT_CACHE,
                   help="downloads, decrypted images and work files (default build/install)")
    k.add_argument("--clean", nargs="?", const="work", choices=("work", "all"),
                   help="before anything else, remove work files and partial downloads (work, the default) or "
                        "every download too (all). Receipts stay")
    k.add_argument("--rebuild", action="store_true", help="build again even if an image from the same inputs "
                                                         "is already there")
    k.add_argument("--offline", action="store_true", help="doctor: skip the network checks")
    m = ap.add_argument_group("macOS source (without --base-image)")
    m.add_argument("--ipsw", type=Path, help="use this IPSW instead of downloading it")
    bi = ap.add_argument_group("base image (skips making the volumes)")
    bi.add_argument("--base-image", metavar="PATH|URL",
                    help="image from malum-install --out on a Mac; .gz and .xz are unpacked")
    bi.add_argument("--base-manifest", metavar="PATH|URL", help="its manifest (default: the image path + .json)")
    bi.add_argument("--keep-guids", action="store_true",
                    help="keep the base image's disk and partition GUIDs instead of new ones per drive")
    bi.add_argument("--boot-from-base", action="store_true",
                    help="reuse the base image's kernel, armstub, config.txt and device trees instead of "
                         "--kernel/--armstub/--config")
    b = ap.add_argument_group("boot files (without --base-image the kernel is built from this checkout and the IPSW)")
    b.add_argument("--console", choices=("rp1", "debug"),
                   help="new kernel: serial console on GPIO14/15 (rp1, the default) or the 3-pin debug connector")
    b.add_argument("--boot-args", help=f"new kernel: more XNU boot-args, e.g. pi5_pcie_gen=3 for an NVMe drive; they "
                                       f"are added to {build_kernel.DEFAULT_BOOT_ARGS}")
    b.add_argument("--mem-gb", type=int, choices=(3, 7, 15),
                   help="new kernel: always give macOS this many GiB of RAM instead of what the Pi finds at boot")
    b.add_argument("--kernel", type=Path, help="use this image from malum_pack.py instead of building one (with "
                                               "--base-image the default is build/work/kernel_2712_macos27.img)")
    b.add_argument("--armstub", type=Path, help=f"with --kernel or --base-image: {build_armstub.STUB}, with "
                   f"{build_armstub.NOTICES} next to it (default: build/work)")
    b.add_argument("--config", type=Path, default=DEFAULT_CONFIG, help="config.txt for BOOT")
    b.add_argument("--radio-firmware", type=Path, metavar="DIR",
                   help="take the Wi-Fi and Bluetooth firmware (" + ", ".join(radio_firmware.SOURCES) + ") from DIR "
                        "instead of downloading the files Raspberry Pi OS uses")
    b.add_argument("--no-radio-firmware", action="store_true", help="leave it out: no Wi-Fi and no Bluetooth")
    a = ap.add_argument_group("account and access (without --base-image)")
    a.add_argument("--account", help="create this administrator; the password is asked for")
    a.add_argument("--password-file", metavar="PATH", help="read the --account password from this file's "
                                                          "first line; - reads stdin")
    a.add_argument("--auto-login", action="store_true",
                   help="sign --account in at startup (stores a recoverable password on the drive)")
    a.add_argument("--ssh-key", type=Path, help="OpenSSH public key for --account; enables SSH")
    a.add_argument("--root-ssh-key", type=Path, help="OpenSSH public key for root; enables SSH")
    s = ap.add_argument_group("system settings (without --base-image)")
    s.add_argument("--hostname")
    s.add_argument("--timezone")
    s.add_argument("--ip", help="static en0 address, e.g. 10.0.2.250/24")
    s.add_argument("--ntp-server")
    s.add_argument("--no-ntp", action="store_true")
    s.add_argument("--metal-bundle", type=Path, help="use this MalumV3DMetal.bundle instead of the release's; a "
                                                     "kernel given with --kernel must trust its CDHashes")
    s.add_argument("--no-metal-bundle", action="store_true",
                   help="leave the graphics driver out; the desktop is then turned off on the drive")
    w = ap.add_argument_group("drive writes")
    w.add_argument("--skip-verify", action="store_true", help="skip reading the drive back after writing")
    w.add_argument("--keep-image", action="store_true", help="keep the work image after writing a drive")
    return ap


def validate(args) -> None:
    """Option checks that need nothing from the host. Raises usage errors (exit 2)."""
    if args.list_drives:
        args.command = "list-drives"
    args.interactive = sys.stdin.isatty() and not (args.non_interactive or args.json)
    if args.out and args.disk:
        raise usage("pick one target: --out or --disk")
    if args.disk:
        args.disk = install_drive.normalize(args.disk)
    if args.confirm_erase and args.confirm:
        raise usage("pass --confirm-erase or --confirm, not both")
    if (args.confirm_erase or args.confirm) and not args.disk:
        raise usage("--confirm-erase goes with --disk")
    if args.confirm_erase:
        args.confirm_erase = install_drive.normalize(args.confirm_erase)
    if (args.auto_login or args.ssh_key or args.password_file) and not args.account:
        raise usage("--auto-login, --ssh-key and --password-file need --account", "--account NAME")
    if args.account:
        try:
            macos_account.check_name(args.account)
        except ValueError as error:
            raise usage(str(error)) from None
    for key in (args.ssh_key, args.root_ssh_key):
        if key:
            public_key(key)
    if args.base_image:
        given = [f"--{k.replace('_', '-')}" for k in BUILD_ONLY if getattr(args, k)]
        if given:
            raise usage(f"{', '.join(given)} change what's inside APFS, which is finished in a base image. Pass them "
                        "when you build that", "malum-install --out base.img --size 28g ...")
    if args.radio_firmware and args.no_radio_firmware:
        raise usage("pass --radio-firmware or --no-radio-firmware, not both")
    if args.metal_bundle and args.no_metal_bundle:
        raise usage("pass --metal-bundle or --no-metal-bundle, not both")
    if args.boot_from_base and (args.radio_firmware or args.no_radio_firmware):
        raise usage("--boot-from-base keeps the base image's kernel, with or without radio firmware as it was built")
    if not args.base_image and (args.keep_guids or args.boot_from_base or args.base_manifest):
        raise usage("--keep-guids, --boot-from-base and --base-manifest go with --base-image")
    # Without a base image the kernel is built as well, unless one is given.
    args.build_kernel = not args.base_image and args.kernel is None
    if args.build_kernel and args.armstub:
        raise usage("--armstub goes with --kernel or --base-image")
    given = [f for f, v in (("--console", args.console), ("--boot-args", args.boot_args), ("--mem-gb", args.mem_gb)) if v is not None]
    if given and not args.build_kernel:
        raise usage(f"{' and '.join(given)} only work when this run builds the kernel; a finished kernel has its "
                    "console, boot-args and RAM size packed in")
    if "-s" in (args.boot_args or "").split():
        raise usage("--boot-args with -s boots single-user; the installer sets xART itself, so leave it out")
    args.console = args.console or "rp1"
    args.boot_args = build_kernel.merged_boot_args(args.boot_args)
    args.kernel, args.armstub = args.kernel or DEFAULT_KERNEL, args.armstub or DEFAULT_ARMSTUB
    if args.size is not None:
        size = parse_size(args.size)
        if size < min(MIN_OUT, install_drive.MIN_BYTES):
            raise usage("--size must be at least 24g", "--size 28g")
    clean_only = args.clean and not (args.out or args.disk)
    args.direct = not args.base_image and install_drive.host() != "darwin"
    if args.direct and args.command == "install" and not clean_only:
        if args.metal_bundle:
            raise usage("--metal-bundle needs a Mac, which can check its signature", "leave it out: the release's "
                        "graphics driver is used")
        if args.skip_verify or args.keep_image:
            raise usage("--skip-verify and --keep-image go with an image that is made first. Here macOS goes straight "
                        "to the drive, and what Apple published is always checked there")
        if args.size is not None and parse_size(args.size) < install_drive.MIN_BYTES:
            raise usage("--size must be at least 28g on Linux", "--size 28g")


# ---- checks shared by both flows ---------------------------------------------------------------

def check_host() -> str:
    """The Mac build host, Apple silicon or Intel: the command line tools, not root."""
    if platform.system() != "Darwin":
        raise InstallError("building the image needs a Mac", events.PREFLIGHT)
    if os.geteuid() == 0:
        raise InstallError("run as your own user; the installer asks for sudo when it needs it", events.PREFLIGHT)
    missing = [t for t in HOST_TOOLS if not Path(t).exists()]
    if missing or subprocess.run(["/usr/bin/xcode-select", "-p"], capture_output=True).returncode:
        raise InstallError(f"missing {', '.join(missing) or 'Xcode command line tools'}",
                           events.PREFLIGHT, "xcode-select --install")
    return platform.mac_ver()[0]


def host_label() -> str:
    if install_drive.host() == "darwin":
        return f"macOS {platform.mac_ver()[0]} ({platform.machine()})"
    return f"{platform.system()} {platform.release()} ({platform.machine()})"


def boot_args(kernel: bytes) -> str:
    found = re.search(rb"debug=0x14[ae] ", kernel)  # e: kernels up to v0.3.6
    if not found:
        raise InstallError("no boot-args in the kernel; is it from malum_pack.py?", events.PREFLIGHT)
    start = found.start()
    end = kernel.find(b"\0", start, start + 1024)
    return kernel[start:end].decode(errors="replace")


def kernel_bytes(path: Path) -> bytes:
    """The packed image, gunzipped if needed (the Pi 5 firmware accepts a gzip kernel)."""
    data = path.read_bytes()
    if data[:2] == b"\x1f\x8b":
        try:
            with gzip.open(path) as f:
                data = f.read(KERNEL_LIMIT + 1)
        except (OSError, EOFError, zlib.error) as error:
            raise InstallError(f"{path} is a damaged gzip file: {error}", events.PREFLIGHT, "--kernel PATH") from None
    return data


def compress(raw: bytes) -> bytes:
    """gzip, with pigz if it is installed (all cores; other bytes than gzip's, but the same file unpacked)."""
    pigz = shutil.which("pigz")
    if pigz:
        r = subprocess.run([pigz, "-9", "-n", "-T", "-c"], input=raw, capture_output=True)
        if r.returncode == 0:
            return r.stdout
    return gzip.compress(raw, mtime=0)


def check_kernel(path: Path) -> dict:
    if not path.is_file():
        raise InstallError(f"no kernel at {path}. Build it with malum_pack.py (docs/INSTALL.md, step 1) "
                           "and copy it here", events.PREFLIGHT, "--kernel PATH")
    data = kernel_bytes(path)
    if data[0x38:0x3C] != b"ARM\x64" or not 0x2000 < len(data) <= KERNEL_LIMIT:
        raise InstallError(f"{path} is not a kernel_2712 image from malum_pack.py", events.PREFLIGHT)
    args = boot_args(data)
    if "-s" in args.split():
        raise InstallError(f"{path} boots single-user (-s). The installer sets xART on the Mac; "
                           "repack without -s", events.PREFLIGHT)
    warnings = []
    if ROOT_MATCH_SYSTEM in data:
        warnings.append("this kernel was packed with --root-dev system, so it ignores root=PARTUUID= in "
                        "cmdline.txt and mounts the first System volume it finds. Repack without --root-dev "
                        "to boot the drive named on BOOT")
    if CARD_WRITES not in args.split():
        warnings.append(f"this kernel opens microSD cards read-only, so it only starts macOS from USB or NVMe. For a "
                        f"card, repack with {CARD_WRITES} in --extra-args")
    return {"path": str(path), "sha256": hashlib.sha256(path.read_bytes()).hexdigest(), "boot_args": args,
            "warnings": warnings}


def check_card(args, p) -> None:
    """macOS can't start from an SD card that its kernel opens read-only."""
    if not p.drive or p.drive.bus not in ("Secure Digital", "SD"):
        return
    if args.boot_from_base:
        words = ((p.manifest or {}).get("receipt") or {}).get("kernel", {}).get("boot_args", CARD_WRITES)
    else:
        words = args.boot_args if args.build_kernel else p.kernel["boot_args"]
    if CARD_WRITES not in words.split():
        raise InstallError(f"{p.drive.name} is an SD card, and this kernel was packed without {CARD_WRITES}. It would "
                           "open the card read-only, and macOS can't start from that. Pack the kernel again with "
                           f"{CARD_WRITES} in --extra-args", events.PREFLIGHT, f"--extra-args \"malum_pi5=1 {CARD_WRITES}\"")


def check_armstub(path: Path) -> None:
    notices = path.with_name(build_armstub.NOTICES)
    if not path.is_file() or not notices.is_file():
        raise InstallError(f"need {path} and {notices}. Build them with build_armstub.py (docs/INSTALL.md)",
                           events.PREFLIGHT, "--armstub PATH")
    try:
        build_armstub.validate_stub(path.read_bytes())
    except ValueError as error:
        raise InstallError(f"{path}: {error}", events.PREFLIGHT) from None
    if notices.read_bytes() != build_armstub.notices():
        raise InstallError(f"{notices} does not match this checkout's notices; rebuild the armstub from it",
                           events.PREFLIGHT)


def bundle_cdhashes(bundle: Path) -> list:
    binary = bundle / "Contents/MacOS" / bundle.stem
    if subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--all-architectures", str(bundle)]).returncode:
        raise InstallError(f"{bundle} doesn't pass codesign --verify", events.PREFLIGHT)
    found = []
    for arch in ("arm64", "arm64e"):
        r = subprocess.run(["/usr/bin/codesign", "-dvvv", "--arch", arch, str(binary)], capture_output=True, text=True)
        m = re.search(r"^CDHash=([0-9a-f]{40})$", r.stderr, re.M)
        if r.returncode or not m:
            raise InstallError(f"no {arch} code signature in {binary}", events.PREFLIGHT)
        found.append(m.group(1))
    return found


def check_trusts(kernel: Path, cdhashes: list) -> None:
    data = kernel_bytes(kernel)
    if not all(bytes.fromhex(h) in data for h in cdhashes):
        raise InstallError("the kernel's TrustCache lacks the Metal bundle's CDHashes. Repack with "
                           "--extra-bins <bundle executable> (core/kernel/README.md)", events.PREFLIGHT)


def read_password(args) -> str:
    try:
        if getattr(args, "password", None):  # already asked for by installer_ui
            return macos_account.check_password(args.password)
        if args.password_file:
            text = sys.stdin.readline() if args.password_file == "-" else Path(args.password_file).read_text()
            lines = text.splitlines()
            return macos_account.check_password(lines[0] if lines else "")
        if not getattr(args, "interactive", sys.stdin.isatty()):
            raise usage("--account needs a password and there's no terminal to ask on", "--password-file PATH")
        if isinstance(events.CURRENT, installer_ui.Screen):  # asks again after a slip
            return events.CURRENT.ask_password(args.account)
        first = getpass.getpass(f"Password for {args.account}: ")
        if first != getpass.getpass("Repeat it: "):
            raise usage("the passwords did not match")
        return macos_account.check_password(first)
    except (ValueError, OSError) as error:
        raise usage(f"password: {error}", "--password-file PATH") from None


def public_key(path: Path) -> str:
    try:
        key = Path(path).read_text().strip()
    except OSError as error:
        raise usage(f"can't read {path}: {error}") from None
    if "\n" in key or not key.startswith(("ssh-", "ecdsa-", "sk-")):
        raise usage(f"{path} is not a single OpenSSH public key")
    return " ".join(key.split()[:2])  # the comment isn't used: build_nvme_image.read_public_key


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
        raise usage("no target chosen. Nothing was changed", "--out FILE or --disk DISK")


# What macOS has started from on a Pi. A Mac shows a card in a USB reader as a USB drive, so this is said for all of those.
USB_START = ("the Pi may not start from this drive over USB. One Pi 5 started from a USB SSD with a custom image "
             "written by another tool. USB sticks are unverified. If you're only using USB to write an SD card or "
             "NVMe drive for the Pi's SD slot or PCIe adapter, this warning doesn't apply")


def confirm_erase(drive, args, rep) -> None:
    phrase = f"ERASE {drive.name}"
    if drive.bus not in ("SD", "Secure Digital"):
        rep.warning("drive", USB_START)
    if rep.pretty:
        rep.erase_box(drive)
    rep.say(f"\n{drive.label}\nPartitions now: {', '.join(drive.volumes) or 'none'}")
    rep.say(f"Everything on {drive.name} will be erased.")
    if args.confirm_erase is not None:
        if args.confirm_erase != drive.name:
            raise InstallError(f"--confirm-erase {args.confirm_erase} doesn't match --disk {drive.name}. "
                               "Nothing was changed", events.REFUSED, f"--confirm-erase {drive.name}")
        return
    if args.confirm is not None:
        if args.confirm != phrase:
            raise InstallError(f"--confirm must be exactly {phrase!r}. Nothing was changed", events.REFUSED,
                               f"--confirm-erase {drive.name}")
        return
    if not args.interactive:
        raise usage(f"erasing {drive.name} needs confirmation", f"--confirm-erase {drive.name}")
    answer = rep.read(f"Type {phrase} to continue, or press Return to cancel: ").strip()
    if answer:
        if answer != phrase:
            raise InstallError(f"cancelled, because that wasn't exactly {phrase}, with the capital letters. Nothing was "
                               "changed", events.REFUSED)
    else:
        raise InstallError("cancelled. Nothing was changed", events.REFUSED)


def ask_account(args, rep) -> None:
    """Nobody can sign in on a drive without an account, so a person at a terminal is asked for a name. The screens with
    the logo have done that already."""
    if args.account or args.root_ssh_key:
        return
    if args.dry_run or args.yes or not args.interactive:
        rep.warning("account", "no --account NAME, so nobody will be able to sign in on this drive")
        return
    while not args.account:
        name = rep.read("Account name, the one you sign in with [malum]: ").strip() or "malum"
        try:
            args.account = macos_account.check_name(name)
        except ValueError as error:
            rep.warning("account", f"That name doesn't work: {error}")


def ask_continue(args) -> None:
    if args.yes or not args.interactive:
        return
    if events.CURRENT.read("Continue? [y/N] ").strip().lower() not in ("y", "yes"):
        raise InstallError("cancelled. Nothing was changed", events.REFUSED)


def sudo_prefix(args) -> list:
    return [SUDO, "--"] if getattr(args, "interactive", True) else [SUDO, "-n", "--"]


def helper(args, script: str, root: bool = True) -> list:
    """The start of a command that runs one of our scripts, mostly as root, but no longer than this process."""
    return (sudo_prefix(args) if root else []) + [sys.executable, str(malum_paths.find("install_helper.py")), str(args.cache),
                               str(malum_paths.find(script))]


def check_sudo(args) -> str | None:
    """None if sudo can run now without a prompt; else why not."""
    sudo = shutil.which("sudo") or (SUDO if Path(SUDO).exists() else None)
    if not sudo:
        return "sudo is not installed"
    r = subprocess.run([sudo, "-n", "true"], capture_output=True, text=True)
    return None if r.returncode == 0 else "sudo needs a password"


def require_sudo(args) -> None:
    if args.interactive:
        return
    why = check_sudo(args)
    if why:
        raise InstallError(f"{why} and there's no terminal to ask on", events.PREFLIGHT,
                           "run `sudo -v` in a terminal first (it lasts a few minutes), or allow sudo without a "
                           "password for this user")


def build_command(args, image: Path, size: str, boot: Path, work: Path, private: Path | None) -> list:
    cmd = helper(args, "build_nvme_image.py") + [
        "--rootfs-dir", str(args.cache / "images"), "--out", str(image), "--size", size,
        "--tools-dir", str(work / "tools"), "--boot-dir", str(boot),
        "--receipt", str(work / "receipt.json"), "--require-group"]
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
    rep, firmware = events.CURRENT, args.cache / "firmware"
    if media.dtbs_cached(firmware):
        rep.skipped("dtbs", f"Device trees already verified in {firmware}")
        names = media.fetch_dtbs(firmware)
    else:
        rep.start("dtbs", f"Fetching {len(media.DTBS)} device trees into {firmware}")
        names = media.fetch_dtbs(firmware)
        rep.done("dtbs", f"Device trees fetched and verified: {', '.join(names)}")
    for name in names:
        shutil.copyfile(firmware / name, boot / name)
    try:
        build_armstub.verify_boot_files(boot, args.armstub.parent, args.armstub)
    except ValueError as error:
        raise InstallError(str(error), events.PREFLIGHT) from None
    return sorted(p.name for p in boot.iterdir())


def stage_radio(kernel: Path, args) -> str:
    """Put the Wi-Fi and Bluetooth firmware into the staged kernel. Returns "pinned", "kernel" (it already had
    some), "none" or "unavailable". A failed download only costs the radios; the install goes on."""
    rep = events.CURRENT
    if args.no_radio_firmware:
        rep.skipped("radio", "No Wi-Fi or Bluetooth firmware (--no-radio-firmware): both stay off")
        return "none"
    raw = kernel_bytes(kernel)
    try:
        have = radio_firmware.filled(raw)
        if all(have):
            rep.skipped("radio", "The kernel already carries Wi-Fi and Bluetooth firmware")
            return "kernel"
        if radio_firmware.find_slot(raw) is None:
            rep.warning("radio", "this kernel has no room for Wi-Fi and Bluetooth firmware, so both stay off. Pack "
                                 "it again with this version's malum_pack.py")
            return "unavailable"
        rep.start("radio", "Adding the Wi-Fi and Bluetooth firmware")
        source = args.radio_firmware.expanduser() if args.radio_firmware else \
            media.fetch_radio(args.cache / "firmware" / "radio")
        wifi = None if have[0] else radio_firmware.load_wifi_firmware(source)
        hcd = None if have[1] else radio_firmware.load_bluetooth_hcd(source / radio_firmware.BT_HCD_NAME, True)
        raw = radio_firmware.embed(raw, wifi, hcd)
    except media.MediaError as error:
        rep.warning("radio", f"{error}. Continuing without Wi-Fi and Bluetooth; run the same command again later "
                             "to add them, or pass --radio-firmware DIR")
        return "unavailable"
    except (OSError, ValueError) as error:
        raise InstallError(f"radio firmware: {error}", events.PREFLIGHT, "--no-radio-firmware") from None
    packed = kernel.read_bytes()[:2] == b"\x1f\x8b"
    kernel.write_bytes(compress(raw) if packed else raw)
    rep.done("radio", f"Wi-Fi and Bluetooth firmware added from {source}")
    return "pinned"


def target_record(p, image: Path) -> dict:
    """What the receipt says about the target. No folder: it would tell the account name to whoever gets the image."""
    if p.drive:
        return {"disk": p.drive.name, "model": p.drive.model, "size": p.drive.size}
    return {"file": image.name, "size": p.size}


def git_commit() -> str | None:
    archived = (HERE / "COMMIT").read_text().strip()  # filled in by git archive
    if re.fullmatch(r"[0-9a-f]{40}", archived):
        return archived
    r = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def sha256_text(text: str | bytes) -> str:
    return hashlib.sha256(text.encode() if isinstance(text, str) else text).hexdigest()


def inputs_for(args, mode: str, kernel: dict | None, size: int, base_digest: str | None = None,
               cdhashes: list = (), kernel_source: str | None = None) -> dict:
    """What a built image depends on. An image with equal inputs is reused instead of rebuilt."""
    code = CODE_FILES + (install_linux.CODE_FILES if mode == "direct" else ())
    files = {"code": sha256_text(b"".join(malum_paths.find(n).read_bytes() for n in code)),
             "cmdline_template": sha256_text((ROOT / "boards/raspberry-pi-5/config/cmdline.txt").read_bytes())}
    if kernel_source:
        files.update(kernel_source=kernel_source)
    elif kernel:
        files.update(kernel=kernel["sha256"], armstub=sha256_text(args.armstub.read_bytes()),
                     notices=sha256_text(args.armstub.with_name(build_armstub.NOTICES).read_bytes()))
    if kernel_source or kernel:
        files.update(config=sha256_text(args.config.read_bytes()), dtbs=media.DTBS,
                     radio="none" if args.no_radio_firmware else "pinned")
    if mode == "compose":
        return {"mode": mode, "size": size, "base": base_digest, "keep_guids": args.keep_guids,
                "boot_from_base": args.boot_from_base, **files}
    key = lambda p: sha256_text(public_key(p)) if p else None  # noqa: E731
    return {"mode": mode, "size": size, "release": media.BUILD, "ipsw": media.IPSW_DIGEST,
            "images": {n: d for n, d in media.IMAGES.values()},
            "options": {"account": args.account, "auto_login": args.auto_login, "ssh_user_key": key(args.ssh_key),
                        "ssh_root_key": key(args.root_ssh_key), "hostname": args.hostname,
                        "timezone": args.timezone, "ip": args.ip, "ntp_server": args.ntp_server,
                        "no_ntp": args.no_ntp, "metal_bundle_cdhashes": list(cdhashes)}, **files}


def protect_paths(args) -> list:
    """The files and directories whose drive must never be offered or erased."""
    paths = [args.cache]
    if args.ipsw:
        paths.append(args.ipsw.expanduser())
    for source in (args.base_image, args.base_manifest):
        if not source:
            continue
        if source.startswith("file://"):
            paths.append(Path(url2pathname(urlsplit(source).path)))
        elif not compose.is_url(source):
            paths.append(Path(source).expanduser())
    paths += [args.kernel.expanduser(), args.armstub.expanduser()]
    if args.radio_firmware:
        paths.append(args.radio_firmware.expanduser())
    if args.out:
        paths.append(args.out.expanduser())
    return paths


def pick_drive(args, protect: list):
    try:
        drives, refusals = install_drive.drives(protect)
    except install_drive.DriveError as error:
        raise InstallError(str(error), error.code) from None
    drive = next((d for d in drives if d.name == args.disk), None)
    if drive is None:
        why = dict(refusals).get(args.disk, "not connected")
        raise InstallError(f"{args.disk} can't be used: {why}. Nothing was changed", events.REFUSED,
                           "malum-install list-drives")
    return drive


def run_logged(cmd: list, log: Path, rep, step: str, verbose: bool, tag: str = "[NVME-IMG]", stopped=None) -> int:
    """Run a helper with its output in log; lines that start with tag become events. After Ctrl-C stopped() comes
    before the wait for the helper."""
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("w") as lf:
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        try:
            for line in proc.stdout:
                lf.write(line)
                lf.flush()
                if line.startswith(tag):
                    rep.info(step, line[len(tag):].strip())
                elif verbose and not rep.json:
                    sys.stderr.write(line)
        except KeyboardInterrupt:  # the helper got it too, and still has to detach its disk images
            if stopped:
                stopped()
            rep.stopping()
            with contextlib.suppress(subprocess.TimeoutExpired, ValueError, KeyboardInterrupt):
                lf.write(proc.communicate(timeout=60)[0] or "")
            raise
        return proc.wait()


def tail(path: Path, count: int = 12) -> str:
    try:
        return "\n".join(path.read_text(errors="replace").splitlines()[-count:])
    except OSError:
        return ""


def relay(cmd: list, rep, step: str, stopped=None) -> int:
    """Run a helper that writes a drive; with --json or the screens its events become ours. Returns its exit code. After
    Ctrl-C stopped() comes before the wait for the helper; any other end of this process ends the helper too."""
    ours = rep.json or rep.pretty
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE if ours else None, text=True, errors="replace")
    try:
        for line in proc.stdout or ():
            try:
                event = json.loads(line)
            except ValueError:
                event = None
            if isinstance(event, dict) and event.get("step") == "result":
                if event.get("exit_code"):
                    rep.failed(step, event.get("message", ""))
                continue
            rep.raw(line)
        return proc.wait()
    except KeyboardInterrupt:  # the helper got it too; it says what state the drive is in, so let it end first
        if stopped:
            stopped()
        if rep.pretty:
            rep.wait_for(proc)
        else:
            with contextlib.suppress(subprocess.TimeoutExpired, ValueError):
                proc.communicate(timeout=30)
        raise
    finally:
        if proc.stdout:
            proc.stdout.close()


def write_drive(args, rep, drive, image: Path) -> dict:
    work = args.cache / "work"
    result = work / "write-result.json"
    result.unlink(missing_ok=True)
    cmd = helper(args, "install_drive.py") + [
        "write", "--disk", drive.name, "--size", str(drive.size), "--fingerprint", drive.fingerprint,
        "--image", str(image), "--result", str(result)]
    for path in protect_paths(args):
        cmd += ["--protect", str(path)]
    if args.skip_verify:
        cmd.append("--skip-verify")
    if os.environ.get(install_drive.TEST_IMAGES_ENV) == "1":
        cmd.append("--test-disk-images")
    if rep.json or rep.pretty:
        cmd.append("--json")
    rep.start("write", f"Writing {drive.name}")
    rep.before_sudo("Writing the drive needs administrator rights.")
    code = relay(cmd, rep, "write")
    if code:
        known = code in events.KINDS and code not in (events.OK, events.ERROR)
        install_drive.check_access(drive.name, code if known else events.WRITE)
        raise InstallError(f"writing {drive.name} failed" + ("" if rep.json or rep.pretty else "; see above") +
                           ". Run the same command again; the built image is reused",
                           code if known else events.WRITE)
    written = json.loads(result.read_text())
    try:
        result.unlink()
    except OSError:
        pass
    rep.done("write", f"Wrote {written['bytes_written'] / 1e9:.1f} GB to {drive.name}" +
             (", read back and verified" if written["verified"] else " (no read-back)"), **written)
    return written


def remove_image(image: Path) -> None:
    for p in (image, compose.manifest_path(image), image.with_name(image.name + ".verified")):
        p.unlink(missing_ok=True)


def save_receipt(args, receipt: dict) -> Path:
    receipts = args.cache / "receipts"
    receipts.mkdir(parents=True, exist_ok=True)
    saved = receipts / (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + ".json")
    saved.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")
    return saved


# ---- install ---------------------------------------------------------------------------------

NO_DRIVER = "The drive gets no graphics driver, so the desktop is turned off on it"


class Plan:
    """What a run will do, resolved before anything changes."""

    def __init__(self) -> None:
        self.steps = []
        self.drive = None
        self.image = None
        self.size = 0
        self.reuse = None
        self.kernel = None
        self.kernel_source = None  # build_kernel.identity() when this run builds the kernel
        self.cdhashes = []
        self.fetch_plugin = False  # take the Metal plug-in from the release
        self.inputs = None
        self.manifest = None
        self.base_local = None


def prepare(args, rep, mode: str) -> Plan:
    """Preflight: host, boot files, target, reuse and free space. Changes nothing."""
    p = Plan()
    args.cache = args.cache.expanduser().resolve()
    if mode == "build":
        p.mac_version = check_host()
    elif mode == "direct":
        install_linux.check_host()
        # No cross toolchain needed (clang_tools.py). Set before build_kernel.identity(), which it is a part of.
        os.environ["MALUM_TOOLS"] = "clang"
    elif install_drive.host() not in ("darwin", "linux"):
        raise InstallError(f"{sys.platform} isn't supported; use Linux or macOS", events.PREFLIGHT)
    if not args.boot_from_base:
        if not args.build_kernel:
            p.kernel = check_kernel(args.kernel)
            check_armstub(args.armstub)
            for w in p.kernel["warnings"]:
                rep.warning("kernel", w)
        if not args.config.is_file():
            raise InstallError(f"no config.txt at {args.config}", events.PREFLIGHT, "--config PATH")
    if args.metal_bundle:
        p.cdhashes = bundle_cdhashes(args.metal_bundle)
        if not args.build_kernel:
            check_trusts(args.kernel, p.cdhashes)
    elif mode in MAKES_VOLUMES and not args.no_metal_bundle:
        data = b"" if args.build_kernel else kernel_bytes(args.kernel)
        if args.build_kernel or all(bytes.fromhex(h) in data for h in metal_plugin.CDHASHES):
            p.fetch_plugin, p.cdhashes = True, list(metal_plugin.CDHASHES)
        else:
            rep.warning("metal", "this kernel doesn't trust the release's Metal plug-in. " + NO_DRIVER)
    elif mode in MAKES_VOLUMES:
        rep.warning("metal", "--no-metal-bundle: " + NO_DRIVER)
    if args.build_kernel:
        p.kernel_source = build_kernel.identity(args.console, args.boot_args, p.cdhashes, args.mem_gb)
    if mode == "compose":
        msrc = compose.manifest_source(args.base_image, args.base_manifest)
        if compose.is_url(msrc):
            if not args.dry_run:
                p.manifest = compose.obtain_manifest(msrc, args.cache)
        else:
            p.manifest = compose.load_manifest(Path(msrc).expanduser())
    protect = protect_paths(args)
    if args.dry_run and not args.out and not args.disk:
        rep.info("target", "No drive or file given, so this is the plan for an image file. For a drive add --disk DISK "
                 "(malum-install list-drives)")
        args.out = args.cache / "malum.img"
    if install_drive.host() == "darwin" and (args.disk or args.interactive and not args.out):
        rep.before_question(install_drive.question_note())  # before the first diskutil, which makes macOS ask
    if not args.out and not args.disk:
        if not args.interactive:
            raise usage("pick a target", "--out FILE or --disk DISK (see malum-install list-drives)")
        if events.CURRENT.pretty:
            events.CURRENT.choose_drive(protect)
        else:
            choose_target(args, install_drive.drives(protect)[0])
        protect = protect_paths(args)
    if args.disk:
        if os.geteuid() == 0:
            raise InstallError("run as your own user; the installer asks for sudo to write the drive",
                               events.PREFLIGHT)
        p.drive = pick_drive(args, protect)
        install_drive.check_access(p.drive.name)  # now, not after the download and the build
        check_card(args, p)
        p.size = p.drive.size
        p.image = args.cache / "work" / f"{p.drive.name}.img"
    else:
        args.out = args.out.expanduser().resolve()
        if args.size:
            p.size = parse_size(args.size)
        elif mode == "compose":
            p.size = p.manifest["image"]["size"] if p.manifest else 0  # 0: not known until the manifest is read
        else:
            p.size = parse_size("28g" if mode == "direct" else "64g")
        p.image = args.out
    if mode == "compose" and p.manifest and p.size < p.manifest["image"]["size"]:
        raise InstallError(f"the target ({p.size / 1e9:.1f} GB) is smaller than the base image "
                           f"({p.manifest['image']['size'] / 1e9:.1f} GB)", events.REFUSED,
                           "build a smaller base on the Mac: --size 28g")
    if mode in MAKES_VOLUMES:
        ask_account(args, rep)
    if p.manifest or mode in MAKES_VOLUMES:
        p.inputs = inputs_for(args, mode, p.kernel, p.size, p.manifest["image"]["sha256"] if p.manifest else None,
                              p.cdhashes, p.kernel_source)
    if p.inputs and not args.rebuild:
        p.reuse = compose.reusable(p.image, p.inputs)
    if args.out and args.out.exists() and not p.reuse:
        raise InstallError(f"{args.out} exists and wasn't built by malum-install from these inputs. Remove it or "
                           "pick another path", events.REFUSED, "--out NEW_PATH")
    if (mode == "build" and not p.reuse) or p.drive:
        require_sudo(args)
    # Free space: the cache needs the downloads, the image's directory the image's allocated blocks.
    need_cache = 0
    if mode == "build" and not p.reuse:
        if not args.ipsw:
            need_cache += media.ipsw_left(args.cache)
        if not all((args.cache / "images" / n).is_file() for n, _ in media.IMAGES.values()):
            need_cache += SPACE_IMAGES
    if p.reuse:
        need_image = 0
    elif mode == "build":
        need_image = SPACE_BUILD
    elif mode == "direct":
        need_cache, need_image = install_linux.SPACE_CACHE, 0 if p.drive else install_linux.SPACE_IMAGE
    elif args.base_image and not compose.is_url(args.base_image) and not args.base_image.endswith((".gz", ".xz")) and \
            Path(args.base_image).expanduser().is_file():
        base = Path(args.base_image).expanduser()
        need_image = compose.allocated(base, 0, base.stat().st_size) + SPACE_COMPOSE_MIN
    else:  # a packed base or one from the internet: what it unpacks to isn't known, but the image has an end
        need_image = min(SPACE_BUILD, p.size + SPACE_COMPOSE_MIN) if p.size else SPACE_BUILD
    disks = {}
    for where, need in ((args.cache, need_cache), (p.image.parent, need_image)):
        existing = where
        while not existing.exists():
            existing = existing.parent
        free = shutil.disk_usage(existing).free
        key = os.stat(existing).st_dev
        disks[key] = (disks[key][0] + need if key in disks else need, free, existing)
    for need, free, existing in disks.values():
        if need and free < need:
            raise InstallError(f"{free / 1e9:.0f} GB free in {existing}; this run needs about {need / 1e9:.0f} GB "
                               "there", events.PREFLIGHT)
    return p


def radio_plan(args) -> str:
    if args.no_radio_firmware:
        return "Radio: no firmware, so Wi-Fi and Bluetooth stay off"
    source = args.radio_firmware or f"Raspberry Pi's repositories (cached in {args.cache / 'firmware' / 'radio'})"
    return f"Radio: put the Wi-Fi and Bluetooth firmware from {source} into the staged kernel"


def stay_awake() -> None:
    """A Mac left alone would go to sleep in the middle of the download. The display may still turn off."""
    if Path(CAFFEINATE).exists():
        subprocess.Popen([CAFFEINATE, "-i", "-w", str(os.getpid())], stdin=subprocess.DEVNULL)


def describe(args, p: Plan, mode: str) -> list:
    """(step, text) pairs for the plan."""
    steps = []
    image = p.image
    if mode == "direct":
        steps = [("macos", f"Reuse {image}: already made from the same inputs")] if p.reuse else \
            install_linux.describe(args, p)
        if not p.drive:
            steps.append(("hash", f"Hash the image and write its manifest {compose.manifest_path(image).name}"))
    elif mode == "build":
        ipsw = Path(args.ipsw).expanduser() if args.ipsw else media.ipsw_path(args.cache)
        if args.ipsw or ipsw.exists():
            get = f"use {ipsw}"
        elif ipsw.with_name(ipsw.name + ".part").exists():
            get = f"resume the download of {media.IPSW_URL} into {ipsw}"
        else:
            get = f"download {media.IPSW_URL} to {ipsw}"
        if p.reuse:
            steps.append(("build", f"Reuse {image}: already built from the same inputs"))
        else:
            steps += [
                ("ipsw", f"IPSW: {get} ({media.IPSW_BYTES / 1e9:.1f} GB) and check its SHA-256 and BuildManifest"),
                *([("kernel", "Kernel: read the kernelcache, DeviceTree and trust caches from the IPSW, translate the "
                              f"kernelcache, build the shim and drivers from this checkout, pack {build_kernel.KERNEL} "
                              f"(console {args.console}, boot-args \"{args.boot_args}\")")] if args.build_kernel else []),
                *([("metal", f"Metal: fetch {metal_plugin.URL} into {args.cache / 'metal'} and check its SHA-256")]
                  if p.fetch_plugin else []),
                ("images", f"Images: decrypt {', '.join(n for n, _ in media.IMAGES.values())} into "
                           f"{args.cache / 'images'} with /usr/bin/aea and check their pinned digests"),
                ("dtbs", f"DTBs: fetch {len(media.DTBS)} pinned device trees into {args.cache / 'firmware'}"),
                ("boot", ("BOOT: stage that kernel, " if args.build_kernel else
                          f"BOOT: stage kernel ({p.kernel['sha256'][:16]}..., boot-args \"{p.kernel['boot_args']}\"), ") +
                         f"{build_armstub.STUB}, notices, config.txt from {args.config} and the DTBs"),
                ("radio", radio_plan(args)),
                ("account", "Account: " + (f"{args.account}{' with automatic login' if args.auto_login else ''}"
                                           if args.account else "none") + "; SSH: " +
                 (" and ".join(x for x in (f"key for {args.account}" if args.ssh_key else "",
                                           "key for root" if args.root_ssh_key else "") if x) or "off")),
                ("build", f"Build {image} ({p.size / 1e9:.1f} GB, sparse) with sudo: set the xART role and group "
                          "System+Data on the Mac, write cmdline.txt root=PARTUUID=<APFS partition>"),
                ("hash", f"Hash the image and write its manifest {compose.manifest_path(image).name}"),
            ]
    else:
        src = args.base_image
        steps.append(("base", f"Base: {'download ' if compose.is_url(src) else ''}{src}, check its size, SHA-256 "
                              "(once), layout and xART role"))
        if p.reuse:
            steps.append(("compose", f"Reuse {image}: already composed from the same inputs"))
        else:
            if args.boot_from_base:
                steps.append(("boot", "BOOT: reuse the base image's kernel, armstub, config.txt and device trees"))
            else:
                steps += [("dtbs", f"DTBs: fetch {len(media.DTBS)} pinned device trees into "
                                   f"{args.cache / 'firmware'}"),
                          ("boot", f"BOOT: kernel ({p.kernel['sha256'][:16]}...), {build_armstub.STUB}, notices, "
                                   f"config.txt from {args.config} and the DTBs"),
                          ("radio", radio_plan(args))]
            size = f"{p.size / 1e9:.1f} GB" if p.size else "the base image's size"
            steps.append(("compose", f"Compose {image} ({size}, sparse): copy APFS, move iSC to the "
                                     "end, " + ("keep the base GUIDs" if args.keep_guids else "new disk and partition "
                                                "GUIDs") + ", write BOOT with cmdline.txt root=PARTUUID="))
    if p.drive and mode != "direct":
        steps.append(("write", f"Write: erase {p.drive.label}; write the image's data and partition tables, then "
                               f"{'skip the read-back' if args.skip_verify else 'read it back'}"))
    steps.append(("receipt", f"Receipt: {args.cache / 'receipts'}/<time>.json and BOOT/malum-install.json"))
    return steps


def missing_inputs(args, p: Plan, mode: str) -> list:
    """Flags a non-interactive run still needs, as (message, flag)."""
    if args.interactive:
        return []
    found = []
    if p.drive and args.confirm_erase is None and args.confirm is None:
        found.append((f"erasing {p.drive.name} needs confirmation", f"--confirm-erase {p.drive.name}"))
    if mode in MAKES_VOLUMES and args.account and not args.password_file and not p.reuse:
        found.append(("--account needs a password and there's no terminal to ask on", "--password-file PATH"))
    return found


def install(args, rep) -> int:
    mode = "compose" if args.base_image else "direct" if args.direct else "build"
    p = prepare(args, rep, mode)
    needs = missing_inputs(args, p, mode)
    if needs and not args.dry_run:
        raise usage(needs[0][0], needs[0][1])
    how = {"build": "building on the Mac", "direct": "straight from Apple", "compose": "from a base image"}[mode]
    rep.say(f"Malum installer on {host_label()}, {how}. Cache: {args.cache}")
    steps = describe(args, p, mode)
    if rep.pretty:
        rep.plan(args, p, mode)
    for i, (step, text) in enumerate(steps, 1):
        rep.planned(step, i, text)
    touches = [p.drive.name] if p.drive else []
    rep.say(f"Disks this run touches: {p.drive.name + ' (' + p.drive.model + ')' if p.drive else 'none; output is a file'}")
    if args.dry_run:
        extra = {}
        if mode == "build" and not p.reuse:
            cmd = build_command(args, p.image, str(p.size), args.cache / "work/boot", args.cache / "work",
                                args.cache / "work/private")
            rep.say("\nBuild command:\n  " + " ".join(shlex.quote(c) for c in cmd))
            extra["build_command"] = cmd
        for message, flag in needs:
            rep.warning("inputs", f"{message}: the real run needs {flag}")
        rep.result(events.OK, "Dry run: nothing was downloaded, built or written.", dry_run=True,
                   requires=[flag for _, flag in needs],
                   plan=[{"step": s, "message": t} for s, t in steps], touches=touches, target=str(p.image),
                   drive=p.drive.as_dict() if p.drive else None, reuse=bool(p.reuse), **extra)
        return events.OK
    if p.drive:
        confirm_erase(p.drive, args, rep)
    ask_continue(args)
    stay_awake()
    if mode == "build":
        receipt, image = build_flow(args, rep, p)
    elif mode == "direct":
        receipt, image = direct_flow(args, rep, p)
    else:
        receipt, image = compose_flow(args, rep, p)
    if p.drive and mode != "direct":
        with media.Lock(args.cache):
            receipt["write"] = write_drive(args, rep, p.drive, image)
        if not args.keep_image:
            remove_image(image)
    saved = save_receipt(args, receipt)
    root = receipt["layout"]["root_partuuid"]
    if p.drive:
        message = f"Done. {p.drive.name} is ready: put it in the Pi and power it on. Receipt: {saved}"
    else:
        message = (f"Done. {image} is a whole-disk image of {p.size / 1e9:.1f} GB, root PARTUUID={root}. "
                   f"Receipt: {saved}")
    rep.result(events.OK, message, target=str(image) if not p.drive else p.drive.name, receipt=str(saved),
               root_partuuid=root, reused=bool(p.reuse), manifest=None if p.drive else
               str(compose.manifest_path(image)))
    return events.OK


PRIVATE = re.compile(r"private\.[a-z0-9_]{8}")  # the same since v0.3.0
PRIVATE_FILES = ("account.plist", "kcpassword")


def remove_left_private(rep, work: Path) -> None:
    """Delete the account files that runs left behind when they were killed or lost their power.

    Only while the cache is locked: otherwise a folder can belong to a run that is still going. It takes the two files a
    run puts there and then the empty folder, never a whole tree, so nothing goes through a link or a mount."""
    for left in sorted(work.iterdir()):
        if not PRIVATE.fullmatch(left.name) or left.is_symlink() or not left.is_dir():
            continue
        try:
            try:
                left.rmdir()  # first, because it refuses a mount before anything in there is touched
            except OSError as error:
                if error.errno not in (errno.ENOTEMPTY, errno.EEXIST):
                    raise
                for name in PRIVATE_FILES:
                    (left / name).unlink(missing_ok=True)
                left.rmdir()
        except OSError as error:
            rep.warning("build", f"Couldn't remove {left} from an earlier run ({error.strerror}). It may hold the "
                                 "password you chose for the Pi, so please delete it yourself")
        else:
            rep.info("build", f"Removed the account files an earlier run left in {left}")


def build_flow(args, rep, p: Plan) -> tuple:
    work = args.cache / "work"
    image = p.image
    if p.reuse:
        rep.skipped("build", f"{image} was already built from the same inputs; reusing it"
                    + (" (its account password is the one given when it was built; --rebuild to change it)"
                       if args.account else ""))
        if compose.unhashed(p.reuse) and not p.drive:  # stopped while its checksum was taken
            finish_manifest(rep, image, p.reuse["receipt"], p)
        return p.reuse["receipt"], image
    secret = read_password(args) if args.account else None
    with media.Lock(args.cache):
        work.mkdir(parents=True, exist_ok=True)
        remove_left_private(rep, work)
        partial = image.with_name(image.name + ".malum-partial")
        for stale in (partial, *(([image]) if p.drive else [])):
            if stale.exists():
                rep.info("build", f"Removing the unfinished {stale}")
                remove_image(stale)
        private = work / f"private.{secrets.token_hex(4)}" if args.account else None

        def tidy() -> None:
            if private:
                shutil.rmtree(private, ignore_errors=True)

        atexit.register(tidy)  # a second signal can interrupt the first try
        try:
            if private:
                os.mkdir(private, 0o700)
                write_secrets(args, private, secret)
                secret = None
            media.STEP = "ipsw"
            rep.start("ipsw", "Checking the IPSW")
            ipsw = media.check_ipsw(Path(args.ipsw).expanduser().resolve()) if args.ipsw else \
                media.download_ipsw(args.cache)
            rep.done("ipsw", f"IPSW verified: {ipsw}")
            if p.fetch_plugin:
                media.STEP = "metal"
                rep.start("metal", "Checking the Metal plug-in")
                args.metal_bundle = media.fetch_plugin(args.cache / "metal")
                if bundle_cdhashes(args.metal_bundle) != p.cdhashes:
                    raise InstallError(f"{args.metal_bundle} doesn't have the pinned CDHashes", events.MEDIA)
                rep.done("metal", f"Metal plug-in verified: {args.metal_bundle}")
            if args.build_kernel:
                make_kernel(args, rep, p, ipsw, work / "kernel")
            media.STEP = "images"
            rep.start("images", "Checking the decrypted images")
            images = media.extract_images(ipsw, args.cache / "images")
            rep.done("images", f"{len(images)} images verified in {args.cache / 'images'}", images=images)
            receipt = {**stage(args, rep, p, work), "host_macos": p.mac_version, "mode": "build", "images": images}
            (work / "receipt.json").write_text(json.dumps(receipt, indent=2, sort_keys=True))
            cmd = build_command(args, partial, str(p.size), work / "boot", work, private)
            log = args.cache / "logs" / (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-build.log")
            rep.start("build", f"Building the disk image (about 5 minutes; log: {log}). sudo may ask for your "
                               "Mac password")
            rep.before_sudo("Building the image needs administrator rights on this Mac: it attaches and formats a disk "
                            "image. Your own drives aren't touched.")
            code = run_logged(cmd, log, rep, "build", args.verbose, stopped=tidy)
            if code:
                raise InstallError(f"the image build failed (exit {code}). Last lines of {log}:\n{tail(log)}",
                                   events.BUILD, "fix the cause in the log, then run the same command; finished "
                                   "downloads are reused")
            partial.replace(image)
        except KeyboardInterrupt:
            tidy()
            partial.unlink(missing_ok=True)
            raise
        finally:
            tidy()
            atexit.unregister(tidy)
        receipt = json.loads((work / "receipt.json").read_text())
        rep.done("build", f"Built {image}, root PARTUUID={receipt['layout']['root_partuuid']}")
        finish_manifest(rep, image, receipt, p)
    return receipt, image


def write_secrets(args, private: Path, secret: str) -> None:
    macos_account.write_private(private / "account.plist", plistlib.dumps(macos_account.record(args.account, secret)))
    if args.auto_login:
        macos_account.write_private(private / "kcpassword", macos_account.kcpassword(secret))


def stage(args, rep, p: Plan, work: Path) -> dict:
    """Put the BOOT files into work/boot; returns what every new image's receipt says."""
    media.STEP = "boot"
    rep.start("boot", "Staging BOOT and checking the device trees")
    boot_files = stage_boot(work / "boot", args)
    radio = stage_radio(work / "boot" / "kernel_2712.img", args)
    if radio == "unavailable":
        p.inputs["radio"] = radio  # so the next run builds again instead of reusing this image
    rep.done("boot", f"BOOT staged in {work / 'boot'}: {', '.join(boot_files)}")
    return {"format": 1, "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "malum_commit": git_commit(), "host": host_label(),
            "release": {"version": media.VERSION, "build": media.BUILD, "ipsw": media.IPSW_DIGEST},
            "kernel": {k: p.kernel[k] for k in ("sha256", "boot_args")},
            "staged_boot_files": boot_files, "radio_firmware": radio, "metal_bundle_cdhashes": p.cdhashes,
            "target": target_record(p, p.image),
            "options": {"account": args.account, "auto_login": args.auto_login,
                        "ssh_user_key": bool(args.ssh_key), "ssh_root_key": bool(args.root_ssh_key),
                        "hostname": args.hostname, "timezone": args.timezone, "ip": args.ip}}


def direct_flow(args, rep, p: Plan) -> tuple:
    """Linux: macOS goes from Apple straight to the drive or image file. A run that was interrupted goes on there."""
    work, image = args.cache / "work", p.image
    if p.reuse:
        rep.skipped("macos", f"{image} was already made from the same inputs; reusing it"
                    + (" (its account password is the one given then; --rebuild to change it)" if args.account else ""))
        if compose.unhashed(p.reuse):  # stopped while its checksum was taken
            finish_manifest(rep, image, p.reuse["receipt"], p)
        return p.reuse["receipt"], image
    secret = read_password(args) if args.account else None
    with media.Lock(args.cache):
        work.mkdir(parents=True, exist_ok=True)
        remove_left_private(rep, work)
        partial = image.with_name(image.name + ".malum-partial")
        if args.rebuild:
            install_linux.resume_file(args, p).unlink(missing_ok=True)
        private = work / f"private.{secrets.token_hex(4)}" if args.account else None

        def tidy() -> None:
            if private:
                shutil.rmtree(private, ignore_errors=True)

        result = work / "write-result.json"
        result.unlink(missing_ok=True)
        atexit.register(tidy)  # a second signal can interrupt the first try
        try:
            if private:
                os.mkdir(private, 0o700)
                write_secrets(args, private, secret)
                secret = None
            media.STEP = "parts"
            parts = install_linux.fetch_parts(args, rep)
            if p.fetch_plugin:
                media.STEP = "metal"
                rep.start("metal", "Checking the Metal plug-in")
                args.metal_bundle = media.fetch_plugin(args.cache / "metal")
                rep.done("metal", f"Metal plug-in verified: {args.metal_bundle}")
            if args.build_kernel:
                make_kernel(args, rep, p, parts, work / "kernel")
            receipt = {**stage(args, rep, p, work), "mode": "direct", "images": {
                name: digest for name, digest in media.IMAGES.values()}}
            spec = install_linux.write_spec(args, p, work, private, receipt, partial, protect_paths(args), public_key)
            cmd = helper(args, "linux_build.py", root=bool(p.drive)) + [str(spec), "--result", str(result)]
            if os.environ.get(install_drive.TEST_IMAGES_ENV) == "1":
                cmd.append("--test-disk-images")
            if rep.json or rep.pretty:
                cmd.append("--json")
            if p.drive:
                rep.before_sudo("Writing the drive needs administrator rights.")
            code = relay(cmd, rep, "macos", stopped=tidy)
            if code == events.INTERRUPTED:
                raise KeyboardInterrupt
            if code:
                known = code in events.KINDS and code not in (events.OK, events.ERROR)
                raise InstallError(f"{p.drive.name if p.drive else image.name} couldn't be finished"
                                   + ("" if rep.json or rep.pretty else "; see above") + ". Run the same command "
                                   "again; it goes on where it stopped", code if known else events.WRITE)
            receipt = json.loads(result.read_text())
            result.unlink()
        finally:
            tidy()
            atexit.unregister(tidy)
        if p.drive:
            rep.info("eject", f"{p.drive.name} is written and synced. Unplug it; Linux still shows the old partitions "
                     "until it's plugged in again.")
        else:
            partial.replace(image)
            finish_manifest(rep, image, receipt, p)
    return receipt, image


def make_kernel(args, rep, p: Plan, ipsw: Path, out: Path) -> None:
    """Build the kernel from this checkout into out and point args.kernel and args.armstub at it."""
    if not args.rebuild and build_kernel.finished(out, p.kernel_source):
        rep.skipped("kernel", f"The kernel in {out} was already built from the same sources")
    else:
        log = args.cache / "logs" / (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-kernel.log")
        rep.start("kernel", f"Building the kernel (about 2 minutes; log: {log})")
        cmd = [sys.executable, str(malum_paths.find("build_kernel.py")), str(ipsw), "--out-dir", str(out), "--console",
               args.console, "--boot-args", args.boot_args, "--cdhashes", ",".join(p.cdhashes),
               *(["--mem-gb", str(args.mem_gb)] if args.mem_gb else [])]
        if run_logged(cmd, log, rep, "kernel", args.verbose, "[KERNEL]"):
            raise InstallError(f"the kernel build failed. Last lines of {log}:\n{tail(log)}", events.BUILD)
    args.kernel, args.armstub = out / build_kernel.KERNEL, out / build_armstub.STUB
    p.kernel = check_kernel(args.kernel)
    check_armstub(args.armstub)
    check_trusts(args.kernel, p.cdhashes)
    rep.done("kernel", f"Kernel ready: sha256 {p.kernel['sha256'][:16]}..., boot-args \"{p.kernel['boot_args']}\"")


def finish_manifest(rep, image: Path, receipt: dict, p: Plan, digest: str | None = None) -> None:
    """--out images get a SHA-256 (they may travel to another machine as a base), unless digest already is it;
    drive work images only a stamp, since hashing a whole drive's worth of holes takes minutes."""
    media.STEP = "hash"
    if p.drive or not digest:  # also before hashing, so that the next run finds the image if this one is stopped
        compose.write_manifest(image, receipt, p.inputs, "unhashed:" + sha256_text(json.dumps(p.inputs,
                                                                                              sort_keys=True)))
    if p.drive:
        return
    rep.start("hash", f"Writing the manifest of {image.name}" if digest else f"Hashing {image.name}")
    m = compose.write_manifest(image, receipt, p.inputs, digest)
    rep.done("hash", f"Manifest {compose.manifest_path(image)}", sha256=m["image"]["sha256"])


def base_boot_files(base: Path) -> dict:
    lay = compose.layout(base)
    with base.open("rb") as f:
        try:
            files = fat32.read_files(f, lay["efi"]["first_lba"] * 512)
        except ValueError as error:
            raise InstallError(f"{base}: BOOT is damaged ({error})", events.MEDIA) from None
    for name in ("cmdline.txt", "malum-install.json"):
        files.pop(name, None)
    if not {"kernel_2712.img", "config.txt"} <= set(files):
        raise InstallError("the base image's BOOT has no kernel_2712.img or config.txt", events.MEDIA,
                           "--kernel/--armstub/--config instead of --boot-from-base")
    return files


def compose_flow(args, rep, p: Plan) -> tuple:
    work = args.cache / "work"
    image = p.image
    with media.Lock(args.cache):
        work.mkdir(parents=True, exist_ok=True)
        media.STEP = "base"
        rep.start("base", f"Checking the base image {args.base_image}")
        if p.reuse and not p.drive:
            rep.skipped("compose", f"{image} was already composed from the same inputs; reusing it")
            return p.reuse["receipt"], image
        # A packed base goes straight into the image that was asked for. For a drive it is unpacked into the cache
        # instead: nothing unchecked is written to a drive, and the next drive needs no unpacking.
        packed = compose.packed_only(args.base_image, p.manifest, args.cache) \
            if p.manifest and p.inputs and not p.drive and not args.boot_from_base else None
        if packed:
            base, manifest = None, p.manifest
            compose.check_receipt(packed, manifest)
            lay = compose.packed_layout(packed, manifest["image"]["size"])
            rep.done("base", f"Base image: {packed} ({lay['size'] / 1e9:.1f} GB unpacked); its SHA-256 is checked "
                             "while it is unpacked", sha256=manifest["image"]["sha256"])
        else:
            base, manifest = compose.obtain(args.base_image, args.base_manifest, args.cache)
            if p.manifest and manifest["image"] != p.manifest["image"]:
                raise InstallError("the base manifest changed while preparing", events.MEDIA)
            if p.inputs is None:
                p.inputs = inputs_for(args, "compose", p.kernel, p.size, manifest["image"]["sha256"])
                p.reuse = None if args.rebuild else compose.reusable(image, p.inputs)
                if args.out and args.out.exists() and not p.reuse:
                    raise InstallError(f"{args.out} exists and wasn't composed from these inputs", events.REFUSED)
            lay = compose.check_base(base, manifest)
            rep.done("base", f"Base image verified: {base} ({lay['size'] / 1e9:.1f} GB)",
                     sha256=manifest["image"]["sha256"])
        p.base_local = base
        if p.reuse:
            rep.skipped("compose", f"{image} was already composed from the same inputs; reusing it")
            return p.reuse["receipt"], image
        radio = "base image"
        if args.boot_from_base:
            files = base_boot_files(base)
            rep.done("boot", f"BOOT files from the base image: {', '.join(sorted(files))}")
        else:
            media.STEP = "boot"
            rep.start("boot", "Staging BOOT and checking the device trees")
            staged = stage_boot(work / "boot", args)
            radio = stage_radio(work / "boot" / "kernel_2712.img", args)
            if radio == "unavailable":
                p.inputs["radio"] = radio
            files = {n: (work / "boot" / n).read_bytes() for n in staged}
            rep.done("boot", f"BOOT staged: {', '.join(staged)}")
        base_receipt = manifest.get("receipt") or {}
        receipt = {"format": 1, "created": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
                   "malum_commit": git_commit(), "host": host_label(), "mode": "compose",
                   "base": {"sha256": manifest["image"]["sha256"], "size": manifest["image"]["size"],
                            **{k: base_receipt.get(k) for k in ("created", "malum_commit", "release", "options",
                                                                "host_macos", "images")}},
                   "kernel": {k: p.kernel[k] for k in ("sha256", "boot_args")} if p.kernel else
                   {"sha256": hashlib.sha256(files["kernel_2712.img"]).hexdigest(), "from": "base image"},
                   "staged_boot_files": sorted(files), "radio_firmware": radio,
                   "target": target_record(p, image),
                   "xart_role_set": True, "system_data_grouped": True, "keep_guids": args.keep_guids}
        partial = image.with_name(image.name + ".malum-partial")
        for stale in (partial, *(([image]) if p.drive else [])):
            if stale.exists():
                rep.info("compose", f"Removing the unfinished {stale}")
                remove_image(stale)
        media.STEP = "compose"
        rep.start("compose", f"Composing {image.name}")
        try:
            if packed:
                result = compose.compose_packed(packed, manifest, partial, p.size, files, receipt, args.keep_guids)
            else:
                result = compose.compose(base, partial, p.size, files, receipt, args.keep_guids,
                                         hashed=not p.drive)
        except (compose.ComposeError, ValueError, OSError) as error:
            remove_image(partial)
            raise InstallError(str(error), getattr(error, "code", events.BUILD)) from None
        partial.replace(image)
        rep.done("compose", f"Composed {image}, root PARTUUID={result['root_partuuid']}",
                 root_partuuid=result["root_partuuid"])
        finish_manifest(rep, image, receipt, p, result["sha256"])
    return receipt, image


# ---- list-drives, doctor, clean ----------------------------------------------------------------

def list_command(args, rep) -> int:
    args.cache = args.cache.expanduser().resolve()
    try:
        drives, refusals = install_drive.drives(protect_paths(args))
    except install_drive.DriveError as error:
        raise InstallError(str(error), error.code) from None
    for d in drives:
        rep.say(f"{d.label}  [{', '.join(d.volumes) or 'no partitions'}]")
    for name, why in refusals:
        rep.say(f"{name}: not offered ({why})")
    message = f"{len(drives)} drive(s) can be written." if drives else \
        "No drive can be written. Connect an SD card of 32 GB or more."
    rep.result(events.OK, message, drives=[d.as_dict() for d in drives],
               refused=[{"name": n, "reason": r} for n, r in refusals])
    return events.OK


def cache_state(cache: Path) -> dict:
    ipsw = media.ipsw_path(cache)
    part = ipsw.with_name(ipsw.name + ".part")
    state = {"path": str(cache), "exists": cache.exists(), "busy": media.Lock.busy(cache) if cache.exists() else False,
             "ipsw": "verified" if media.stamped(ipsw, media.IPSW_DIGEST) else "present, not verified yet"
             if ipsw.is_file() else f"partial, {part.stat().st_size / 1e9:.1f} GB" if part.is_file() else "missing",
             "images": {n: "verified" if media.stamped(cache / "images" / n, d) or
                        ((cache / "images" / n).is_file() and d is None) else
                        "present" if (cache / "images" / n).is_file() else "missing"
                        for n, d in media.IMAGES.values()},
             "dtbs": "verified" if media.dtbs_cached(cache / "firmware") else "missing",
             "partials": sorted(str(x.relative_to(cache)) for x in cache.glob("*/*.part")) if cache.exists() else [],
             "work_images": sorted(x.name for x in (cache / "work").glob("*.img")) if (cache / "work").is_dir()
             else [],
             "receipts": len(list((cache / "receipts").glob("*.json"))) if (cache / "receipts").is_dir() else 0}
    return state


def doctor(args, rep) -> int:
    args.cache = args.cache.expanduser().resolve()
    checks = []
    hostname = install_drive.host()
    can_build = platform.system() == "Darwin"
    caps = {"build": can_build or hostname == "linux", "compose": hostname in ("darwin", "linux"),
            "write_drives": hostname in ("darwin", "linux")}

    statuses = {"ok": "done", "warn": "warning", "fail": "failed", "skip": "skipped"}
    labels = {"ok": "ok  ", "warn": "warn", "fail": "FAIL", "skip": "skip"}

    def check(name: str, status: str, message: str, **data) -> None:
        checks.append({"name": name, "status": status, "message": message, **({"data": data} if data else {})})
        rep.emit(f"doctor.{name}", statuses[status], message, data=data or None)
        rep.say(f"{labels[status]}  {name:<9} {message}")

    rep.say(f"malum-install doctor on {host_label()}")
    what = ("can build images (Mac) and write drives" if can_build else
            "can make images and write drives" if hostname == "linux" else
            "can compose from a base image and write drives; building needs a Mac"
            if caps["compose"] else "not supported")
    check("host", "ok" if caps["compose"] else "fail", f"{host_label()}: {what}", **caps)
    py_ok = sys.version_info >= (3, 9)
    check("python", "ok" if py_ok else "fail", f"{platform.python_version()} at {sys.executable}"
          + ("" if py_ok else "; 3.9 or newer is needed"))
    mode = "compose" if args.base_image or not caps["build"] else "build" if can_build else "direct"
    if hostname == "darwin":
        missing = [t for t in HOST_TOOLS if not Path(t).exists()]
        clt = subprocess.run(["/usr/bin/xcode-select", "-p"], capture_output=True).returncode == 0
        if not clt:
            missing.append("Xcode command line tools (xcode-select --install)")
        bad = None if missing or mode != "build" else install_linux.probe_clang("/usr/bin/clang")
        check("tools", "fail" if bad else ("ok" if not missing else ("fail" if mode == "build" else "warn")),
              bad or ("all present" if not missing else f"missing {', '.join(missing)}"))
    elif mode == "direct":
        check("tools", *install_linux.tools_check())
    elif hostname == "linux":
        lsblk = shutil.which("lsblk")
        check("tools", "ok" if lsblk else "warn", "lsblk present (drives)" if lsblk else
              "lsblk missing: install util-linux to write drives (image files work without it)")
    why = check_sudo(args)
    check("sudo", "ok" if not why else "warn", "runs without a password" if not why else
          f"{why}. A --non-interactive run that writes a drive{' or builds' if can_build else ''} stops with exit "
          "3; run `sudo -v` first")
    state = cache_state(args.cache)
    target_dir = args.out.expanduser().resolve().parent if args.out else args.cache
    existing = args.cache
    while not existing.exists():
        existing = existing.parent
    free = shutil.disk_usage(existing).free
    need = 0
    if mode == "build":
        if not args.ipsw:
            need += media.ipsw_left(args.cache)
        if any(v == "missing" for v in state["images"].values()):
            need += SPACE_IMAGES
        need += SPACE_BUILD
    elif mode == "direct":
        need = install_linux.SPACE_CACHE + (install_linux.SPACE_IMAGE if args.out else 0)
    elif args.base_image and not compose.is_url(args.base_image) and not args.base_image.endswith((".gz", ".xz")) and \
            Path(args.base_image).expanduser().is_file():
        base = Path(args.base_image).expanduser()
        need = compose.allocated(base, 0, base.stat().st_size) + SPACE_COMPOSE_MIN  # the composed copy
    else:
        need = SPACE_BUILD
    check("space", "ok" if free >= need else "fail", f"{free / 1e9:.0f} GB free in {existing}; a {mode} run needs "
          f"about {need / 1e9:.0f} GB" + (f" (image goes to {target_dir})" if args.out else ""), free=free, need=need)
    if args.offline:
        check("network", "skip", "skipped (--offline)")
    else:
        urls = []
        if mode in MAKES_VOLUMES and state["ipsw"] != "verified":
            urls.append(media.IPSW_URL)
        if mode in MAKES_VOLUMES and any(v != "verified" for v in state["images"].values()):
            urls.append(WKMS_HOST)
        if state["dtbs"] != "verified" and not args.boot_from_base:
            urls.append(media.FIRMWARE_URL + "bcm2712-rpi-5-b.dtb")
        if args.base_image and compose.is_url(args.base_image) and not args.base_image.startswith("file://"):
            urls.append(args.base_image)
        bad = {u: r for u in urls for r in [media.reachable(u)] if r}
        if not urls:
            check("network", "ok", "nothing to download")
        else:
            check("network", "ok" if not bad else "fail", "reachable: " + ", ".join(u.split("/")[2] for u in urls)
                  if not bad else "; ".join(f"{u}: {r}" for u, r in bad.items()), urls=urls)
    check("cache", "warn" if state["busy"] else "ok",
          ("another malum-install is running on it; " if state["busy"] else "") +
          f"IPSW {state['ipsw']}; images " + ", ".join(f"{v}" for v in state["images"].values()) +
          f"; device trees {state['dtbs']}; {len(state['partials'])} partial downloads; "
          f"{len(state['work_images'])} work images", **state)
    if args.boot_from_base:
        check("boot", "skip", "BOOT files come from the base image (--boot-from-base)")
    elif mode in MAKES_VOLUMES and args.build_kernel:
        check("boot", "ok", "the run builds the kernel from this checkout and the IPSW; the armstub comes with it")
    else:
        try:
            kernel = check_kernel(args.kernel)
            check_armstub(args.armstub)
            if not args.config.is_file():
                raise InstallError(f"no config.txt at {args.config}", events.PREFLIGHT)
            check("boot", "warn" if kernel["warnings"] else "ok", f"kernel {kernel['sha256'][:16]}..., armstub and "
                  f"config.txt fine" + ("; " + kernel["warnings"][0] if kernel["warnings"] else ""),
                  kernel=kernel["path"], boot_args=kernel["boot_args"])
        except InstallError as error:
            check("boot", "fail", str(error) + (f" ({error.hint})" if error.hint else ""))
    if args.base_image:
        try:
            msrc = compose.manifest_source(args.base_image, args.base_manifest)
            if compose.is_url(msrc):
                check("base", "ok", f"manifest at {msrc}; checked on the first run")
            else:
                m = compose.load_manifest(Path(msrc).expanduser())
                local = Path(args.base_image).expanduser()
                status = "not present yet"
                if not compose.is_url(args.base_image) and local.suffix not in (".gz", ".xz"):
                    status = "verified" if media.stamped(local, m["image"]["sha256"]) else \
                        "present, checked on the first run" if local.is_file() else "missing"
                check("base", "fail" if status == "missing" else "ok",
                      f"{m['image']['size'] / 1e9:.1f} GB base, built {m.get('receipt', {}).get('created')} "
                      f"from {str(m.get('receipt', {}).get('malum_commit'))[:10]}; image {status}",
                      sha256=m["image"]["sha256"], size=m["image"]["size"])
        except compose.ComposeError as error:
            check("base", "fail", str(error))
    elif not caps["build"]:
        check("base", "warn", "no --base-image given; this machine can only install from one")
    drive_list, refusals = [], []
    try:
        found, refusals = install_drive.drives(protect_paths(args))
        drive_list = [d.as_dict() for d in found]
        check("drives", "ok", f"{len(found)} writable: {', '.join(d.name for d in found) or 'none'}; "
              f"{len(refusals)} refused")
        for d in found:
            rep.say(f"      allowed  {d.label}")
        for name, reason in refusals:
            rep.say(f"      refused  {name}: {reason}")
    except (install_drive.DriveError, OSError, ValueError) as error:
        check("drives", "warn", f"can't list drives: {error}")
    failed = [c["name"] for c in checks if c["status"] == "fail"]
    code = events.PREFLIGHT if failed else events.OK
    rep.result(code, f"{'Problems: ' + ', '.join(failed) if failed else 'Ready'} ({mode} mode)", checks=checks,
               capabilities=caps, drives=drive_list, refused=[{"name": n, "reason": r} for n, r in refusals])
    return code


def clean(args, rep, everything: bool) -> list:
    """Remove work files and partial downloads (and with everything, the downloads). Receipts stay."""
    cache = args.cache.expanduser().resolve()
    doomed = []
    if cache.is_dir():
        for sub in ("work", "logs"):
            if (cache / sub).is_dir() and not (cache / sub).is_symlink():
                doomed.append(cache / sub)
        for pattern in ("*/*.part", "*/*.malum-partial"):
            doomed += sorted(cache.glob(pattern))
        if everything:
            doomed += [cache / s for s in ("ipsw", "images", "firmware", "base")
                       if (cache / s).is_dir() and not (cache / s).is_symlink()]
    if args.out:
        partial = args.out.expanduser().resolve()
        partial = partial.with_name(partial.name + ".malum-partial")
        if partial.is_file():
            doomed.append(partial)
    doomed = [d for d in doomed if not any(parent in doomed for parent in d.parents)]
    if args.dry_run:
        for i, d in enumerate(doomed, 1):
            rep.planned("clean", i, f"would remove {d}")
        return [str(d) for d in doomed]
    with media.Lock(cache) if cache.is_dir() else _nothing():
        for d in doomed:
            if d.is_dir() and not d.is_symlink():
                shutil.rmtree(d)
            else:
                d.unlink(missing_ok=True)
            rep.info("clean", f"Removed {d}")
    return [str(d) for d in doomed]


class _nothing:
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


# ---- entry -----------------------------------------------------------------------------------

def guide(args, rep) -> None:
    """./malum-install alone in a terminal: installer_ui asks for the options."""
    def checked(options):
        options = copy.copy(options)  # validate fills in defaults, and run() calls it again
        validate(options)
        options.cache = options.cache.expanduser().resolve()
        return options

    rep.guide(lambda quiet: doctor(checked(args), quiet), lambda a: protect_paths(checked(a)))


def run(args, rep=None) -> int:
    rep = rep or events.CURRENT
    validate(args)
    if args.clean or args.command == "clean":
        removed = clean(args, rep, args.clean == "all")
        if args.command == "clean" or (args.command == "install" and not (args.out or args.disk)):
            rep.result(events.OK, f"{'Would remove' if args.dry_run else 'Removed'} {len(removed)} item(s) from "
                       f"{args.cache}.", removed=removed, dry_run=args.dry_run)
            return events.OK
    if args.command == "doctor":
        return doctor(args, rep)
    if args.command == "list-drives":
        return list_command(args, rep)
    return install(args, rep)


def handle_stops() -> None:
    """A closed window and kill end the installer like an error, so that it tidies up. Only the first one counts:
    closing a window can send two, and the second one would interrupt that."""
    def stop(number: int, _frame) -> None:
        for n in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
            signal.signal(n, lambda *_: None)  # not SIG_IGN, which helpers would inherit
        sys.exit(128 + number)

    signal.signal(signal.SIGTERM, stop)
    if signal.getsignal(signal.SIGHUP) != signal.SIG_IGN:  # nohup says to go on
        signal.signal(signal.SIGHUP, stop)


def main(argv: list | None = None) -> int:
    handle_stops()
    argv = sys.argv[1:] if argv is None else argv
    rep = events.set_reporter(events.Reporter("--json" in argv))
    try:
        args = build_parser().parse_args(argv)
        if installer_ui.wanted(args):
            rep = events.set_reporter(installer_ui.Screen(args))
            if not argv:
                guide(args, rep)
        return run(args, rep)
    except InstallError as error:
        rep.result(error.code, str(error), error.hint)
        return error.code
    except (media.MediaError, install_drive.DriveError, compose.ComposeError) as error:
        rep.result(error.code, str(error))
        return error.code
    except KeyboardInterrupt:
        rep.result(events.INTERRUPTED, "interrupted. Downloads resume on the next run")
        return events.INTERRUPTED
    except Exception as error:  # noqa: BLE001 - the contract promises a result line for every exit
        traceback.print_exc(file=rep.trace)
        rep.result(events.ERROR, f"unexpected error: {type(error).__name__}: {error}")
        return events.ERROR


if __name__ == "__main__":
    sys.exit(main())
