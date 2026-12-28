"""Take only what Malum needs out of the macOS IPSW, straight from Apple's server or from a local copy.

That is 13.8 of 25.6 GB. The IPSW's own SHA-256 can't be checked this way, so each part is checked by itself: the
BuildManifest and the decrypted system images against the SHA-256 pinned in install_media.py, everything else against
the SHA-384 which that manifest has for it.

The system images are decrypted on the way and written to where they stay, with no copy in between. A Resume file
remembers the last finished piece (256 MiB), so a run that lost its network or its power goes on from there.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import queue
import ssl
import struct
import threading
import time
import urllib.error
import urllib.request
import zipfile
import zlib
from pathlib import Path

import aea
import install_events as events
import install_media as media
from apfs_write import write_all
from install_media import MediaError

PATIENCE = 900  # seconds without a single new byte before a download is given up
BOOT_PARTS = ("KernelCache", "DeviceTree")  # and all trust caches
TOTAL = 13_770_000_000  # what is downloaded, for messages


def keep(part: Path, final: Path) -> None:
    """Give a finished file its name. After a power cut it's there as a whole or not at all: a file system may have the
    name on the drive half a minute before the contents."""
    with part.open("r+b") as file:
        os.fsync(file.fileno())
    os.replace(part, final)
    with contextlib.suppress(OSError):  # Windows can't open a folder, and doesn't need it
        folder = os.open(final.parent, os.O_RDONLY)
        try:
            os.fsync(folder)
        finally:
            os.close(folder)


class Remote(io.RawIOBase):
    """A file on a server, read with range requests. Reading on is one long request; a lost connection is made again."""

    def __init__(self, url: str, size: int, patience: float = PATIENCE, urlopen=urllib.request.urlopen,
                 sleep=time.sleep) -> None:
        self.url, self.size, self.patience, self._urlopen, self._sleep = url, size, patience, urlopen, sleep
        self._position, self._response, self._at = 0, None, -1

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self._position

    def seek(self, offset: int, whence: int = os.SEEK_SET) -> int:
        self._position = max(0, offset + {os.SEEK_SET: 0, os.SEEK_CUR: self._position, os.SEEK_END: self.size}[whence])
        return self._position

    def close(self) -> None:
        self._hang_up()
        super().close()

    def _hang_up(self) -> None:
        if self._response is not None:
            with contextlib.suppress(OSError):
                self._response.close()
        self._response = None

    def _connect(self) -> None:
        self._hang_up()
        request = urllib.request.Request(self.url, headers={"User-Agent": media.USER_AGENT,
                                                            "Range": f"bytes={self._position}-"})
        response = self._urlopen(request, timeout=60)
        self._response, self._at = response, self._position
        answer = f"bytes {self._position}-{self.size - 1}/{self.size}"
        if response.status != 206 or response.headers.get("Content-Range") != answer:
            self._hang_up()
            raise MediaError(f"{self.url} isn't the file it should be, or its server can't send a part of it")

    def readinto(self, buffer) -> int:
        if self._position >= self.size or not len(buffer):
            return 0
        started, pause = time.monotonic(), 1
        while True:
            try:
                if self._response is None or self._at != self._position:
                    self._connect()
                data = self._response.read(min(len(buffer), self.size - self._position))
                if data:
                    buffer[:len(data)] = data
                    self._position += len(data)
                    self._at = self._position
                    return len(data)
                reason = "the server ended the connection"
            except urllib.error.HTTPError as error:
                if 400 <= error.code < 500 and error.code not in (408, 429):
                    raise MediaError(f"{self.url}: HTTP {error.code}") from None
                reason = f"HTTP {error.code}"
            except (OSError, urllib.error.URLError, ValueError) as error:  # ValueError: http.client on a cut chunk
                cause = getattr(error, "reason", error)
                reason = str(cause) or type(error).__name__
                if isinstance(cause, ssl.SSLCertVerificationError):  # goes on by itself once the clock was set
                    reason = f"no safe connection. Is this computer's clock right? It says {time.strftime('%d %B %Y')}"
            self._hang_up()
            if time.monotonic() - started > self.patience:
                raise MediaError(f"the download stopped, and there was no connection for "
                                 f"{self.patience / 60:.0f} min ({reason}). Run the same command to resume")
            events.CURRENT.info(media.STEP, f"Connection lost ({reason}), trying again in {pause} s")
            self._sleep(pause)
            pause = min(2 * pause, 30)


class Ipsw:
    """The IPSW at Apple's, or a local copy at path."""

    def __init__(self, path: Path | None = None, remote: Remote | None = None) -> None:
        self.raw = path.open("rb") if path else remote or Remote(media.IPSW_URL, media.IPSW_BYTES)
        try:
            self.archive = zipfile.ZipFile(self.raw if path else io.BufferedReader(self.raw, 1 << 20))
        except zipfile.BadZipFile as error:
            self.raw.close()  # Windows doesn't replace a file that's still open
            raise MediaError(f"{path or media.IPSW_URL} can't be read as an IPSW: {error}") from None
        self.manifest = media.manifest_identity(self.archive)

    def __enter__(self) -> Ipsw:
        return self

    def __exit__(self, *exc) -> None:
        self.archive.close()
        self.raw.close()

    def info(self, key: str) -> zipfile.ZipInfo:
        return self.archive.getinfo(self.manifest[key]["Info"]["Path"])

    def part(self, key: str) -> bytes:
        """A small part as a whole, checked against the manifest."""
        data = self.archive.read(self.info(key))
        if hashlib.sha384(data).digest() != self.manifest[key]["Digest"]:
            raise MediaError(f"{self.info(key).filename} from the IPSW doesn't match its manifest")
        return data

    def reader(self, key: str, start: int):
        """read(count) for a part that isn't compressed, from its byte start on. Nothing is checked here."""
        info = self.info(key)
        if info.compress_type != zipfile.ZIP_STORED:
            raise MediaError(f"{info.filename} is compressed in this IPSW")
        self.raw.seek(info.header_offset)
        head = self._exactly(30)
        if head[:4] != b"PK\3\4":
            raise MediaError(f"{info.filename} isn't where the IPSW says")
        self.raw.seek(info.header_offset + 30 + sum(struct.unpack_from("<HH", head, 26)) + start)
        return self._exactly

    def _exactly(self, count: int) -> bytes:
        data = bytearray()
        while len(data) < count:
            more = self.raw.read(min(count - len(data), 1 << 20))
            if not more:
                raise MediaError("the IPSW ended too early")
            data += more
        return bytes(data)


