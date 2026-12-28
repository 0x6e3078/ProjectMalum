#!/usr/bin/env python3
"""Build a raw macOS 27 disk image for the Pi 5's NVMe SSD (run on a Mac, with sudo).

Layout (GPT): EFI; an APFS container holding the stock System volume copied block-for-block from the
decrypted OS image plus Data (volume-grouped with System), Preboot and VM volumes; and a 2 GiB iSC
container (iSCPreboot, xART, Hardware). Data is seeded from the System volume's Data template and set
up for headless use; the SystemOS and AppOS cryptexes are copied into Preboot/Cryptexes/{OS,App}.
The xART volume's role is written into the detached image (apfs_xart.py), so the Pi needs no
single-user pass. With --boot-dir the EFI partition becomes BOOT with a cmdline.txt naming the
APFS partition (root=PARTUUID=), and the image boots directly. malum_install.py drives this script.
"""
from __future__ import annotations

import argparse
import contextlib
import errno
import hashlib
import ipaddress
import json
import os
import platform
import plistlib
import re
import shutil
import signal
import subprocess
import sys
import time
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import malum_paths  # noqa: E402,F401
import apfs_xart
import fat32
import gpt
import macos_account

ROOTFS = Path(os.environ.get("MALUM_ROOTFS_DIR", "build/macos27-rootfs"))
OS_DMG, SYSTEMOS_DMG, APPOS_DMG = "141-12228-174.dmg", "141-12293-176.dmg", "141-12233-179.dmg"
APFS_GROW_SRC = Path(__file__).resolve().parents[3] / "core/installer/apfs_grow.c"
SCRIPTS = Path(__file__).resolve().parents[3] / "scripts"
ISC_TYPE = "69646961-6700-11AA-AA11-00306543ECAC"
ISC_BYTES = 2 << 30
ISC_VOLUMES = (("iSCPreboot", "b"), ("xART", None), ("Hardware", "h"))  # xART's role: apfs_xart.assign_xart
XART_ENTITLEMENT = "com.apple.private.apfs.xart"
XART_ROLE = 256
BUSY_SECONDS = 20
DETACH_TRIES = 20  # one second apart
STOPPED = []  # the signal, if one ended this
APFS_TYPE = "7C3457EF-0000-11AA-AA11-00306543ECAC"
EFI_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
CMDLINE_TEMPLATE = Path(__file__).resolve().parents[3] / "boards/raspberry-pi-5/config/cmdline.txt"
RECEIPT_NAME = "malum-install.json"
NO_INDEX = ".metadata_never_index"  # an empty file with this name keeps Spotlight from indexing a volume
# Where the kext keeps NVRAM variables (core/kext/nvram_store.hpp); zeros are an empty store.
NVRAM_STORE = "PI5NVRAM.BIN"
# Where the Metal bundle goes on the System volume. Metal looks in /Library/GPUBundles first and then here,
# but the sandbox of Safari's GPU process (com.apple.WebKit.GPU) lets it read /Library/GPUBundles and not map
# code from it. The bundle is found there, fails to load, and Metal doesn't try the next directory: Safari has
# no GPU, and CoreGraphics without one drops drop-shadowed icons and clipped button backgrounds.
# From here Safari does load the plug-in, so the bundle must fold QuartzCore's shader configuration in
# (mfrp_pipeline_config). Builds up to 174c422f don't: their first accelerated page compiles a shader for longer
# than WebKit waits and stays blank, which is worse than the missing icons.
METAL_BUNDLE_DIR = "System/Library/Extensions"
METAL_OVERRIDE_DIR = "Library/GPUBundles"  # on Data; a copy here hides the one above
TYPES_BUNDLE = Path(__file__).resolve().parents[3] / "boards/raspberry-pi-5/types/MalumTypes.bundle"
TYPES_DIR = "System/Library/CoreServices/CoreTypes.bundle/Contents/Library"
TYPES_NAME = "MalumTypes.bundle"
DISABLED_SERVICES = {"com.apple.WindowServer": True, "com.apple.DumpPanic": True}  # crash-loop without the GPU bundle
# Background daemons that keep the Pi's load average high and slow the desktop; coreduetd and dasd also
# flood the serial console with AppleVPKeyStore failures (no device keybag). mobileactivationd can't
# be listed: launchd ignores an override for the labels com.apple.jetsamproperties.Mac.plist marks
# DisableAllowed=false. It aborts on every launch only if the kext's NVRAM controller is off (docs/DAEMON-DIET.md).
# peakpowermanagerd (battery peak power) exits 1 without an ApplePPM service and launchd retries it every 30
# minutes; iomfb_fdr_loader (factory calibration of built-in Apple panels) exits 1 when it can't open one.
# lskdd (FairPlay streaming keys) exits 92 about 300 ms after every start and launchd starts it again 10 seconds
# later for as long as the system runs; each start makes a window drag hitch (issue #45, geerlingguy). It never gets
# as far as doing its job, so turning it off takes nothing away that worked. docs/DAEMON-DIET.md has the details.
# fairplayd (FairPlay) doesn't answer on a Pi, and Music waits for it forever at launch; turned off, Music gets an
# error and opens. Cosmo's fix, from Pectin. This entry is the only switch: take it out if the service comes to work.
IDLE_DAEMONS = ("com.apple.rapportd", "com.apple.icloud.searchpartyd", "com.apple.backupd", "com.apple.coreduetd",
                "com.apple.dasd", "com.apple.peakpowermanagerd", "com.apple.iomfb_fdr_loader",
                "com.apple.lskdd", "com.apple.fairplayd")
