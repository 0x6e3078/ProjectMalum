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

import errno
import gzip
import hashlib
import io
import json
import lzma
import os
import queue
import threading
import uuid
import zlib
from pathlib import Path

import apfs_read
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


class Digest:
    """SHA-256 on a thread of its own, so that it runs while the next chunk is read and written."""

    def __init__(self) -> None:
        self._hash = hashlib.sha256()
        self._queue: queue.Queue = queue.Queue(8)
        self._thread = threading.Thread(target=self._work, daemon=True)
        self._thread.start()

    def _work(self) -> None:
        for item in iter(self._queue.get, None):
            if isinstance(item, int):
                for at in range(0, item, COPY_CHUNK):
                    self._hash.update(memoryview(ZERO)[:item - at])
            else:
                self._hash.update(item)

    def update(self, item: bytes | int) -> None:
        """The next bytes; a number stands for that many zero bytes."""
        self._queue.put(item)

    def result(self) -> str:
        self._queue.put(None)
        self._thread.join()
        return "sha256:" + self._hash.hexdigest()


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


def unhashed(manifest: dict) -> bool:
    """An image that was only stamped: one for a drive, or one whose checksum was interrupted."""
    return str(manifest["image"].get("sha256", "")).startswith("unhashed:")


def load_manifest(path: Path, stamp: bool = False) -> dict:
    """The manifest of an image. Only this installer's own reuse takes one with a stamp instead of a checksum."""
    try:
        m = json.loads(path.read_text())
    except (OSError, ValueError) as error:
        raise ComposeError(f"can't read the image manifest {path}: {error}", events.MEDIA) from None
    if not isinstance(m, dict) or m.get("format") != MANIFEST_FORMAT:
        raise ComposeError(f"{path} is not a malum-install image manifest ({MANIFEST_FORMAT})", events.MEDIA)
    image = m.get("image")
    if not isinstance(image, dict) or not str(image.get("sha256", "")).startswith(("sha256:", "unhashed:") if stamp else "sha256:") or \
            isinstance(image.get("size"), bool) or not isinstance(image.get("size"), int) or image["size"] < 0:
        raise ComposeError(f"{path} is not a malum-install image manifest ({MANIFEST_FORMAT})", events.MEDIA)
    return m


def reusable(image: Path, inputs: dict) -> dict | None:
    """The manifest of an already built image made from the same inputs, if its stamp still holds."""
    mpath = manifest_path(image)
    if not image.is_file() or not mpath.is_file():
        return None
    try:
        m = load_manifest(mpath, stamp=True)
    except ComposeError:
        return None
    if m.get("inputs") != inputs or m["image"]["size"] != image.stat().st_size:
        return None
    return m if media.stamped(image, m["image"]["sha256"]) else None


# ---- base images -----------------------------------------------------------------------------

def layout(image: Path) -> dict:
    """EFI, APFS and iSC partitions of a base image, checked."""
    with image.open("rb") as f:
        return _layout(f, image.stat().st_size, str(image), f)


def _layout(f, size: int, name: str, containers=None) -> dict:
    """containers: the file to look for the APFS containers in, if their bytes are at hand."""
    try:
        parts = gpt.entries(f)
        disk = gpt.disk_guid(f)
    except ValueError as error:
        raise ComposeError(f"{name}: {error}", events.MEDIA) from None
    if [p["type"] for p in parts] != [EFI_TYPE, APFS_TYPE, ISC_TYPE]:
        raise ComposeError(f"{name} doesn't have the EFI, APFS, iSC layout malum-install builds", events.MEDIA)
    for p in parts[1:] if containers else []:
        containers.seek(p["first_lba"] * gpt.SECTOR + 32)
        if containers.read(4) != b"NXSB":
            raise ComposeError(f"{name}: no APFS container in partition {p['index']}", events.MEDIA)
    efi, apfs, isc = parts
    return {"disk_guid": disk, "efi": efi, "apfs": apfs, "isc": isc, "size": size}


def check_receipt(name: str | Path, manifest: dict) -> None:
    if (manifest.get("receipt") or {}).get("system_data_grouped") is not True:
        raise ComposeError(f"{name}: System and Data aren't volume-grouped (see its manifest). Rebuild the base",
                           events.MEDIA)


def _image_grouped(image: Path, apfs: dict) -> bool:
    """Inspect the APFS container directly when an older manifest omits system_data_grouped."""
    try:
        with image.open("rb") as f:
            return apfs_read.system_data_grouped(f, apfs["first_lba"] * gpt.SECTOR)
    except (apfs_read.ApfsError, OSError):
        return False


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
    if "system_data_grouped" in receipt:
        check_receipt(image, manifest)
    elif not _image_grouped(image, lay["apfs"]):
        raise ComposeError(f"{image}: System and Data aren't volume-grouped. Rebuild the base", events.MEDIA)
    return lay