def boot_parts(ipsw: Ipsw, out: Path) -> Path:
    """A small IPSW with only what build_kernel.py reads: manifest, kernelcache, DeviceTree and trust caches."""
    keys = [k for k in ipsw.manifest if k in BOOT_PARTS or k.endswith("TrustCache")]
    out.parent.mkdir(parents=True, exist_ok=True)
    part = out.with_name(out.name + ".part")
    with zipfile.ZipFile(part, "w") as small:
        small.writestr("BuildManifest.plist", ipsw.archive.read("BuildManifest.plist"))
        for key in keys:
            small.writestr(ipsw.info(key).filename, ipsw.part(key))
    keep(part, out)
    return out


def has_boot_parts(path: Path) -> bool:
    """Whether path is what boot_parts() made, with every part in it undamaged."""
    try:
        with Ipsw(path) as small:
            for key in small.manifest:
                if key in BOOT_PARTS or key.endswith("TrustCache"):
                    small.part(key)
    except (MediaError, OSError, ValueError, KeyError, EOFError, zipfile.BadZipFile, zlib.error):
        return False
    return True


class Resume:
    """What an earlier run already finished on this target. Kept on another disk than the target."""

    def __init__(self, path: Path, target: str) -> None:
        self.path, self.data = path, {"target": target}
        try:
            old = json.loads(path.read_text())
            if old["target"] == target:
                self.data = old
        except (OSError, ValueError, KeyError, TypeError):
            pass

    def get(self, key: str):
        return self.data.get(key)

    def put(self, key: str, value) -> None:
        self.data[key] = value
        part = self.path.with_name(self.path.name + ".part")
        with part.open("w") as f:
            json.dump(self.data, f)
        keep(part, self.path)

    def start(self, target: str) -> None:
        """Nothing is finished on this target yet."""
        self.data = {"target": target}

    def forget(self) -> None:
        self.data = {"target": self.data["target"]}
        self.path.unlink(missing_ok=True)


