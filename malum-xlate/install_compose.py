"""Turn a base image built on a Mac into a disk image for one drive, on Linux or macOS.

A base image is malum-install --out output: GPT with EFI/BOOT, the macOS APFS container and the
iSC container at the end, plus a manifest next to it (<image>.json) with its size and SHA-256.
Creating and filling APFS volumes needs macOS, so the base carries everything inside APFS: the
system, the account, SSH keys, host name. compose() does the parts that belong to one drive:

- copies the APFS container to the same offset and moves the 2 GiB iSC container to the end of
  the drive (APFS addresses are relative to the container, so a container can move);
- gives the disk and its partitions new GUIDs, so two drives made from one base don't share a
  root=PARTUUID=;
- writes a fresh FAT32 BOOT (fat32.py) with this machine's kernel, armstub, config.txt and device
  trees, cmdline.txt naming the new APFS partition, and the receipt.

The APFS container keeps the base image's size. The rest of a bigger drive stays free space
between it and the iSC container.
"""
from __future__ import annotations

import gzip
import hashlib
import json
import lzma
import os
import uuid
from pathlib import Path

import apfs_xart
import build_nvme_image as builder
import fat32
import gpt
import install_events as events
import install_media as media

MANIFEST_FORMAT = "malum-image/1"
EFI_TYPE, APFS_TYPE, ISC_TYPE = builder.EFI_TYPE, builder.APFS_TYPE, builder.ISC_TYPE
ALIGN = 2048  # sectors (1 MiB)
COPY_CHUNK = 8 << 20
ZERO = bytes(COPY_CHUNK)


class ComposeError(Exception):
    def __init__(self, message: str, code: int = events.BUILD) -> None:
        super().__init__(message)
        self.code = code


def manifest_path(image: Path) -> Path:
    return image.with_name(image.name + ".json")


def sha256_file(path: Path, label: str) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        media.digest_stream(f, path.stat().st_size, label, None, h.update)
    return "sha256:" + h.hexdigest()


def write_manifest(image: Path, receipt: dict, inputs: dict, digest: str | None = None) -> dict:
    """Hash image (unless digest is given), stamp it and write <image>.json."""
    digest = digest or sha256_file(image, f"Hashing {image.name}")
    media.mark_verified(image, digest)
    manifest = {"format": MANIFEST_FORMAT, "image": {"name": image.name, "size": image.stat().st_size,
                                                     "sha256": digest},
                "inputs": inputs, "receipt": receipt}
    manifest_path(image).write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n")
    return manifest


def load_manifest(path: Path) -> dict:
    try:
        m = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        raise ComposeError(f"can't read the image manifest {path}: {error}", events.MEDIA) from None
    image = m.get("image") if isinstance(m, dict) else None
    if m.get("format") != MANIFEST_FORMAT or not isinstance(image, dict) or \
            not str(image.get("sha256", "")).startswith("sha256:") or not isinstance(image.get("size"), int):
        raise ComposeError(f"{path} is not a malum-install image manifest ({MANIFEST_FORMAT})", events.MEDIA)
    return m


def reusable(image: Path, inputs: dict) -> dict | None:
    """The manifest of an already built image made from the same inputs, if its stamp still holds."""
    mpath = manifest_path(image)
    if not image.is_file() or not mpath.is_file():
        return None
    try:
        m = load_manifest(mpath)
    except ComposeError:
        return None
    if m.get("inputs") != inputs or m["image"]["size"] != image.stat().st_size:
        return None
    return m if media.stamped(image, m["image"]["sha256"]) else None


# ---- base images -----------------------------------------------------------------------------