def unpack(src: Path, size: int, digest: str, label: str, step: str | None = None):
    """Yield (offset, bytes) for a .gz or .xz base image, without its all-zero chunks. Raises at the end if the
    size or the SHA-256 is wrong, so nothing made from it may be used before then."""
    opener = gzip.open if src.suffix == ".gz" else lzma.open
    meter, actual, at = media.Meter(label, size, step), Digest(), 0
    try:
        with opener(src, "rb") as inp:
            while chunk := inp.read(COPY_CHUNK):
                zero = chunk == ZERO[:len(chunk)]
                actual.update(len(chunk) if zero else chunk)
                if not zero:
                    yield at, chunk
                at += len(chunk)
                meter.add(len(chunk))
    except (EOFError, gzip.BadGzipFile, lzma.LZMAError, zlib.error) as error:
        raise ComposeError(f"{src} is damaged ({error}). Copy it again", events.MEDIA) from None
    finally:
        found = actual.result()
    if at != size:
        raise ComposeError(f"{src} unpacked to {at} bytes, expected {size}", events.MEDIA)
    if found != digest:
        raise ComposeError(f"{src} doesn't match the SHA-256 in its manifest. Copy it again", events.MEDIA)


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


def packed_only(source: str, manifest: dict, cache: Path) -> Path | None:
    """The packed base image, if source is a local one and cache/base has no unpacked copy of it."""
    path = Path(source).expanduser()
    if is_url(source) or path.suffix not in (".gz", ".xz") or not path.is_file() or \
            "system_data_grouped" not in (manifest.get("receipt") or {}) or \
            media.stamped(cache / "base" / path.name[:-3], manifest["image"]["sha256"]):
        return None
    return path.resolve()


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
            try:
                decompress(path, tmp, size)
            except (ComposeError, OSError):  # a full disk, too: nothing half unpacked stays
                tmp.unlink(missing_ok=True)
                raise
            tmp.replace(raw)
        if downloaded:
            downloaded.unlink(missing_ok=True)  # the unpacked copy is the one used from here on
        path = raw
    if not path.is_file():
        raise ComposeError(f"no base image at {path}", events.USAGE)
    return path, manifest


# ---- composing -------------------------------------------------------------------------------

def _put(fd: int, data: bytes, at: int) -> None:
    left = memoryview(data)
    while left:  # a write can be short, e.g. as the disk fills up
        done = os.pwrite(fd, left, at)
        if not done:
            raise ComposeError(f"short write at byte {at}: is the disk full?")
        left, at = left[done:], at + done


def _extents(fd: int, start: int, length: int, meter):
    """Yield (offset, bytes) for the allocated parts of [start, start+length), without all-zero chunks."""
    end, pos = start + length, start
    while pos < end:
        try:
            at = os.lseek(fd, pos, os.SEEK_DATA)
        except OSError as error:
            if error.errno != errno.ENXIO:  # ENXIO: no data after pos
                raise
            break
        if at >= end:
            break
        pos = min(os.lseek(fd, at, os.SEEK_HOLE), end)
        while at < pos:
            count = min(COPY_CHUNK, pos - at)
            data = os.pread(fd, count, at)
            if len(data) != count:
                raise ComposeError(f"short read from the base image at {at}")
            if data != ZERO[:count]:
                yield at, data
            meter.add(count)
            at += count


def allocated(path: Path, start: int, length: int) -> int:
    total, end, pos = 0, start + length, start
    with path.open("rb") as f:
        fd = f.fileno()
        while pos < end:
            try:
                a = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError as error:
                if error.errno != errno.ENXIO:  # ENXIO: no data after pos
                    raise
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
                           f"({base['size'] / 1e9:.1f} GB). Build the base smaller, e.g. --size 28g", events.REFUSED)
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
    """The BOOT files with cmdline.txt and the receipt, which records the others' SHA-256. The NVRAM store is
    left out: scripts/malum-nvram-store.sh makes it for those who want to try it."""
    if {"cmdline.txt", builder.RECEIPT_NAME, builder.NVRAM_STORE} & set(boot_files):
        raise ComposeError(f"the staged BOOT files must not contain cmdline.txt, {builder.RECEIPT_NAME} "
                           f"or {builder.NVRAM_STORE}")
    if not {"kernel_2712.img", "config.txt"} <= set(boot_files):
        raise ComposeError("the staged BOOT files need kernel_2712.img and config.txt", events.PREFLIGHT)
    files = dict(boot_files)
    files["cmdline.txt"] = builder.boot_command(builder.CMDLINE_TEMPLATE.read_text(), root_guid).encode()
    files[builder.NO_INDEX] = b""
    hashes = {name: hashlib.sha256(data).hexdigest() for name, data in sorted(files.items())}
    if receipt is not None:
        receipt["boot_files"] = hashes
        files[builder.RECEIPT_NAME] = builder.boot_receipt(receipt)
    return files