# The same for per-user agents, disabled for the first account (uid 501) before it's created. WallpaperAgent's
# extensions time out without a user keybag, so it only ever shows the fallback still. intelligenceplatformd
# runs into its own per-process memory limit during first-boot indexing and gets jetsammed.
# Measured by Sven Guenther on a Pi 5 desktop before disabling them (PR #33): imagent 408% CPU, axassetsd 181%,
# rapportd 137%. VTDecoderXPCService (250-325%) is an XPC service of VideoToolbox, not a launchd job; the
# Aerial video wallpaper started it (macos_account.WALLPAPER_INDEX picks a still image instead).
IDLE_AGENTS = ("com.apple.rapportd", "com.apple.duetexpertd", "com.apple.parsecd",
               "com.apple.accessibility.axassetsd", "com.apple.intelligenceflowd",
               "com.apple.intelligenceplatformd", "com.apple.imagent",
               "com.apple.ap.promotedcontentd", "com.apple.ap.adprivacyd",
               "com.apple.wallpaper.agent")
# Only with --disable-coreauth. coreauthd (both labels run it) used 88% CPU on Sven's Pi, but without it the
# desktop can't ask for an administrator password (System Settings, installers); sudo and SSH still work.
# Kept out of IDLE_* on purpose: malum-quiet.sh refuses authentication services.
COREAUTH_DAEMONS = ("com.apple.CoreAuthentication.daemon",)
COREAUTH_AGENTS = ("com.apple.CoreAuthentication.agent",)

# A macOS update or a Rapid Security Response (SplatEnabled) replaces the kernel and cryptexes Malum boots with,
# so neither may download or install itself, and System Settings gets no badge for them. The periodic check stays
# on: XProtect and Gatekeeper data (ConfigDataInstall) only arrive through it. AutomaticCheckEnabled isn't an
# option anyway, macOS 27 deletes it as a legacy default. DisableSoftwareUpdateNotifications only counts from a
# configuration profile, so an "update available" notification can still appear.
SOFTWARE_UPDATE = {"AutomaticDownload": False, "AutomaticallyInstallMacOSUpdates": False,
                   "CriticalUpdateInstall": False, "SplatEnabled": False,
                   "ConfigDataInstall": True, "DisableSoftwareUpdateBadging": True}


def stop_once(number: int, _frame) -> None:
    """Ctrl-C, or a closed window: the disk images are detached on the way out, and nothing interrupts that."""
    for n in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(n, signal.SIG_IGN)
    STOPPED.append(number)
    sys.exit(128 + number)


def handle_stops() -> None:
    signal.signal(signal.SIGINT, stop_once)
    signal.signal(signal.SIGTERM, stop_once)  # the installer is gone (install_helper.py)
    if signal.getsignal(signal.SIGHUP) != signal.SIG_IGN:  # nohup says to go on
        signal.signal(signal.SIGHUP, stop_once)


def run(*cmd: str) -> str:
    try:
        print("+", " ".join(cmd), flush=True)
    except OSError:  # whoever read this has gone; the images still have to be detached
        sys.stdout = open(os.devnull, "w")
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{cmd[0]} failed ({r.returncode}):\n{r.stdout}{r.stderr}")
    return r.stdout


def plist(*cmd: str) -> dict:
    r = subprocess.run(cmd, capture_output=True)
    if r.returncode:
        sys.exit(f"{' '.join(cmd)} failed ({r.returncode}):\n{r.stderr.decode(errors='replace')}")
    return plistlib.loads(r.stdout)


def attach(path: Path, *opts: str) -> list[dict]:
    return plist("hdiutil", "attach", "-plist", "-nobrowse", *opts, str(path))["system-entities"]


APFS_CONTAINER_HINT = "EF57347C-0000-11AA-AA11-00306543ECAC"  # synthesized container disks


def detach(*disks: str) -> None:
    """Every image gets its tries, whatever happens to the others or to this build. macOS can go on with a step for a
    while after its command was stopped (seen with resizeContainer), and an image that stays attached keeps its space
    until the next restart, even without its file."""
    failed, stop = [], None
    for disk in disks:
        tries = 0
        while True:
            try:
                if tries:
                    time.sleep(1)
                run("hdiutil", "detach", disk)
                break
            except SystemExit as error:
                if isinstance(error.code, int):  # stop_once, and that comes only once: this try doesn't count
                    stop = error
                    continue
                tries += 1
                if not os.path.exists(disk):  # gone all the same
                    break
                if tries == DETACH_TRIES:
                    failed.append(f"{disk} is still attached: {error.code}")
                    break
    if failed:
        sys.exit("\n".join(failed))
    if stop:
        raise stop


