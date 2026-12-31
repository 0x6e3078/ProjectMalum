#!/usr/bin/env python3
"""Build macOS for the Pi straight onto a drive, on Linux and without a Mac. malum_install.py runs this.

The disk is the one build_nvme_image.py makes: BOOT, an APFS container with System, Data, Preboot and VM, and the
small iSC container. The three images from Apple are written behind one another at the start of the APFS partition:

    [ OS image: System ][ SystemOS cryptex ][ AppOS cryptex ][ all new metadata and Data ............ ]

System stays where it is and is only registered in the new container (apfs_write.py, adopt()); Preboot's cryptex files
point into the other two images. So nothing is stored twice, and the space the images don't use is free in macOS.

The partition table is written last. Until then no computer takes the drive for a finished one, and a run that was
interrupted goes on with the image it was at.

Under sudo it opens the drive and then drops back to the invoking user, before it downloads or reads anything else.
"""
from __future__ import annotations

import argparse
import base64
import contextlib
import ipaddress
import json
import os
import sys
import time
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import malum_paths  # noqa: E402,F401

import apfs_write as aw  # noqa: E402
import build_nvme_image as builder  # noqa: E402
import fat32  # noqa: E402
import gpt  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive  # noqa: E402
import install_events as events  # noqa: E402
import install_media as media  # noqa: E402
import ipsw_stream  # noqa: E402
import macos_account  # noqa: E402
from apfs_files import IFDIR, IFREG, File, TreePath, load  # noqa: E402
from apfs_read import BLOCK, ApfsError, Container, system_data_grouped  # noqa: E402

EFI_FIRST, APFS_FIRST = 40, 409640  # LBAs, where macOS puts them
ORDER = ("OS", "Cryptex1,SystemOS", "Cryptex1,AppOS")
CRYPTEXES = (("Cryptex1,SystemOS", "OS"), ("Cryptex1,AppOS", "App"))  # and their folder in Preboot/Cryptexes
TEMPLATE = "System/Library/Templates/Data"
VERSION_PLIST = "System/Library/CoreServices/SystemVersion.plist"
USER_TEMPLATE = "System/Library/User Template/Non_localized"
MARK, MARK_AT = b"Malum run ", 34 * gpt.SECTOR  # see new_mark()
PROBE_AT = 128 << 20  # in BOOT, where nothing is yet