def _span(part: dict) -> tuple:
    return part["first_lba"] * gpt.SECTOR, (part["last_lba"] + 1) * gpt.SECTOR


def compose(base: Path, out: Path, size: int, boot_files: dict, receipt: dict | None = None,
            keep_guids: bool = False, hashed: bool = False) -> dict:
    """Write a size-byte drive image to out (which must not exist). Returns the new layout, with hashed also the
    image's SHA-256, taken from the bytes as they are written."""
    lay = layout(base)
    spans = [_span(lay["apfs"]), _span(lay["isc"])]
    with base.open("rb") as src:
        meter = media.Meter("Copying APFS", sum(allocated(base, a, b - a) for a, b in spans), "compose")
        pieces = (piece for a, b in spans for piece in _extents(src.fileno(), a, b - a, meter))
        return _write(lay, pieces, out, size, boot_files, receipt, keep_guids, hashed)


def packed_layout(packed: Path, size: int) -> dict:
    """layout() of a packed base image, from its first bytes. The containers aren't looked at."""
    try:
        with (gzip.open if packed.suffix == ".gz" else lzma.open)(packed, "rb") as f:
            head = f.read(64 * gpt.SECTOR)
    except (EOFError, OSError, lzma.LZMAError, zlib.error) as error:
        raise ComposeError(f"can't unpack {packed}: {error}. Copy it again", events.MEDIA) from None
    return _layout(io.BytesIO(head.ljust(64 * gpt.SECTOR, b"\0")), size, str(packed))


def compose_packed(packed: Path, manifest: dict, out: Path, size: int, boot_files: dict,
                   receipt: dict | None = None, keep_guids: bool = False) -> dict:
    """compose(hashed=True) from a packed base image, without an unpacked copy in between. The base's SHA-256 is
    known only at the end: if it is wrong this raises, and the caller has to delete out."""
    want = manifest["image"]
    lay = packed_layout(packed, want["size"])
    spans = [_span(lay["apfs"]), _span(lay["isc"])]

    def pieces():
        for at, chunk in unpack(packed, want["size"], want["sha256"], f"Unpacking {packed.name}", "compose"):
            for a, b in spans:
                first, last = max(a, at), min(b, at + len(chunk))
                if first < last:
                    yield first, chunk[first - at:last - at]

    return _write(lay, pieces(), out, size, boot_files, receipt, keep_guids, True)


def _write(lay: dict, pieces, out: Path, size: int, boot_files: dict, receipt: dict | None, keep_guids: bool,
           hashed: bool) -> dict:
    """Write BOOT and the partition tables, then pieces: (offset in the base, bytes) of APFS and iSC, ascending."""
    tl = target_layout(lay, size, keep_guids)
    efi, apfs, isc = tl["parts"]
    root = apfs["guid"]
    if receipt is not None:
        receipt["layout"] = {"disk_guid": tl["disk_guid"], "root_partuuid": root,
                             "partitions": [{k: p[k] for k in ("index", "type", "guid", "first_lba", "last_lba",
                                                                "name")} for p in tl["parts"]]}
    files = boot_partition_files(boot_files, root, receipt)
    isc_from, isc_moves = _span(lay["isc"])[0], _span(isc)[0] - _span(lay["isc"])[0]
    digest = Digest() if hashed else None
    with out.open("x+b") as dst:
        fd = dst.fileno()
        dst.truncate(size)
        volume_id = int.from_bytes(uuid.UUID(efi["guid"]).bytes[:4], "little")
        fat32.write(dst, _span(efi)[0], _span(efi)[1] - _span(efi)[0], files, "BOOT", volume_id)
        gpt.write_table(dst, tl["sectors"], tl["parts"], uuid.UUID(tl["disk_guid"]))
        dst.flush()
        at, tail = _span(apfs)[0], _span(isc)[1]
        if digest:
            _digest_file(fd, 0, at, digest)
        for offset, data in pieces:
            offset += isc_moves if offset >= isc_from else 0
            _put(fd, data, offset)
            if digest:
                digest.update(offset - at)
                digest.update(data)
                at = offset + len(data)
        if digest:
            digest.update(tail - at)
            _digest_file(fd, tail, size, digest)
        os.fsync(fd)
    check_composed(out, root, files)
    return {"disk_guid": tl["disk_guid"], "root_partuuid": root, "partitions": tl["parts"],
            "boot_files": {n: hashlib.sha256(d).hexdigest() for n, d in files.items()},
            "sha256": digest.result() if digest else None}


def _digest_file(fd: int, start: int, end: int, digest: Digest) -> None:
    for at in range(start, end, COPY_CHUNK):
        count = min(COPY_CHUNK, end - at)
        data = os.pread(fd, count, at)
        if len(data) != count:
            raise ComposeError(f"short read from the new image at {at}")
        digest.update(data)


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