def whole_disk(entities: list[dict]) -> str:
    """The attached image's own disk, not a partition or the APFS container macOS synthesizes."""
    disks = [e["dev-entry"] for e in entities if e.get("content-hint") != APFS_CONTAINER_HINT]
    return min(disks, key=len)


def apfs_partition(disk: str) -> str:
    info = plist("diskutil", "list", "-plist", disk)["AllDisksAndPartitions"][0]
    if not info.get("Partitions"):
        container_for_store(disk)  # whole-disk APFS physical store, no partition map
        return disk
    parts = ["/dev/" + p["DeviceIdentifier"] for p in info.get("Partitions", []) if p.get("Content") == "Apple_APFS"]
    if len(parts) != 1:
        raise SystemExit(f"expected one Apple_APFS partition on {disk}, got {parts}")
    return parts[0]


def raw(dev: str) -> str:
    return dev.replace("/dev/disk", "/dev/rdisk")


def attached(image: Path, disk: str) -> bool:
    """Whether disk is the attached image file, and not something that got its number since. Not by the path: a file
    has more than one on macOS (/private/tmp, /System/Volumes/Data/Users), and realpath doesn't know all of them."""
    for i in plist("hdiutil", "info", "-plist")["images"]:
        if any(e.get("dev-entry") == disk for e in i.get("system-entities", [])):
            return os.path.samefile(i["image-path"], image)
    return False


def open_partition(target: str, image: Path, disk: str) -> int:
    """target, a partition of the attached image, for raw writing. macOS holds it for a moment longer than it says
    after an unmount, mostly less than 0.1 s. Only that is worth waiting for, and nothing has been written then."""
    began, waited, told = time.monotonic(), False, False
    while True:
        try:
            fd = os.open(raw(target), os.O_RDWR)
            break
        except OSError as error:
            if error.errno != errno.EBUSY:
                raise
        busy = time.monotonic() - began
        if busy >= BUSY_SECONDS:
            sys.exit(f"macOS kept the new image's partition {target} busy for {BUSY_SECONDS} seconds. Nothing was "
                     "written to it. Run the same command again")
        if busy >= 2 and not told:
            print(f"[NVME-IMG] macOS still holds the new image's partition; trying again for {BUSY_SECONDS} seconds",
                  flush=True)
            told = True
        waited = True
        time.sleep(0.1)
    try:
        if waited:  # it is open now, so it can't change any more
            print(f"{target} was busy for {time.monotonic() - began:.1f} s", flush=True)
            try:
                same = attached(image, disk)
            except Exception as error:  # noqa: BLE001 - whatever the reason, not knowing is not enough to write
                sys.exit(f"couldn't check that {disk} is still the new image ({error}). Nothing was written to it. "
                         "Run the same command again")
            if not same:
                sys.exit(f"{disk} is no longer the new image. Nothing was written to it. Run the same command again")
    except BaseException:  # a signal too: an open partition would keep the image attached
        os.close(fd)
        raise
    return fd


def container_for_store(store: str) -> dict:
    for c in plist("diskutil", "apfs", "list", "-plist")["Containers"]:
        if any("/dev/" + s["DeviceIdentifier"] == store for s in c["PhysicalStores"]):
            return c
    raise SystemExit(f"no APFS container on {store}")


def volume_with_role(container: dict, role: str) -> str | None:
    for v in container["Volumes"]:
        if role in v.get("Roles", []):
            return v["DeviceIdentifier"]
    return None


def mount(dev: str) -> Path:
    run("diskutil", "mount", dev)
    run("diskutil", "enableOwnership", dev)
    return Path(plist("diskutil", "info", "-plist", dev)["MountPoint"])


def build_apfs_grow(out: Path, xart_out: Path) -> Path:
    """Ad-hoc signed, so malum_pack.py --extra-bins can put the CDHash in the TrustCache. The second
    copy also claims the xART entitlement, honored because the TrustCache makes it a platform binary.
    Returns the one to run on this Mac: an Intel Mac can't run what goes to the Pi and gets a copy of its own."""
    run("clang", "-arch", "arm64", "-O2", "-o", str(out), str(APFS_GROW_SRC))
    run("codesign", "-s", "-", "-f", str(out))
    ents = out.with_suffix(".entitlements")
    ents.write_text('<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
                    '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
                    f'<plist version="1.0"><dict><key>{XART_ENTITLEMENT}</key><true/></dict></plist>\n')
    run("cp", str(out), str(xart_out))
    run("codesign", "-s", "-", "-f", "--entitlements", str(ents), str(xart_out))
    if platform.machine() == "arm64":
        return out
    host = out.with_name("apfs_grow_host")
    run("clang", "-arch", platform.machine(), "-O2", "-o", str(host), str(APFS_GROW_SRC))
    return host


def build_display_keep(out: Path) -> None:
    run("bash", str(SCRIPTS / "malum-display-keep.sh"), "--build", str(out))