class Sink:
    """Writes in a thread of its own, so that the drive and the network don't wait for each other."""

    def __init__(self, fd: int) -> None:
        self.fd, self.error = fd, None
        self.jobs: queue.Queue = queue.Queue(32)
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self) -> None:
        while (job := self.jobs.get()) is not None:
            try:
                if self.error is None:
                    offset, data = job
                    write_all(self.fd, data, offset)
            except OSError as error:
                self.error = error
            finally:
                self.jobs.task_done()

    def put(self, offset: int, data: bytes) -> None:
        self._check()
        self.jobs.put((offset, data))

    def flush(self) -> None:
        """Everything is on the drive afterwards."""
        self.jobs.join()
        self._check()
        try:
            os.fsync(self.fd)
        except OSError as error:
            self.error = error
        self._check()

    def close(self) -> None:
        self.jobs.put(None)
        self.thread.join()

    def _check(self) -> None:
        if self.error is not None:
            raise MediaError(f"writing failed: {self.error}", events.WRITE)


def _open_archive(ipsw: Ipsw, key: str) -> aea.Archive:
    size = ipsw.info(key).file_size
    head = ipsw.reader(key, 0)(min(size, 1 << 16))
    started, pause = time.monotonic(), 1
    while True:
        try:
            return aea.Archive(head, media.aea_key(head), size)
        except OSError as error:  # the key is on another server of Apple's
            if time.monotonic() - started > PATIENCE:
                raise MediaError(f"the key for {ipsw.info(key).filename} couldn't be fetched ({error}). Run the same "
                                 "command to resume") from None
            events.CURRENT.info(media.STEP, f"No answer from Apple's key server ({error}), trying again in {pause} s")
        time.sleep(pause)
        pause = min(2 * pause, 30)


def image_size(ipsw: Ipsw, key: str) -> int:
    """Bytes of the decrypted image."""
    return _open_archive(ipsw, key).size if media.IMAGES[key][1] else ipsw.info(key).file_size


def write_image(ipsw: Ipsw, key: str, fd: int, offset: int, resume: Resume) -> None:
    """Put a decrypted image at byte offset of fd, going on where resume says, and read it back.

    A drive that was changed since the earlier run is noticed there, and the image is written again."""
    name, pinned = media.IMAGES[key]
    resumed = bool(resume.get(key))
    if not pinned:
        data = ipsw.part(key)
        write_all(fd, data, offset)
        size, want = len(data), "sha384:" + ipsw.manifest[key]["Digest"].hex()
    else:
        archive, want = _open_archive(ipsw, key), pinned
        size = archive.size
        cursor = aea.Cursor(*resume.get(key)) if resume.get(key) else archive.start
        meter = media.Meter(f"Downloading {name}", size)
        meter.done = cursor.offset
        sink = Sink(fd)
        try:
            for at, data, finished in archive.clusters(ipsw.reader(key, cursor.archive_offset), cursor):
                sink.put(offset + at, data)
                meter.add(len(data))
                if finished:
                    sink.flush()
                    resume.put(key, list(finished))
        except aea.AeaError as error:
            if resume.get(key) in (None, list(cursor)):  # nothing new since the start: the note itself may be wrong
                resume.put(key, None)
            raise MediaError(f"{name}: {error}. Run the same command to go on") from None
        finally:
            sink.close()
    if read_back(fd, offset, size, f"Checking {name}", want.split(":")[0]) != want:
        resume.put(key, None)
        if resumed:
            events.CURRENT.warning(media.STEP, f"The drive no longer has what the last run wrote. Getting {name} again")
            return write_image(ipsw, key, fd, offset, resume)
        raise MediaError(f"{name} reads back differently from what Apple published. The drive may be faulty; run the "
                         "same command to write it again, or use another drive", events.WRITE)


def drop_cache(fd: int) -> None:
    """Make the next reads come from the drive."""
    os.fsync(fd)
    if hasattr(os, "posix_fadvise"):
        with contextlib.suppress(OSError):
            os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)


def read_back(fd: int, offset: int, size: int, label: str, algorithm: str) -> str:
    drop_cache(fd)
    h, meter, at = hashlib.new(algorithm), media.Meter(label, size), 0
    while at < size:
        data = os.pread(fd, min(media.CHUNK, size - at), offset + at)
        if not data:
            raise MediaError(f"{label}: the drive ended at byte {offset + at}", events.WRITE)
        h.update(data)
        at += len(data)
        meter.add(len(data))
    return f"{algorithm}:{h.hexdigest()}"
