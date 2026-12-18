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
import hashlib
import ipaddress
import json
import os
import plistlib
import re
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

import apfs_xart
import gpt
import macos_account

ROOTFS = Path(os.environ.get("MALUM_ROOTFS_DIR", "build/macos27-rootfs"))
OS_DMG, SYSTEMOS_DMG, APPOS_DMG = "141-12228-174.dmg", "141-12293-176.dmg", "141-12233-179.dmg"
APFS_GROW_SRC = Path(__file__).with_name("apfs_grow.c")
ISC_TYPE = "69646961-6700-11AA-AA11-00306543ECAC"
ISC_BYTES = 2 << 30
ISC_VOLUMES = (("iSCPreboot", "b"), ("xART", None), ("Hardware", "h"))  # xART's role: apfs_xart.assign_xart
XART_ENTITLEMENT = "com.apple.private.apfs.xart"
XART_ROLE = 256
APFS_TYPE = "7C3457EF-0000-11AA-AA11-00306543ECAC"
EFI_TYPE = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"
CMDLINE_TEMPLATE = Path(__file__).resolve().parents[1] / "config/cmdline.txt"
RECEIPT_NAME = "malum-install.json"
DISABLED_SERVICES = {"com.apple.WindowServer": True, "com.apple.DumpPanic": True}  # crash-loop without the GPU bundle
# Background daemons that keep the Pi's load average high and starve malum_gpud; coreduetd and dasd also
# flood the serial console with AppleVPKeyStore failures (no device keybag). mobileactivationd can never work
# here: with no SEP there is no OS identity certificate, so it aborts on every XPC request that launches it
# (a crash report each time, 20+ per boot). Disabled, its clients get an immediate error instead.
IDLE_DAEMONS = ("com.apple.rapportd", "com.apple.icloud.searchpartyd", "com.apple.backupd", "com.apple.coreduetd",
                "com.apple.dasd", "com.apple.mobileactivationd")
# The same for per-user agents, disabled for the first account (uid 501) before it's created. WallpaperAgent's
# extensions time out without a user keybag, so it only ever shows the fallback still. intelligenceplatformd
# runs into its own per-process memory limit during first-boot indexing and gets jetsammed.
IDLE_AGENTS = ("com.apple.rapportd", "com.apple.duetexpertd", "com.apple.parsecd",
               "com.apple.accessibility.axassetsd", "com.apple.intelligenceflowd",
               "com.apple.intelligenceplatformd", "com.apple.imagent",
               "com.apple.ap.promotedcontentd", "com.apple.ap.adprivacyd",
               "com.apple.wallpaper.agent")


def run(*cmd: str) -> str:
    print("+", " ".join(cmd), flush=True)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{cmd[0]} failed ({r.returncode}):\n{r.stdout}{r.stderr}")
    return r.stdout


def plist(*cmd: str) -> dict:
    return plistlib.loads(subprocess.run(cmd, check=True, capture_output=True).stdout)


def attach(path: Path, *opts: str) -> list[dict]:
    return plist("hdiutil", "attach", "-plist", "-nobrowse", *opts, str(path))["system-entities"]


APFS_CONTAINER_HINT = "EF57347C-0000-11AA-AA11-00306543ECAC"  # synthesized container disks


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


def build_apfs_grow(out: Path, xart_out: Path) -> None:
    """Ad-hoc signed, so malum_pack.py --extra-bins can put the CDHash in the TrustCache. The second
    copy also claims the xART entitlement, honored because the TrustCache makes it a platform binary."""
    run("clang", "-arch", "arm64", "-O2", "-o", str(out), str(APFS_GROW_SRC))
    run("codesign", "-s", "-", "-f", str(out))
    ents = out.with_suffix(".entitlements")
    ents.write_text('<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
                    '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n'
                    f'<plist version="1.0"><dict><key>{XART_ENTITLEMENT}</key><true/></dict></plist>\n')
    run("cp", str(out), str(xart_out))
    run("codesign", "-s", "-", "-f", "--entitlements", str(ents), str(xart_out))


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
        raise ValueError("expected one line with a single root=PARTUUID={root_uuid} in config/cmdline.txt")
    return template.strip().replace("{root_uuid}", str(uuid.UUID(root)).upper()) + "\n"


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def fill_boot(boot_dev: str, boot_dir: Path, root_guid: str, receipt: dict | None) -> dict:
    """Format the EFI partition as FAT32 BOOT and copy the boot files; returns their SHA-256s."""
    names = sorted(p.name for p in boot_dir.iterdir())
    if not {"kernel_2712.img", "config.txt"} <= set(names) or any(not (boot_dir / n).is_file() for n in names):
        sys.exit(f"{boot_dir} must hold regular files including kernel_2712.img and config.txt")
    if "cmdline.txt" in names or RECEIPT_NAME in names:
        sys.exit(f"{boot_dir} must not contain cmdline.txt or {RECEIPT_NAME}; they are written here")
    run("newfs_msdos", "-F", "32", "-v", "BOOT", raw(boot_dev))
    mnt = Path(tempfile.mkdtemp(prefix="malum-boot."))
    try:
        # diskutil, not mount -t msdos: newer macOS ships FAT as an FSKit module and the old kext fails to load.
        run("diskutil", "mount", "-mountOptions", "nobrowse", "-mountPoint", str(mnt), boot_dev)
        try:
            for name in names:
                run("cp", "-X", str(boot_dir / name), str(mnt / name))
            (mnt / "cmdline.txt").write_text(boot_command(CMDLINE_TEMPLATE.read_text(), root_guid))
            files = {name: sha256(mnt / name) for name in names + ["cmdline.txt"]}
            if receipt is not None:
                receipt["boot_files"] = files
                (mnt / RECEIPT_NAME).write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")
            for name in names:
                if files[name] != sha256(boot_dir / name):
                    sys.exit(f"BOOT/{name} differs from {boot_dir / name} after copying")
        finally:
            run("diskutil", "unmount", str(mnt))
    finally:
        mnt.rmdir()
    return files