def isc_partition(disk: str) -> str:
    parts = plist("diskutil", "list", "-plist", disk)["AllDisksAndPartitions"][0]["Partitions"]
    isc = ["/dev/" + p["DeviceIdentifier"] for p in parts if p.get("Content") in ("Apple_APFS_ISC", ISC_TYPE)]
    if len(isc) != 1:
        sys.exit(f"expected one iSC partition on {disk}, got {isc}")
    return isc[0]


def make_isc(disk: str) -> uuid.UUID:
    """Create iSCPreboot, xART and Hardware; returns the xART volume's UUID."""
    isc = isc_partition(disk)
    (name, role), *rest = ISC_VOLUMES
    run("newfs_apfs", "-v", name, "-R", role, isc)  # first volume formats the container
    container = "/dev/" + container_for_store(isc)["ContainerReference"]
    for name, role in rest:
        run("newfs_apfs", "-A", "-v", name, *(("-R", role) if role else ()), container)
    xart = [v for v in container_for_store(isc)["Volumes"] if v["Name"] == "xART" and not v.get("Roles")]
    if len(xart) != 1:
        sys.exit(f"expected one role-less xART volume on {isc}")
    return uuid.UUID(xart[0]["APFSVolumeUUID"])


def check_isc_roles(disk: str, xart_set: bool) -> str:
    """Require exactly iSCPreboot, xART and Hardware with their roles; returns the container."""
    c = container_for_store(isc_partition(disk))
    roles = sorted((v["Name"], tuple(v.get("Roles", []))) for v in c["Volumes"])
    want = sorted([("iSCPreboot", ("Preboot",)), ("Hardware", ("Hardware",)),
                   ("xART", ("xART",) if xart_set else ())])
    if roles != want:
        sys.exit(f"unexpected iSC volumes {roles}, expected {want}")
    return c["ContainerReference"]


def boot_command(template: str, root: str) -> str:
    """Bind cmdline.txt to the APFS partition. From Pectin (093ac1c) by Cosmo; used with permission."""
    roots = [word for word in template.split() if word.startswith("root=")]
    if (len(template.splitlines()) != 1 or "\0" in template or
            roots != ["root=PARTUUID={root_uuid}"] or template.count("{root_uuid}") != 1):
        raise ValueError("expected one line with a single root=PARTUUID={root_uuid} in boards/raspberry-pi-5/config/cmdline.txt")
    return template.strip().replace("{root_uuid}", str(uuid.UUID(root)).upper()) + "\n"


PERSONAL = ("account", "hostname", "timezone", "ip")


def boot_receipt(receipt: dict) -> bytes:
    """The receipt as it goes on BOOT, which every computer can read and which goes along with an image: without names,
    time zone and address. The whole one stays in the cache."""
    public = json.loads(json.dumps(receipt))
    for part in (public, public.get("base") or {}):
        for key in PERSONAL:
            (part.get("options") or {}).pop(key, None)
    return (json.dumps(public, indent=2, sort_keys=True) + "\n").encode()


def fill_boot(image: Path, boot_dir: Path, root_guid: str, receipt: dict | None) -> dict:
    """Write the boot files as FAT32 into the image's EFI partition; returns their SHA-256s.

    fat32.py does it, not macOS: its FAT driver gave two device trees the same short name (BCM271~1.DTB).
    """
    names = sorted(p.name for p in boot_dir.iterdir())
    if not {"kernel_2712.img", "config.txt"} <= set(names) or any(not (boot_dir / n).is_file() for n in names):
        sys.exit(f"{boot_dir} must hold regular files including kernel_2712.img and config.txt")
    if {"cmdline.txt", RECEIPT_NAME, NVRAM_STORE} & set(names):
        sys.exit(f"{boot_dir} must not contain cmdline.txt, {RECEIPT_NAME} or {NVRAM_STORE}; "
                 "they are written here")
    files = {name: (boot_dir / name).read_bytes() for name in names}
    files["cmdline.txt"] = boot_command(CMDLINE_TEMPLATE.read_text(), root_guid).encode()
    files[NO_INDEX] = b""
    hashes = {name: hashlib.sha256(data).hexdigest() for name, data in files.items()}
    if receipt is not None:
        receipt["boot_files"] = hashes
        files[RECEIPT_NAME] = boot_receipt(receipt)
    with image.open("r+b") as f:
        efi = [p for p in gpt.partitions(f) if p["type"] == EFI_TYPE]
        if len(efi) != 1:
            sys.exit(f"expected one EFI partition in {image} for BOOT, got {efi}")
        start = efi[0]["first_lba"] * gpt.SECTOR
        size = (efi[0]["last_lba"] + 1) * gpt.SECTOR - start
        fat32.write(f, start, size, files, "BOOT", int.from_bytes(uuid.UUID(efi[0]["guid"]).bytes[:4], "little"))
        f.flush()
        os.fsync(f.fileno())
        if fat32.read_files(f, start) != files:
            sys.exit(f"BOOT in {image} differs from {boot_dir} after writing")
    return hashes