def layout(image: Path) -> dict:
    """EFI, APFS and iSC partitions of a base image, checked."""
    with image.open("rb") as f:
        try:
            parts = gpt.entries(f)
            disk = gpt.disk_guid(f)
        except ValueError as error:
            raise ComposeError(f"{image}: {error}", events.MEDIA) from None
        if [p["type"] for p in parts] != [EFI_TYPE, APFS_TYPE, ISC_TYPE]:
            raise ComposeError(f"{image} doesn't have the EFI, APFS, iSC layout malum-install builds", events.MEDIA)
        for p in parts[1:]:
            f.seek(p["first_lba"] * gpt.SECTOR + 32)
            if f.read(4) != b"NXSB":
                raise ComposeError(f"{image}: no APFS container in partition {p['index']}", events.MEDIA)
    efi, apfs, isc = parts
    return {"disk_guid": disk, "efi": efi, "apfs": apfs, "isc": isc, "size": image.stat().st_size}


def check_base(image: Path, manifest: dict) -> dict:
    """Size, SHA-256 (stamped after the first check), layout and the xART role."""
    want = manifest["image"]
    if not image.is_file() or image.stat().st_size != want["size"]:
        raise ComposeError(f"{image} is not the {want['size']}-byte image its manifest describes", events.MEDIA)
    if not media.verified(image, want["sha256"], image.name):
        raise ComposeError(f"{image} doesn't match the SHA-256 in its manifest. Copy it again", events.MEDIA)
    lay = layout(image)
    isc = lay["isc"]
    roles = apfs_xart.volume_roles(image, isc["first_lba"] * gpt.SECTOR,
                                   (isc["last_lba"] - isc["first_lba"] + 1) * gpt.SECTOR)
    if roles.get("xART") != [apfs_xart.XART_ROLE]:
        raise ComposeError(f"{image}: the iSC xART volume has roles {roles.get('xART')}, not xART. Rebuild the "
                           "base on a Mac with this checkout", events.MEDIA)
    receipt = manifest.get("receipt") or {}
    if receipt.get("system_data_grouped") is not True:
        raise ComposeError(f"{image}: System and Data aren't volume-grouped (see its manifest). Rebuild the base",
                           events.MEDIA)
    return lay


def decompress(src: Path, dst: Path, size: int) -> None:
    """Unpack a .gz or .xz base image into a sparse file (all-zero chunks become holes)."""
    opener = gzip.open if src.suffix == ".gz" else lzma.open
    meter = media.Meter(f"Unpacking {src.name}", size)
    with opener(src, "rb") as inp, dst.open("wb") as out:
        while True:
            chunk = inp.read(COPY_CHUNK)
            if not chunk:
                break
            if chunk == ZERO[:len(chunk)]:
                out.seek(len(chunk), os.SEEK_CUR)
            else:
                out.write(chunk)
            meter.add(len(chunk))
        out.truncate(out.tell())
    if dst.stat().st_size != size:
        raise ComposeError(f"{src} unpacked to {dst.stat().st_size} bytes, expected {size}", events.MEDIA)


def is_url(text: str) -> bool:
    return text.startswith(("http://", "https://", "file://"))


def manifest_source(source: str, given: str | None = None) -> str:
    return given or (source[:-3] if source.endswith((".gz", ".xz")) else source) + ".json"


def obtain_manifest(msrc: str, cache: Path) -> dict:
    """Load a manifest from a path, or download it into cache/base first."""
    if is_url(msrc):
        base_dir = cache / "base"
        base_dir.mkdir(parents=True, exist_ok=True)
        local_m = base_dir / Path(msrc.split("?")[0]).name
        part = local_m.with_name(local_m.name + ".part")
        part.unlink(missing_ok=True)
        media.fetch(msrc, part, None, local_m.name)
        part.replace(local_m)
        msrc = str(local_m)
    return load_manifest(Path(msrc).expanduser())