def install_bundle(bundle: Path, data: Path) -> None:
    dest = data / "Library/GPUBundles" / bundle.name
    if dest.exists():
        sys.exit(f"{dest} already exists")
    dest.parent.mkdir(parents=True, exist_ok=True)
    run("ditto", str(bundle), str(dest))
    run("chown", "-R", "0:0", str(dest))
    run("chmod", "-R", "u+rwX,go+rX,go-w", str(dest))
    run("codesign", "--verify", "--strict", "--all-architectures", str(dest))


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
    os.chown(path, 0, 0)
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
                   ntp_server: str | None = None, enable_sshd: bool = False, graphics: bool = False) -> None:
    """graphics: a Metal bundle is installed, so WindowServer and DumpPanic stay enabled.
    enable_sshd: turn on sshd without a root key (the account's own key is installed elsewhere)."""
    launchd_db = data / "private/var/db/com.apple.xpc.launchd"
    disabled_path = launchd_db / "disabled.plist"
    disabled = plistlib.loads(disabled_path.read_bytes()) if disabled_path.exists() else {}
    if not graphics:
        disabled.update(DISABLED_SERVICES)
    disabled.update(dict.fromkeys(IDLE_DAEMONS, True))
    if ntp_server:
        disabled["com.apple.timed"] = False
    user_path = launchd_db / "disabled.501.plist"
    user_disabled = plistlib.loads(user_path.read_bytes()) if user_path.exists() else {}
    user_disabled.update(dict.fromkeys(IDLE_AGENTS, True))
    root_file(user_path, plistlib.dumps(user_disabled))
    if ssh_key or enable_sshd:
        disabled["com.openssh.sshd"] = False
        root_file(data / "private/etc/ssh/sshd_config.d/000-malum.conf", b"UsePAM no\n")
    if ssh_key:
        ssh_dir = data / "private/var/root/.ssh"
        ssh_dir.mkdir(parents=True, exist_ok=True)
        os.chown(ssh_dir, 0, 0)
        ssh_dir.chmod(0o700)
        root_file(ssh_dir / "authorized_keys", f"{ssh_key}\n".encode(), 0o600)
    root_file(disabled_path, plistlib.dumps(disabled))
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
    if ip:
        daemon = {"Label": "local.malum.en0", "RunAtLoad": True,
                  "ProgramArguments": ["/sbin/ifconfig", "en0", "inet", str(ip.ip), "netmask", str(ip.netmask), "alias"]}
        root_file(data / "Library/LaunchDaemons/local.malum.en0.plist", plistlib.dumps(daemon))


def copy_cryptex(dmg: Path, dest: Path) -> None:
    ents = attach(dmg, "-readonly")
    try:
        mnt = next(e["mount-point"] for e in ents if "mount-point" in e)
        dest.mkdir(parents=True, exist_ok=True)
        run("ditto", mnt, str(dest))
    finally:
        run("hdiutil", "detach", whole_disk(ents))


def read_public_key(path: Path) -> str:
    key = path.read_text().strip()
    if "\n" in key or not key.startswith(("ssh-", "ecdsa-", "sk-")):
        sys.exit(f"{path} is not a single OpenSSH public key")
    return key


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--rootfs-dir", type=Path, default=ROOTFS, help="decrypted images from extract_ipsw.py")
    ap.add_argument("--out", type=Path, default=Path("build/work/malum-nvme.img"))
    ap.add_argument("--size", default="48g", help="image size (mkfile syntax); the SSD can be larger")
    ap.add_argument("--root-ssh-key", type=Path, help="OpenSSH public key for root login (enables sshd)")
    ap.add_argument("--hostname", help="computer, local (Bonjour) and host name, e.g. malum")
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
    ap.add_argument("--metal-bundle", type=Path, help="signed Metal bundle for Data/Library/GPUBundles")
    ap.add_argument("--receipt", type=Path, help="JSON object to complete with the layout and copy to BOOT")
    return ap