def install_bundle(bundle: Path, system: Path, data: Path) -> None:
    """Copy the Metal bundle to the System volume (mounted read-write), where sandboxed processes can load it."""
    dest = system / METAL_BUNDLE_DIR / bundle.name
    for path in (dest, data / METAL_OVERRIDE_DIR / bundle.name):
        if path.exists() or path.is_symlink():
            sys.exit(f"{path} already exists")
    dest.parent.mkdir(parents=True, exist_ok=True)
    run("ditto", str(bundle), str(dest))
    run("chown", "-R", "0:0", str(dest))
    run("chmod", "-R", "u+rwX,go+rX,go-w", str(dest))
    run("codesign", "--verify", "--strict", "--all-architectures", str(dest))


def install_types_bundle(data: Path, *, create_dir: bool = False) -> bool:
    """The Raspberry Pi 5 picture for About This Mac. An install never fails because of it."""
    dest = data / TYPES_DIR / TYPES_NAME
    try:
        if create_dir:
            dest.parent.mkdir(parents=True, exist_ok=True)
        elif not dest.parent.is_dir():
            raise FileNotFoundError(f"no {dest.parent}")
        shutil.rmtree(dest, ignore_errors=True)
        shutil.copytree(TYPES_BUNDLE, dest, copy_function=shutil.copyfile)
        for path in (dest, *dest.rglob("*")):
            path.chmod(0o755 if path.is_dir() else 0o644)
            if os.geteuid() == 0:
                os.chown(path, 0, 0)
    except OSError as error:
        print(f"About This Mac keeps its usual picture: {error}", flush=True)
        return False
    return True


def group_system_data(grow: Path, system: str) -> bool:
    """Volume-group System (index 0) and Data (index 1); False if macOS refuses."""
    roles = []
    for idx in ("0", "1"):
        out = subprocess.run([str(grow), "getrole", system, idx], capture_output=True, text=True).stdout
        roles.append(int(m.group(1)) if (m := re.search(r"old_role=(\d+)", out)) else None)
    if roles != [1, 64]:
        print(f"[NVME-IMG] volume roles {roles}, expected [1, 64] (System, Data): not grouping", flush=True)
        return False
    r = subprocess.run([str(grow), "vgadd", system, "0", "1"], capture_output=True, text=True)
    print(r.stdout, end="", flush=True)
    return r.returncode == 0


def root_file(path: Path, content: bytes, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)
    macos_account.set_owner(path, 0, 0)
    path.chmod(mode)


DEFAULT_NTP_SERVER = "time.apple.com"


def validate_ntp_server(server: str) -> bool:
    if not server or len(server) > 253:
        return False
    if server.startswith(("-", ".")) or server.endswith(("-", ".")) or ".." in server:
        return False
    return bool(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.-]*", server))


def provision_data(data: Path, ssh_key: str | None, ip: ipaddress.IPv4Interface | None,
                   hostname: str | None = None, timezone: str | None = None,
                   ntp_server: str | None = None, enable_sshd: bool = False, graphics: bool = False,
                   disable_coreauth: bool = False, display_keep: Path | None = None) -> None:
    """graphics: a Metal bundle is installed, so WindowServer and DumpPanic stay enabled.
    enable_sshd: turn on sshd without a root key (the account's own key is installed elsewhere).
    disable_coreauth: also disable COREAUTH_DAEMONS / COREAUTH_AGENTS.
    display_keep: the program from build_display_keep."""
    launchd_db = data / "private/var/db/com.apple.xpc.launchd"
    disabled_path = launchd_db / "disabled.plist"
    disabled = plistlib.loads(disabled_path.read_bytes()) if disabled_path.exists() else {}
    if not graphics:
        disabled.update(DISABLED_SERVICES)
    disabled.update(dict.fromkeys(IDLE_DAEMONS + (COREAUTH_DAEMONS if disable_coreauth else ()), True))
    if ntp_server:
        disabled["com.apple.timed"] = False
    user_path = launchd_db / "disabled.501.plist"
    user_disabled = plistlib.loads(user_path.read_bytes()) if user_path.exists() else {}
    user_disabled.update(dict.fromkeys(IDLE_AGENTS + (COREAUTH_AGENTS if disable_coreauth else ()), True))
    root_file(user_path, plistlib.dumps(user_disabled))
    if ssh_key or enable_sshd:
        disabled["com.openssh.sshd"] = False
        root_file(data / "private/etc/ssh/sshd_config.d/000-malum.conf", b"UsePAM no\n")
    if ssh_key:
        ssh_dir = data / "private/var/root/.ssh"
        ssh_dir.mkdir(parents=True, exist_ok=True)
        macos_account.set_owner(ssh_dir, 0, 0)
        ssh_dir.chmod(0o700)
        root_file(ssh_dir / "authorized_keys", f"{ssh_key}\n".encode(), 0o600)
    root_file(disabled_path, plistlib.dumps(disabled))
    root_file(data / "Library/Preferences/com.apple.SoftwareUpdate.plist", plistlib.dumps(SOFTWARE_UPDATE))
    # Creates the en0 network service (DHCP) on first boot, as Setup Assistant would; a no-op once it exists
    script = "/usr/sbin/networksetup -detectnewhardware"
    if hostname:
        script += "".join(f"; /usr/sbin/scutil --set {key} {hostname}"
                          for key in ("ComputerName", "LocalHostName", "HostName"))
    if timezone:
        script += f"; /usr/sbin/systemsetup -settimezone {timezone}"
    if ntp_server:
        script += (f"; /usr/sbin/systemsetup -setnetworktimeserver {ntp_server}"
                   "; /usr/sbin/systemsetup -setusingnetworktime on")
    netsetup = {"Label": "local.malum.netsetup", "RunAtLoad": True, "ProgramArguments": ["/bin/sh", "-c", script]}
    root_file(data / "Library/LaunchDaemons/local.malum.netsetup.plist", plistlib.dumps(netsetup))
    if display_keep:
        # macOS forgets the Underscan slider without it (docs/OVERSCAN.md); the same files as malum-display-keep.sh
        keep_dir = data / "Library/Application Support/Malum"
        keep_dir.mkdir(parents=True, exist_ok=True)
        macos_account.set_owner(keep_dir, 0, 0)
        keep_dir.chmod(0o755)
        root_file(keep_dir / "malum-display-keep", display_keep.read_bytes(), 0o755)
        root_file(data / "Library/LaunchDaemons/local.malum.display-keep.plist",
                  (SCRIPTS / "local.malum.display-keep.plist").read_bytes())
    if ip:
        daemon = {"Label": "local.malum.en0", "RunAtLoad": True,
                  "ProgramArguments": ["/sbin/ifconfig", "en0", "inet", str(ip.ip), "netmask", str(ip.netmask), "alias"]}
        root_file(data / "Library/LaunchDaemons/local.malum.en0.plist", plistlib.dumps(daemon))