def obtain(source: str, manifest_src: str | None, cache: Path) -> tuple:
    """(local raw image, manifest) for a path or URL; URLs and packed images go into cache/base."""
    base_dir = cache / "base"
    manifest = obtain_manifest(manifest_source(source, manifest_src), cache)
    size, digest = manifest["image"]["size"], manifest["image"]["sha256"]
    name = Path(source.split("?")[0]).name
    packed = name.endswith((".gz", ".xz"))
    raw = base_dir / (name[:-3] if packed else name)
    downloaded = None
    if is_url(source):
        if media.stamped(raw, digest):
            return raw, manifest
        base_dir.mkdir(parents=True, exist_ok=True)
        local = base_dir / name
        part = local.with_name(name + ".part")
        media.fetch(source, part, None if packed else size, f"Downloading {name}")
        part.replace(local)
        source = str(local)
        downloaded = local if packed else None
    path = Path(source).expanduser().resolve()
    if packed:
        if not media.stamped(raw, digest):
            raw.parent.mkdir(parents=True, exist_ok=True)
            tmp = raw.with_name(raw.name + ".part")
            tmp.unlink(missing_ok=True)
            decompress(path, tmp, size)
            tmp.replace(raw)
        if downloaded:
            downloaded.unlink(missing_ok=True)  # the unpacked copy is the one used from here on
        path = raw
    if not path.is_file():
        raise ComposeError(f"no base image at {path}", events.USAGE)
    return path, manifest


# ---- composing -------------------------------------------------------------------------------

def _copy_extents(src_fd: int, dst_fd: int, start: int, length: int, dst_start: int, meter) -> int:
    """Copy the allocated parts of [start, start+length) to dst_start; zero chunks stay holes."""
    end, pos, copied = start + length, start, 0
    while pos < end:
        try:
            data_at = os.lseek(src_fd, pos, os.SEEK_DATA)
        except OSError:
            break
        if data_at >= end:
            break
        hole = min(os.lseek(src_fd, data_at, os.SEEK_HOLE), end)
        at = data_at
        while at < hole:
            count = min(COPY_CHUNK, hole - at)
            data = os.pread(src_fd, count, at)
            if len(data) != count:
                raise ComposeError(f"short read from the base image at {at}")
            if data != ZERO[:count]:
                os.pwrite(dst_fd, data, dst_start + (at - start))
            copied += count
            meter.add(count)
            at += count
        pos = hole
    return copied


def allocated(path: Path, start: int, length: int) -> int:
    total, end, pos = 0, start + length, start
    with path.open("rb") as f:
        fd = f.fileno()
        while pos < end:
            try:
                a = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break
            if a >= end:
                break
            b = min(os.lseek(fd, a, os.SEEK_HOLE), end)
            total += b - a
            pos = b
    return total


def target_layout(base: dict, size: int, keep_guids: bool = False) -> dict:
    """GPT entries for a size-byte drive: EFI and APFS where they were, iSC at the end."""
    if size % gpt.SECTOR:
        raise ComposeError("the target size isn't a whole number of sectors", events.USAGE)
    if size < base["size"]:
        raise ComposeError(f"the target ({size / 1e9:.1f} GB) is smaller than the base image "
                           f"({base['size'] / 1e9:.1f} GB). Build the base smaller, e.g. --size 29g", events.REFUSED)
    sectors = size // gpt.SECTOR
    isc_len = base["isc"]["last_lba"] - base["isc"]["first_lba"] + 1
    isc_first = (sectors - 34 + 1 - isc_len) // ALIGN * ALIGN
    if isc_first <= base["apfs"]["last_lba"]:
        raise ComposeError("no room for the iSC container after APFS", events.BUILD)
    fresh = (lambda p: p["guid"]) if keep_guids else (lambda p: str(uuid.uuid4()).upper())
    parts = []
    for key in ("efi", "apfs", "isc"):
        p = dict(base[key])
        p["guid"] = fresh(p)
        if key == "isc":
            p["first_lba"], p["last_lba"] = isc_first, isc_first + isc_len - 1
        parts.append(p)
    disk = base["disk_guid"] if keep_guids else str(uuid.uuid4()).upper()
    return {"disk_guid": disk, "parts": parts, "sectors": sectors}