def main() -> None:
    ap = build_parser()
    args = ap.parse_args()
    if sys.platform != "darwin" or os.geteuid() != 0:
        sys.exit("run on macOS with sudo")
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
    grow = tools / "apfs_grow"
    grow_xart = tools / "apfs_grow_xart"
    build_apfs_grow(grow, grow_xart)
    # Block-copy the OS image's container (sealed System volume intact) into an APFS partition of the
    # same size followed by free space, which resizeContainer then grows into.
    os_ents = attach(args.rootfs_dir / OS_DMG, "-readonly", "-nomount")
    try:
        src = apfs_partition(whole_disk(os_ents))
        src_bytes = plist("diskutil", "info", "-plist", src)["TotalSize"]
        part_bytes = ((src_bytes + (1 << 20) - 1) & ~((1 << 20) - 1)) + (1 << 20)  # diskutil may round down
        run("mkfile", "-n", args.size, str(args.out))
        ents = attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
        disk = whole_disk(ents)
        run("diskutil", "partitionDisk", disk, "GPT", "APFS", "MalumTmp", f"{part_bytes}B", "Free Space", "Free", "R")
        target = apfs_partition(disk)
        if plist("diskutil", "info", "-plist", target)["TotalSize"] < src_bytes:
            sys.exit(f"partition {target} is smaller than the OS container ({src_bytes} B)")
        run("diskutil", "unmountDisk", "force", disk)
        subprocess.run(["dd", f"if={raw(src)}", f"of={raw(target)}", "bs=4m", "status=progress"], check=True)
    finally:
        run("hdiutil", "detach", whole_disk(os_ents))
    run("hdiutil", "detach", disk)
    with args.out.open("r+b") as f:  # apfs_boot_util aborts mount-phase-1 without an iSC container
        isc_first, isc_last = gpt.add_partition(f, ISC_BYTES, ISC_TYPE, "iSC")

    ents = attach(args.out, "-imagekey", "diskimage-class=CRawDiskImage", "-nomount")
    disk = whole_disk(ents)
    store = apfs_partition(disk)
    try:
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
                       enable_sshd=bool(user_key), graphics=bool(args.metal_bundle))
        if args.account:
            name = macos_account.install(data_mnt, sys_mnt, args.account, args.kcpassword, user_key)
            print(f"[NVME-IMG] created administrator {name} (uid {macos_account.UID})", flush=True)
        if args.metal_bundle:
            install_bundle(args.metal_bundle, data_mnt)
        # Malum's PAC rewriting fails cc_fips_test's integrity check, and launchd panics on that.
        run("mount", "-uw", str(sys_mnt))
        fips = sys_mnt / "usr/libexec/cc_fips_test"
        run("mv", str(fips), f"{fips}.orig")
        run("cp", str(sys_mnt / "usr/bin/true"), str(fips))
        run("cp", str(grow), str(sys_mnt / "usr/libexec/apfs_grow"))
        run("cp", str(grow_xart), str(sys_mnt / "usr/libexec/apfs_grow_xart"))
        preboot = mount(volume_with_role(c, "Preboot"))
        copy_cryptex(args.rootfs_dir / SYSTEMOS_DMG, preboot / "Cryptexes/OS")
        copy_cryptex(args.rootfs_dir / APPOS_DMG, preboot / "Cryptexes/App")
        grouped = group_system_data(grow, system)
        print(run("diskutil", "apfs", "list", cref), flush=True)
    finally:
        run("diskutil", "unmountDisk", "force", disk)
        run("hdiutil", "detach", disk)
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
        parts = plist("diskutil", "list", "-plist", disk)["AllDisksAndPartitions"][0]["Partitions"]
        efi = [p["DeviceIdentifier"] for p in parts if p.get("Content") == "EFI"]
        root_guid = plist("diskutil", "info", "-plist", apfs_partition(disk))["DiskUUID"]
        if args.boot_dir:
            if len(efi) != 1:
                sys.exit(f"expected one EFI partition on {disk} for BOOT, got {efi}")
            if receipt is not None:
                with args.out.open("rb") as f:
                    receipt["layout"] = {"disk_guid": gpt.disk_guid(f), "partitions": gpt.partitions(f),
                                         "root_partuuid": str(uuid.UUID(root_guid)).upper()}
                receipt["xart_role_set"] = xart_set
                receipt["system_data_grouped"] = grouped
            fill_boot("/dev/" + efi[0], args.boot_dir, root_guid, receipt)
    finally:
        run("hdiutil", "detach", disk)

    with args.out.open("rb") as f:
        table = gpt.partitions(f)
    if [p["type"] for p in table] != [EFI_TYPE, APFS_TYPE, ISC_TYPE]:
        sys.exit(f"unexpected partition table {table}")
    if table[1]["guid"] != str(uuid.UUID(root_guid)).upper():
        sys.exit("the APFS partition GUID changed after BOOT was written")
    if receipt is not None:
        args.receipt.write_text(json.dumps(receipt, indent=2, sort_keys=True) + "\n")
    if os.environ.get("SUDO_UID"):
        for path in (args.out, grow, grow_xart, grow.with_suffix(".entitlements"),
                     *([tools] if args.tools_dir else []), *([args.receipt] if args.receipt else [])):
            os.chown(path, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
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