def copy_cryptex(dmg: Path, dest: Path) -> None:
    # Mounting is a step of its own: on a Pi, hdiutil says "no mountable file systems" about the larger one.
    disk = whole_disk(attach(dmg, "-readonly", "-nomount"))
    try:
        volumes = container_for_store(apfs_partition(disk))["Volumes"]
        if len(volumes) != 1:
            sys.exit(f"expected one volume in {dmg}, got {len(volumes)}")
        dev = "/dev/" + volumes[0]["DeviceIdentifier"]
        run("diskutil", "mount", "readOnly", dev)
        dest.mkdir(parents=True, exist_ok=True)
        run("ditto", plist("diskutil", "info", "-plist", dev)["MountPoint"], str(dest))
    finally:
        detach(disk)


def read_public_key(path: Path) -> str:
    """The key without its comment, which is usually the name of a person and of their computer."""
    key = path.read_text().strip()
    if "\n" in key or not key.startswith(("ssh-", "ecdsa-", "sk-")):
        sys.exit(f"{path} is not a single OpenSSH public key")
    return " ".join(key.split()[:2])


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--rootfs-dir", type=Path, default=ROOTFS, help="decrypted images from extract_ipsw.py")
    ap.add_argument("--out", type=Path, default=Path("build/work/malum-nvme.img"))
    ap.add_argument("--size", default="48g", help="image size (mkfile syntax); the SSD can be larger")
    ap.add_argument("--root-ssh-key", type=Path, help="OpenSSH public key for root login (enables sshd)")
    ap.add_argument("--hostname", default="malum", help="computer, local (Bonjour) and host name (default: malum)")
    ap.add_argument("--timezone", help="time zone, e.g. America/Chicago (default: Pacific)")
    ap.add_argument("--ntp-server", default=DEFAULT_NTP_SERVER,
                    help=f"NTP server for timed (default: {DEFAULT_NTP_SERVER})")
    ap.add_argument("--no-ntp", action="store_true", help="do not enable NTP/timed during first boot")
    ap.add_argument("--ip", type=ipaddress.IPv4Interface, help="static en0 address, e.g. 10.0.2.250/24")
    ap.add_argument("--tools-dir", type=Path, help="where apfs_grow and apfs_grow_xart go (default: next to --out)")
    ap.add_argument("--no-xart-role", action="store_true",
                    help="leave the xART role for a single-user pass on the Pi (the old flow)")
    ap.add_argument("--require-group", action="store_true", help="fail if System and Data can't be grouped")
    ap.add_argument("--boot-dir", type=Path,
                    help="files for the BOOT partition (kernel_2712.img, config.txt, armstub, DTBs); "
                         "cmdline.txt with root=PARTUUID= is written for this image")
    ap.add_argument("--account", type=Path, help="account record from malum_install.py (0600 plist)")
    ap.add_argument("--kcpassword", type=Path, help="automatic login for --account (from malum_install.py)")
    ap.add_argument("--user-ssh-key", type=Path, help="OpenSSH public key for --account (enables sshd)")
    ap.add_argument("--metal-bundle", type=Path, help="signed Metal bundle for /System/Library/Extensions")
    ap.add_argument("--disable-coreauth", action="store_true",
                    help="also disable CoreAuthentication (coreauthd); the desktop then can't ask for an "
                         "administrator password, sudo and SSH still work")
    ap.add_argument("--receipt", type=Path, help="JSON object to complete with the layout and copy to BOOT")
    return ap


def to_caller(*paths: Path) -> None:
    """What root made here belongs to whoever called sudo."""
    if os.environ.get("SUDO_UID"):
        for path in paths:
            os.chown(path, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))