def boot_partition_files(boot_files: dict, root_guid: str, receipt: dict | None) -> dict:
    """The BOOT files with cmdline.txt and the receipt (which records the others' SHA-256)."""
    if "cmdline.txt" in boot_files or builder.RECEIPT_NAME in boot_files:
        raise ComposeError(f"the staged BOOT files must not contain cmdline.txt or {builder.RECEIPT_NAME}")
    if not {"kernel_2712.img", "config.txt"} <= set(boot_files):
        raise ComposeError("the staged BOOT files need kernel_2712.img and config.txt", events.PREFLIGHT)
    files = dict(boot_files)
    files["cmdline.txt"] = builder.boot_command(builder.CMDLINE_TEMPLATE.read_text(), root_guid).encode()
    hashes = {name: hashlib.sha256(data).hexdigest() for name, data in sorted(files.items())}
    if receipt is not None:
        receipt["boot_files"] = hashes
        files[builder.RECEIPT_NAME] = (json.dumps(receipt, indent=2, sort_keys=True) + "\n").encode()
    return files


def compose(base: Path, out: Path, size: int, boot_files: dict, receipt: dict | None = None,
            keep_guids: bool = False) -> dict:
    """Write a size-byte drive image to out (which must not exist). Returns the new layout."""
    lay = layout(base)
    tl = target_layout(lay, size, keep_guids)
    efi, apfs, isc = tl["parts"]
    root = apfs["guid"]
    if receipt is not None:
        receipt["layout"] = {"disk_guid": tl["disk_guid"], "root_partuuid": root,
                             "partitions": [{k: p[k] for k in ("index", "type", "guid", "first_lba", "last_lba",
                                                                "name")} for p in tl["parts"]]}
    files = boot_partition_files(boot_files, root, receipt)
    copies = [(lay["apfs"], apfs), (lay["isc"], isc)]
    total = sum(allocated(base, s["first_lba"] * gpt.SECTOR, (s["last_lba"] - s["first_lba"] + 1) * gpt.SECTOR)
                for s, _ in copies)
    meter = media.Meter("Copying APFS", total, "compose")
    with base.open("rb") as src, out.open("xb") as dst:
        dst.truncate(size)
        for s, d in copies:
            _copy_extents(src.fileno(), dst.fileno(), s["first_lba"] * gpt.SECTOR,
                          (s["last_lba"] - s["first_lba"] + 1) * gpt.SECTOR, d["first_lba"] * gpt.SECTOR, meter)
        efi_off = efi["first_lba"] * gpt.SECTOR
        efi_len = (efi["last_lba"] - efi["first_lba"] + 1) * gpt.SECTOR
        volume_id = int.from_bytes(uuid.UUID(efi["guid"]).bytes[:4], "little")
        fat32.write(dst, efi_off, efi_len, files, "BOOT", volume_id)
        gpt.write_table(dst, tl["sectors"], tl["parts"], uuid.UUID(tl["disk_guid"]))
        dst.flush()
        os.fsync(dst.fileno())
    check_composed(out, root, files)
    return {"disk_guid": tl["disk_guid"], "root_partuuid": root, "partitions": tl["parts"],
            "boot_files": {n: hashlib.sha256(d).hexdigest() for n, d in files.items()}}


def check_composed(image: Path, root: str, files: dict) -> None:
    """Read the result back: GPT, BOOT contents, APFS at both containers and the xART role."""
    lay = layout(image)
    if lay["apfs"]["guid"] != root:
        raise ComposeError("the APFS partition GUID doesn't match cmdline.txt")
    with image.open("rb") as f:
        got = fat32.read_files(f, lay["efi"]["first_lba"] * gpt.SECTOR)
    if got != files:
        raise ComposeError("BOOT doesn't read back as written")
    isc = lay["isc"]
    roles = apfs_xart.volume_roles(image, isc["first_lba"] * gpt.SECTOR,
                                   (isc["last_lba"] - isc["first_lba"] + 1) * gpt.SECTOR)
    if roles.get("xART") != [apfs_xart.XART_ROLE]:
        raise ComposeError("the moved iSC container lost its xART role")