def partitions(size: int) -> list:
    """GPT entries for a drive of size bytes: like the Mac's, with iSC at the end."""
    sectors, align = size // gpt.SECTOR, compose.ALIGN
    length = builder.ISC_BYTES // gpt.SECTOR
    isc = (sectors - 33 - length) // align * align
    blocks = min((isc - APFS_FIRST) * gpt.SECTOR // BLOCK, aw.MAX_BLOCKS)
    if blocks < 1:
        raise ValueError(f"drive of {size} bytes is too small for Malum partitions")
    return [{"type": kind, "guid": str(uuid.uuid4()).upper(), "first_lba": first, "last_lba": last, "name": name,
             "index": i} for i, (kind, first, last, name) in enumerate((
                 (builder.EFI_TYPE, EFI_FIRST, APFS_FIRST - 1, "EFI System Partition"),
                 (builder.APFS_TYPE, APFS_FIRST, APFS_FIRST + blocks * (BLOCK // gpt.SECTOR) - 1, ""),
                 (builder.ISC_TYPE, isc, isc + length - 1, "iSC")), 1)]


def span(part: dict) -> tuple:
    """(first byte, 4 KiB blocks) of a partition."""
    return part["first_lba"] * gpt.SECTOR, (part["last_lba"] + 1 - part["first_lba"]) * gpt.SECTOR // BLOCK


def from_disk(path: Path) -> File:
    """A folder or file of this computer, owned by root. Only for what malum-install made itself."""
    if path.is_dir():
        folder = File(IFDIR | 0o755)
        folder.children = {p.name.encode() + b"\0": (from_disk(p), time.time_ns()) for p in sorted(path.iterdir())}
        return folder
    return File(IFREG | (0o755 if path.stat().st_mode & 0o100 else 0o644), path.read_bytes())


def fill_data(system, options: dict) -> File:
    """The Data volume: Apple's template with Malum's settings and the account."""
    root = load(system, system.lookup(TEMPLATE))
    data = TreePath(root)
    user_key = options.get("user_ssh_key")
    builder.provision_data(data, options.get("root_ssh_key"),
                           ipaddress.IPv4Interface(options["ip"]) if options.get("ip") else None,
                           options.get("hostname") or "malum", options.get("timezone"),
                           None if options.get("no_ntp") else options.get("ntp_server") or builder.DEFAULT_NTP_SERVER,
                           enable_sshd=bool(user_key), graphics=bool(options.get("metal_bundle")))
    if options.get("account"):
        top = TreePath(File(IFDIR | 0o755))
        for path in (VERSION_PLIST, USER_TEMPLATE):
            with contextlib.suppress(FileNotFoundError):  # macos_account.py says so if it can't do without
                (top / path).parent.mkdir(parents=True, exist_ok=True)
                (top / path).add(load(system, system.lookup(path)))
        login = options.get("kcpassword")
        macos_account.install(data, top, Path(options["account"]), Path(login) if login else None, user_key)
    return root


def write_images(ipsw, file, start: int, resume) -> dict:
    """The images behind one another from byte start on; returns {key: (first block, blocks)}."""
    places, at = {}, 0
    if resume.get("superblock"):  # an earlier run had all images and had started with the volumes
        aw.write_all(file.fileno(), base64.b64decode(resume.get("superblock")), start)
    for key in ORDER:
        size = ipsw_stream.image_size(ipsw, key)
        if size % BLOCK:
            raise ApfsError(f"{key} isn't a whole number of blocks")
        ipsw_stream.write_image(ipsw, key, file.fileno(), start + at * BLOCK, resume)
        places[key] = (at, size // BLOCK)
        at += size // BLOCK
    return places


def write_volumes(file, apfs: dict, places: dict, options: dict, resume) -> bool:
    """Everything macOS needs around the images. Changes one block of them, the OS image's first."""
    start, blocks = span(apfs)
    source = Container(file, start)
    system = source.volumes[0]
    behind = max(first + count for first, count in places.values())
    data = fill_data(system, options)
    boot = File(IFDIR | 0o755)
    cryptexes = File(IFDIR | 0o755)
    boot.children[b"Cryptexes\0"] = (cryptexes, time.time_ns())
    for key, name in CRYPTEXES:
        first, _ = places[key]
        volume = Container(file, start + first * BLOCK).volumes[0]
        cryptexes.children[name.encode() + b"\0"] = (load(volume, move=lambda block, first=first: block + first),
                                                     time.time_ns())
    resume.put("superblock", base64.b64encode(source.read(0)).decode())
    writer = aw.ContainerWriter(file, start, blocks, behind, source.sb["next_xid"], source.sb["next_oid"])
    group = uuid.uuid4()
    added = {}
    if options.get("metal_bundle"):
        bundle = Path(options["metal_bundle"])
        added[builder.METAL_BUNDLE_DIR] = {bundle.name.encode() + b"\0": from_disk(bundle)}
    writer.adopt(system, group, added)
    writer.volume("Data", aw.DATA, data, group, group)
    writer.volume("Preboot", aw.PREBOOT, boot)
    writer.volume("VM", aw.VM)
    free = writer.finish()
    ipsw_stream.drop_cache(file.fileno())
    checked = writer.read_back()
    if not system_data_grouped(file, start):
        raise media.MediaError("System and Data volumes aren't volume-grouped after read-back", events.WRITE)
    events.CURRENT.info("volumes", f"Volumes written and read back ({checked * BLOCK / 1e9:.1f} GB); "
                                   f"{free * BLOCK / 1e9:.1f} GB free")
    return True


def write_isc(file, isc: dict) -> bool:
    start, blocks = span(isc)
    writer = aw.ContainerWriter(file, start, blocks)
    for name, role in (("iSCPreboot", aw.PREBOOT), ("xART", aw.XART), ("Hardware", aw.HARDWARE)):
        writer.volume(name, role)
    writer.finish()
    ipsw_stream.drop_cache(file.fileno())
    writer.read_back()
    roles = [v.sb["role"] for v in Container(file, start).volumes if v.name == "xART"]
    if roles != [aw.XART]:
        raise media.MediaError(f"iSC xART volume has roles {roles}, not xART after read-back", events.WRITE)
    return True


def mark_of(file) -> str | None:
    """What new_mark() put on this drive."""
    data = os.pread(file.fileno(), gpt.SECTOR, MARK_AT)
    return data[len(MARK):len(MARK) + 16].hex() if data.startswith(MARK) else None


def new_mark(file) -> str:
    """A number that tells this drive from every other one, so that only its own note counts for it. It lies between
    the partition table and BOOT, where nothing else is, and stays when the old partition table goes."""
    mark = os.urandom(16)
    aw.write_all(file.fileno(), (MARK + mark).ljust(gpt.SECTOR, b"\0"), MARK_AT)
    ipsw_stream.drop_cache(file.fileno())
    if mark_of(file) != mark.hex():
        raise media.MediaError("the drive doesn't keep what is written to it. Please use another one", events.WRITE)
    return mark.hex()


def check_size(file, size: int) -> None:
    """Forged cards and sticks say they're bigger than they are, and put what is behind their end over their start.

    They count in powers of two, so a write at each power of two would come back at the first place."""
    behind = [PROBE_AT + (1 << n) for n in range(30, 60) if PROBE_AT + (1 << n) + BLOCK <= size]
    places = {at: os.urandom(16) * (BLOCK // 16) for at in (PROBE_AT, *behind, size // BLOCK * BLOCK - 32 * BLOCK)}
    for at, data in places.items():
        aw.write_all(file.fileno(), data, at)
    ipsw_stream.drop_cache(file.fileno())
    for at, data in places.items():
        if os.pread(file.fileno(), BLOCK, at) != data:
            raise media.MediaError("this drive is smaller than it says, so it would lose what is written to it. It's "
                                   "probably a forgery. Please use another one", events.WRITE)


def clear_tables(file, size: int) -> None:
    aw.write_all(file.fileno(), bytes(install_drive.HEAD), 0)
    aw.write_all(file.fileno(), bytes(install_drive.TAIL), size - install_drive.TAIL)
    os.fsync(file.fileno())


def build(file, size: int, ipsw, boot_files: dict, options: dict, receipt: dict, resume) -> dict:
    """Write the whole disk to file, an open drive or image file of size bytes; returns the completed receipt."""
    rep, parts = events.CURRENT, partitions(size)
    efi, apfs, isc = parts
    if size < install_drive.MIN_BYTES:
        raise ApfsError("the drive is too small")
    if apfs["last_lba"] + compose.ALIGN < isc["first_lba"]:
        rep.warning("write", f"macOS gets {span(apfs)[1] * BLOCK / 1e12:.1f} TB of this drive; the rest stays empty")
    clear_tables(file, size)
    if not resume.data.get("target") or resume.data["target"] != mark_of(file):
        check_size(file, size)
        resume.start(new_mark(file))
    media.STEP = "macos"
    rep.start("macos", "Getting macOS from Apple and writing it")
    places = write_images(ipsw, file, span(apfs)[0], resume)
    rep.done("macos", "macOS is written, and it is what Apple published")
    media.STEP = "volumes"
    rep.start("volumes", "Making the volumes")
    grouped = write_volumes(file, apfs, places, options, resume)
    xart_set = write_isc(file, isc)
    receipt["system_data_grouped"] = grouped
    receipt["xart_role_set"] = xart_set
    media.STEP = "write"
    guid = uuid.uuid4()
    receipt["layout"] = {"disk_guid": str(guid).upper(), "partitions": parts, "root_partuuid": apfs["guid"]}
    files = compose.boot_partition_files(boot_files, apfs["guid"], receipt)
    first, blocks = span(efi)
    fat32.write(file, first, blocks * BLOCK, files, "BOOT", int.from_bytes(uuid.UUID(efi["guid"]).bytes[:4], "little"))
    file.flush()
    ipsw_stream.drop_cache(file.fileno())
    if fat32.read_files(file, first) != files:
        raise media.MediaError("BOOT reads back differently. The drive may be faulty", events.WRITE)
    gpt.write_table(file, size // gpt.SECTOR, parts, guid)
    file.flush()
    ipsw_stream.drop_cache(file.fileno())
    if [p["guid"] for p in gpt.partitions(file)] != [p["guid"] for p in parts]:
        raise media.MediaError("the partition table reads back differently. The drive may be faulty", events.WRITE)
    resume.forget()
    rep.done("volumes", "The volumes, BOOT and the partition table are written and read back")
    return receipt


@contextlib.contextmanager
def target(spec: dict):
    """(open file, size) of the image file or drive in spec."""
    if spec.get("out"):
        path = Path(spec["out"])
        with path.open("r+b" if path.exists() else "x+b") as file:
            file.truncate(spec["size"])
            yield file, spec["size"]
        return
    drive = spec["drive"]
    with install_drive.opened(drive["name"], drive["size"], drive["fingerprint"],
                              [Path(p) for p in spec["protect"]]) as fd, open(fd, "r+b", closefd=False) as file:
        yield file, drive["size"]


def run(spec: dict) -> dict:
    with target(spec) as (file, size):
        resume = ipsw_stream.Resume(Path(spec["resume"]), mark_of(file) or "")
        boot = Path(spec["boot_dir"])
        files = {p.name: p.read_bytes() for p in sorted(boot.iterdir())}
        with ipsw_stream.Ipsw(Path(spec["ipsw"]) if spec.get("ipsw") else None) as ipsw:
            return build(file, size, ipsw, files, spec["options"], spec["receipt"], resume)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("spec", type=Path, help="JSON from malum_install.py")
    ap.add_argument("--result", type=Path, required=True)
    ap.add_argument("--json", action="store_true", help="progress as JSON lines")
    ap.add_argument("--test-disk-images", action="store_true", help="accept only file-backed loop devices")
    args = ap.parse_args()
    if args.test_disk_images:
        os.environ[install_drive.TEST_IMAGES_ENV] = "1"
    events.set_reporter(events.Reporter(args.json))
    args.result.write_text(json.dumps(run(json.loads(args.spec.read_text()))))
    return 0


def stopped() -> int:
    events.CURRENT.info("macos", "Stopped. The same command goes on from here")
    return events.INTERRUPTED


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (compose.ComposeError, install_drive.DriveError, media.MediaError, events.InstallError) as error:
        events.CURRENT.result(error.code, f"linux_build: {error}")
        sys.exit(error.code)
    except KeyboardInterrupt:
        sys.exit(stopped())
    except (OSError, ValueError, RuntimeError) as error:
        events.CURRENT.result(events.WRITE, f"linux_build: {error}")
        sys.exit(events.WRITE)