def main() -> None:
    # Folders made on the volumes must open for every user: with umask 077, only root could read the dyld cache.
    # Files with secrets set their own mode, and mkfile makes the image 0600 under any umask.
    os.umask(0o022)
    made = []
    try:
        build(made)
    except BaseException as error:
        if not STOPPED:
            raise
        if not isinstance(error, SystemExit) or isinstance(error.code, str):
            with contextlib.suppress(OSError):  # whoever read this may be gone
                print(error, flush=True)
        for path in made:  # an unfinished image is of no use to the next run
            with contextlib.suppress(OSError):
                path.unlink()
        sys.exit(128 + STOPPED[0])


def build(made: list) -> None:
    """The file of the new image goes into made before it exists."""
    ap = build_parser()
    args = ap.parse_args()
    if sys.platform != "darwin" or os.geteuid() != 0:
        sys.exit("run on macOS with sudo")
    handle_stops()
    ssh_key = read_public_key(args.root_ssh_key) if args.root_ssh_key else None
    user_key = read_public_key(args.user_ssh_key) if args.user_ssh_key else None
    if (args.kcpassword or user_key) and not args.account:
        sys.exit("--kcpassword and --user-ssh-key need --account")
    if args.account:
        macos_account.load_record(args.account)
    if args.metal_bundle and not (args.metal_bundle / "Contents/MacOS").is_dir():
        sys.exit(f"{args.metal_bundle} is not a bundle")
    if args.hostname and not re.fullmatch(r"[A-Za-z0-9-]{1,63}", args.hostname):
        sys.exit("--hostname must be letters, digits and hyphens")
    if args.timezone and not re.fullmatch(r"[A-Za-z0-9_+-]+(/[A-Za-z0-9_+-]+)*", args.timezone):
        sys.exit("--timezone must be a zone name like America/Chicago")
    ntp_server = None if args.no_ntp else args.ntp_server
    if ntp_server is not None and not validate_ntp_server(ntp_server):
        sys.exit("--ntp-server must be a valid hostname or IPv4 address")
    if args.ip and args.ip.network.prefixlen == 32:
        sys.exit("--ip needs a prefix length, e.g. 10.0.2.250/24")
    for name in (OS_DMG, SYSTEMOS_DMG, APPOS_DMG):
        if not (args.rootfs_dir / name).is_file():
            sys.exit(f"missing {args.rootfs_dir / name}: run extract_ipsw.py --images --decrypt first")
    if args.out.exists():
        sys.exit(f"{args.out} exists; remove it first")
    receipt = json.loads(args.receipt.read_text()) if args.receipt else None
    if receipt is not None and not isinstance(receipt, dict):
        sys.exit(f"{args.receipt} must hold a JSON object")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    tools = args.tools_dir or args.out.parent
    tools.mkdir(parents=True, exist_ok=True)
    if args.tools_dir:  # at once: a build that is stopped must leave nothing that only root can remove
        to_caller(tools)
    grow = tools / "apfs_grow"
    grow_xart = tools / "apfs_grow_xart"
    host_grow = build_apfs_grow(grow, grow_xart)
    display_keep = tools / "malum-display-keep"
    build_display_keep(display_keep)
    # Block-copy the OS image's container (sealed System volume intact) into an APFS partition of the
    # same size followed by free space, which resizeContainer then grows into.
    os_ents = attach(args.rootfs_dir / OS_DMG, "-readonly", "-nomount")
    disk = None
    try:
        src = apfs_partition(whole_disk(os_ents))
        src_bytes = plist("diskutil", "info", "-plist", src)["TotalSize"]
        part_bytes = ((src_bytes + (1 << 20) - 1) & ~((1 << 20) - 1)) + (1 << 20)  # diskutil may round down
        made.append(args.out)
        run("mkfile", "-n", args.size, str(args.out))
        ents = attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
        disk = whole_disk(ents)
        run("diskutil", "partitionDisk", disk, "GPT", "APFS", "MalumTmp", f"{part_bytes}B", "Free Space", "Free", "R")
        target = apfs_partition(disk)
        if plist("diskutil", "info", "-plist", target)["TotalSize"] < src_bytes:
            sys.exit(f"partition {target} is smaller than the OS container ({src_bytes} B)")
        run("diskutil", "unmountDisk", "force", disk)
        fd = open_partition(target, args.out, disk)
        try:
            subprocess.run(["dd", f"if={raw(src)}", "bs=4m", "status=progress"], stdout=fd, check=True)
        finally:
            os.close(fd)
    finally:
        detach(*([disk] if disk else []), whole_disk(os_ents))
    with args.out.open("r+b") as f:  # apfs_boot_util aborts mount-phase-1 without an iSC container
        isc_first, isc_last = gpt.add_partition(f, ISC_BYTES, ISC_TYPE, "iSC")

    ents = attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
    disk = whole_disk(ents)
    try:
        store = apfs_partition(disk)
        run("diskutil", "apfs", "resizeContainer", store, "0")
        xart_volume = make_isc(disk)
        c = container_for_store(store)
        cref = c["ContainerReference"]
        system = volume_with_role(c, "System")
        if not system:
            sys.exit("no System-role volume in the OS image's container")
        # The restore image's System volume isn't in a volume group, so diskutil refuses -groupWith.
        for role, name in (("D", "Data"), ("B", "Preboot"), ("V", "VM")):
            if not volume_with_role(container_for_store(store), name):
                run("diskutil", "apfs", "addVolume", cref, "APFS", name, "-role", role, "-nomount")
        c = container_for_store(store)

        sys_mnt = mount(system)
        data_mnt = mount(volume_with_role(c, "Data"))
        run("ditto", str(sys_mnt / "System/Library/Templates/Data"), str(data_mnt))
        provision_data(data_mnt, ssh_key, args.ip, args.hostname, args.timezone, ntp_server,
                       enable_sshd=bool(user_key), graphics=bool(args.metal_bundle),
                       disable_coreauth=args.disable_coreauth, display_keep=display_keep)
        if args.account:
            name = macos_account.install(data_mnt, sys_mnt, args.account, args.kcpassword, user_key)
            print(f"[NVME-IMG] created administrator {name} (uid {macos_account.UID})", flush=True)
        # Malum's PAC rewriting fails cc_fips_test's integrity check, and launchd panics on that.
        run("mount", "-uw", str(sys_mnt))
        if args.metal_bundle:
            install_bundle(args.metal_bundle, sys_mnt, data_mnt)
            install_types_bundle(data_mnt, create_dir=True)
        fips = sys_mnt / "usr/libexec/cc_fips_test"
        run("mv", str(fips), f"{fips}.orig")
        run("cp", str(sys_mnt / "usr/bin/true"), str(fips))
        run("cp", str(grow), str(sys_mnt / "usr/libexec/apfs_grow"))
        run("cp", str(grow_xart), str(sys_mnt / "usr/libexec/apfs_grow_xart"))
        preboot = mount(volume_with_role(c, "Preboot"))
        copy_cryptex(args.rootfs_dir / SYSTEMOS_DMG, preboot / "Cryptexes/OS")
        copy_cryptex(args.rootfs_dir / APPOS_DMG, preboot / "Cryptexes/App")
        grouped = group_system_data(host_grow, system)
        print(run("diskutil", "apfs", "list", cref), flush=True)
    finally:
        try:
            run("diskutil", "unmountDisk", "force", disk)
        finally:
            detach(disk)
    if not grouped and args.require_group:
        sys.exit("System and Data are not volume-grouped; this image needs a single-user pass (see README)")

    xart_set = not args.no_xart_role
    if xart_set:
        copies = apfs_xart.assign_xart(args.out, xart_volume, isc_first * gpt.SECTOR,
                                       (isc_last - isc_first + 1) * gpt.SECTOR)
        print(f"[NVME-IMG] xART role set in {copies} superblock copies of volume {xart_volume}", flush=True)

    ents = attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
    disk = whole_disk(ents)
    try:
        isc_ref = check_isc_roles(disk, xart_set)
        run("diskutil", "verifyVolume", isc_ref)
        run("diskutil", "verifyVolume", container_for_store(apfs_partition(disk))["ContainerReference"])
        root_guid = plist("diskutil", "info", "-plist", apfs_partition(disk))["DiskUUID"]
    finally:
        detach(disk)

    if receipt is not None and args.boot_dir:
        with args.out.open("rb") as f:
            receipt["layout"] = {"disk_guid": gpt.disk_guid(f), "partitions": gpt.partitions(f),
                                 "root_partuuid": str(uuid.UUID(root_guid)).upper()}
        receipt["xart_role_set"] = xart_set
        receipt["system_data_grouped"] = grouped
    if args.boot_dir:
        fill_boot(args.out, args.boot_dir, root_guid, receipt)

    with args.out.open("rb") as f:
        table = gpt.partitions(f)
    if [p["type"] for p in table] != [EFI_TYPE, APFS_TYPE, ISC_TYPE]:
        sys.exit(f"unexpected partition table {table}")
    if table[1]["guid"] != str(uuid.UUID(root_guid)).upper():
        sys.exit("the APFS partition GUID changed after BOOT was written")
    if receipt is not None:
        args.receipt.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")
    to_caller(args.out, grow, grow_xart, grow.with_suffix(".entitlements"), *([host_grow] if host_grow != grow else []),
              *([args.receipt] if args.receipt else []))
    print(f"[NVME-IMG] {args.out}, {grow} and {grow_xart} ready")
    if args.boot_dir:
        print(f"[NVME-IMG] BOOT holds the boot files and cmdline.txt root=PARTUUID={str(uuid.UUID(root_guid)).upper()}")
    if xart_set and grouped:
        print("[NVME-IMG] xART role set and System+Data grouped: no single-user pass needed")
        return
    print("[NVME-IMG] First boot needs one single-user pass; see README:")
    if not xart_set:
        print(f"[NVME-IMG]   apfs_grow_xart setrole <iSC-volume> 1 {XART_ROLE}")
    if not grouped:
        print("[NVME-IMG]   apfs_grow vgadd <System-volume> 0 1")


if __name__ == "__main__":
    main()
