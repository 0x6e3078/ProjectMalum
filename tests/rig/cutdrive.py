# SPDX-License-Identifier: MIT
"""A drive that remembers everything it was told, so that its power can be cut at any moment afterwards.

The drive is served over NBD (the protocol is public: github.com/NetworkBlockDevice/nbd, doc/proto.md), so QEMU can
use it as an SD card, NVMe or USB drive, and as_file() shows it to programs on this computer as an ordinary file.

What a power cut leaves behind follows the promise drives make: everything before the last finished flush is there,
and so is a write marked FUA. Of the later writes any may be there, in any order, or be missing. after_cut() builds
such a drive from the history. A single sector is never torn; a longer write can be, between two sectors.
"""
from __future__ import annotations

import bisect
import contextlib
import errno
import os
import random
import shutil
import socket
import struct
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from typing import NamedTuple

SECTOR = 512
WRITE, ZERO, FLUSH, NOTE = "write", "zero", "flush", "note"


class Op(NamedTuple):
    kind: str
    offset: int = 0
    length: int = 0
    source: int = -1  # which data file, and where in it
    place: int = 0
    durable: bool = False  # FUA
    note: object = None


class PowerCut(Exception):
    """The drive has no power any more."""


class Extents:
    """Which bytes of the drive come from where. Later pieces replace earlier ones."""

    def __init__(self) -> None:
        self.starts: list = []
        self.pieces: list = []  # (start, end, source, place); source -1: zeros

    def copy(self) -> Extents:
        new = Extents()
        new.starts, new.pieces = self.starts[:], self.pieces[:]
        return new

    def put(self, start: int, end: int, source: int, place: int) -> None:
        if start >= end:
            return
        low = bisect.bisect_right(self.starts, start) - 1
        if low < 0 or self.pieces[low][1] <= start:
            low += 1
        high = bisect.bisect_left(self.starts, end)
        new = []
        if low < high:
            s, e, src, at = self.pieces[low]
            if s < start:
                new.append((s, start, src, at))
        new.append((start, end, source, place))
        if low < high:
            s, e, src, at = self.pieces[high - 1]
            if e > end:
                new.append((end, e, src, at + end - s if src >= 0 else 0))
        self.pieces[low:high] = new
        self.starts[low:high] = [p[0] for p in new]

    def find(self, start: int, end: int):
        """(start, end, source, place) for the whole range; source None: not here."""
        at = start
        i = max(0, bisect.bisect_right(self.starts, start) - 1)
        while at < end:
            while i < len(self.pieces) and self.pieces[i][1] <= at:
                i += 1
            if i == len(self.pieces) or self.pieces[i][0] >= end:
                yield at, end, None, 0
                return
            s, e, src, place = self.pieces[i]
            if s > at:
                yield at, s, None, 0
                at = s
            stop = min(e, end)
            yield at, stop, src, place + at - s if src >= 0 else 0
            at = stop


class _Data:
    """A file without a name, which goes away with the last drive that needs it."""

    def __init__(self, folder: Path) -> None:
        self.fd, name = tempfile.mkstemp(dir=folder)
        os.unlink(name)

    def fileno(self) -> int:
        return self.fd

    def __del__(self) -> None:
        os.close(self.fd)


class Drive:
    """size bytes on top of an image file that is never changed, or of nothing (then it's empty).

    faults: functions of (drive, op) that are asked before each operation. They raise OSError for a drive that
    refuses, PowerCut for one that loses its power, or sleep for a slow one.
    through: it has no cache, like most SD cards. Only the write that was going on when the power went is unsure.
    """

    def __init__(self, size: int, base: Path | None = None, folder: Path | None = None, through: bool = False) -> None:
        self.size, self.base, self.through = size, base, through
        self.folder = Path(folder or tempfile.gettempdir())
        self.base_fd = os.open(base, os.O_RDONLY) if base else -1
        self.base_size = os.fstat(self.base_fd).st_size if base else 0
        self.extents, self.history, self.sources, self.faults = Extents(), [], [], []
        self.lock, self.dead, self.real_size = threading.RLock(), False, None
        self._data = _Data(self.folder)
        self.sources.append(self._data)
        self._end = 0
        self.before = Extents()  # what the drive had when this history began
        self.reads = 0

    def close(self) -> None:
        self.sources = []
        if self.base_fd >= 0:
            os.close(self.base_fd)
            self.base_fd = -1

    # ---- what the computer does

    def _check(self, op: Op) -> None:
        if self.dead:
            raise PowerCut
        for fault in self.faults:
            try:
                fault(self, op)
            except PowerCut:
                self.dead = True
                raise
        if op.offset < 0 or op.offset + op.length > self.size:
            raise OSError(errno.ENOSPC, "behind the end of the drive")

    def _spans(self, offset: int, length: int):
        """Where a range really is. A forged drive says it's bigger than it is and starts over at its front."""
        if not self.real_size:
            yield offset, 0, length
            return
        done = 0
        while done < length:
            at = (offset + done) % self.real_size
            part = min(length - done, self.real_size - at)
            yield at, done, part
            done += part

    def write(self, offset: int, data: bytes, durable: bool = False) -> None:
        with self.lock:
            durable = durable or self.through
            self._check(Op(WRITE, offset, len(data), durable=durable))
            place = self._end
            os.pwrite(self._data.fileno(), data, place)
            self._end += len(data)
            for at, skip, length in self._spans(offset, len(data)):
                self.history.append(Op(WRITE, at, length, 0, place + skip, durable))
                self.extents.put(at, at + length, 0, place + skip)

    def zero(self, offset: int, length: int, durable: bool = False) -> None:
        with self.lock:
            durable = durable or self.through
            self._check(Op(ZERO, offset, length, durable=durable))
            for at, _, part in self._spans(offset, length):
                self.history.append(Op(ZERO, at, part, durable=durable))
                self.extents.put(at, at + part, -1, 0)

    def flush(self) -> None:
        with self.lock:
            self._check(Op(FLUSH))
            self.history.append(Op(FLUSH))

    def note(self, what) -> None:
        """Something that happened elsewhere, in the order of the drive's own history."""
        with self.lock:
            self.history.append(Op(NOTE, note=what))

    def read(self, offset: int, length: int) -> bytes:
        with self.lock:
            self._check(Op("read", offset, length))
            self.reads += length
            out = bytearray(length)
            for at, skip, part in self._spans(offset, length):
                for start, end, source, place in self.extents.find(at, at + part):
                    if source is not None and source < 0:
                        continue
                    fd, where = (self.base_fd, start) if source is None else (self.sources[source].fileno(), place)
                    if fd >= 0 and (source is not None or where < self.base_size):
                        data = os.pread(fd, end - start, where)
                        begin = skip + start - at
                        out[begin:begin + len(data)] = data
            return bytes(out)

    # ---- what a power cut leaves

    def cuts(self, kind: str = FLUSH) -> list:
        """Numbers for after_cut(): how much of the history had happened."""
        return [i for i, op in enumerate(self.history) if op.kind == kind]

    def after_cut(self, count: int, keep=None, torn: random.Random | None = None) -> Drive:
        """The drive as it comes back after a power cut behind the first count operations.

        keep(op) says whether a write is there that no flush had made sure of; without it all of them are. With torn
        one of the unsure writes ends in the middle, at a sector."""
        done = self.history[:count]
        safe = max((i for i, op in enumerate(done) if op.kind == FLUSH), default=-1)
        new = Drive(self.size, self.base, self.folder, self.through)
        new.sources += self.sources
        new.extents = _moved(self.before)
        unsure = [i for i, op in enumerate(done) if i > safe and op.kind in (WRITE, ZERO) and not op.durable]
        going_on = [count - 1] if done and done[-1].kind in (WRITE, ZERO) else []
        half = torn.choice(unsure or going_on) if torn and (unsure or going_on) else None
        for i, op in enumerate(done):
            if op.kind not in (WRITE, ZERO) or i > safe and not op.durable and i != half and keep and not keep(op):
                continue
            length = op.length
            if i == half:
                length = torn.randrange(0, op.length // SECTOR + 1) * SECTOR
            new.extents.put(op.offset, op.offset + length, op.source + 1 if op.source >= 0 else -1, op.place)
        new.before = new.extents.copy()
        new.real_size = self.real_size
        return new

    def notes(self, count: int) -> list:
        """What was noted before the cut."""
        return [op.note for op in self.history[:count] if op.kind == NOTE]

    def save(self, path: Path) -> None:
        """The present contents as a sparse image file."""
        with path.open("wb") as out:
            out.truncate(self.size)
            if self.base_fd >= 0:
                _copy_sparse(self.base_fd, out.fileno(), min(self.base_size, self.size))
            for start, end, source, place in self.extents.pieces:
                for at in range(start, end, 1 << 22):
                    count = min(1 << 22, end - at)
                    data = bytes(count) if source < 0 else os.pread(self.sources[source].fileno(), count,
                                                                    place + at - start)
                    os.pwrite(out.fileno(), data, at)


def _moved(extents: Extents) -> Extents:
    """The same pieces for a drive whose own data file comes first."""
    new = Extents()
    new.starts = extents.starts[:]
    new.pieces = [(s, e, src + 1 if src >= 0 else src, at) for s, e, src, at in extents.pieces]
    return new


def _copy_sparse(source: int, target: int, size: int) -> None:
    at = 0
    while at < size:
        try:
            start = os.lseek(source, at, os.SEEK_DATA)
        except OSError:
            return
        end = min(os.lseek(source, start, os.SEEK_HOLE), size)
        for pos in range(start, end, 1 << 22):
            os.pwrite(target, os.pread(source, min(1 << 22, end - pos), pos), pos)
        at = end


# ---- faults ------------------------------------------------------------------------------------------------------

def cut_after(count: int):
    """No power once count operations that change something, or flushes, were done."""
    left = [count]

    def fault(_drive: Drive, op: Op) -> None:
        if op.kind != "read":
            left[0] -= 1
            if left[0] < 0:
                raise PowerCut
    return fault


def broken(start: int, end: int, kinds=("read", WRITE, ZERO), times: int | None = None):
    """The drive has an error between two bytes, for ever or a number of times."""
    left = [times]

    def fault(_drive: Drive, op: Op) -> None:
        if op.kind in kinds and op.offset < end and op.offset + op.length > start and left[0] != 0:
            if left[0] is not None:
                left[0] -= 1
            raise OSError(errno.EIO, "drive error")
    return fault


def slow(seconds: float, kinds=(WRITE, FLUSH)):
    def fault(_drive: Drive, op: Op) -> None:
        if op.kind in kinds:
            time.sleep(seconds)
    return fault


# ---- NBD ---------------------------------------------------------------------------------------------------------

_OPTION, _REPLY_MAGIC = b"IHAVEOPT", 0x3E889045565A9
_ACK, _INFO, _UNSUPPORTED = 1, 3, 1 << 31 | 1
_FLAGS = 1 | 4 | 8 | 32 | 64  # has flags, flush, FUA, trim, write zeroes


class Server:
    """Serves one Drive on a Unix socket until close(). on_cut is called when its power goes."""

    def __init__(self, drive: Drive, path: Path, on_cut=None) -> None:
        self.drive, self.path, self.on_cut = drive, Path(path), on_cut
        self.path.unlink(missing_ok=True)
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.bind(str(self.path))
        self.socket.listen(4)
        self.connections: list = []
        self.thread = threading.Thread(target=self._accept, daemon=True)
        self.thread.start()

    def __enter__(self) -> Server:
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def close(self) -> None:
        for s in (self.socket, *self.connections):
            with contextlib.suppress(OSError):
                s.shutdown(socket.SHUT_RDWR)
            s.close()
        self.thread.join(5)
        self.path.unlink(missing_ok=True)

    @property
    def url(self) -> str:
        return f"nbd+unix:///?socket={self.path}"

    def _accept(self) -> None:
        while True:
            try:
                connection, _ = self.socket.accept()
            except OSError:
                return
            self.connections.append(connection)
            threading.Thread(target=self._serve, args=(connection,), daemon=True).start()

    def _serve(self, connection: socket.socket) -> None:
        try:
            with connection:
                if self._greet(connection):
                    self._answer(connection)
        except PowerCut:
            for other in self.connections:
                with contextlib.suppress(OSError):
                    other.shutdown(socket.SHUT_RDWR)
            if self.on_cut:
                self.on_cut()
        except OSError:
            pass  # the computer hung up

    def _greet(self, c: socket.socket) -> bool:
        c.sendall(b"NBDMAGIC" + _OPTION + struct.pack(">H", 3))
        no_zeroes = _exactly(c, 4)[3] & 2
        while True:
            magic, option, length = struct.unpack(">8sII", _exactly(c, 16))
            if magic != _OPTION:
                return False
            data = _exactly(c, length)
            if option == 1:  # NBD_OPT_EXPORT_NAME
                c.sendall(struct.pack(">QH", self.drive.size, _FLAGS) + (b"" if no_zeroes else bytes(124)))
                return True
            if option in (6, 7):  # NBD_OPT_INFO, NBD_OPT_GO
                del data
                self._option(c, option, _INFO, struct.pack(">HQH", 0, self.drive.size, _FLAGS))
                self._option(c, option, _INFO, struct.pack(">HIII", 3, SECTOR, 4096, 1 << 25))
                self._option(c, option, _ACK)
                if option == 7:
                    return True
            elif option == 2:  # NBD_OPT_ABORT
                self._option(c, option, _ACK)
                return False
            else:
                self._option(c, option, _UNSUPPORTED)

    @staticmethod
    def _option(c: socket.socket, option: int, kind: int, data: bytes = b"") -> None:
        c.sendall(struct.pack(">QIII", _REPLY_MAGIC, option, kind, len(data)) + data)

    def _answer(self, c: socket.socket) -> None:
        drive = self.drive
        while True:
            magic, flags, kind, handle, offset, length = struct.unpack(">IHHQQI", _exactly(c, 28))
            if magic != 0x25609513:
                return
            data, code, out = _exactly(c, length) if kind == 1 else b"", 0, b""
            try:
                if kind == 0:
                    out = drive.read(offset, length)
                elif kind == 1:
                    drive.write(offset, data, bool(flags & 1))
                elif kind == 2:
                    return
                elif kind == 3:
                    drive.flush()
                elif kind in (4, 6):  # trim, write zeroes
                    drive.zero(offset, length, bool(flags & 1))
                else:
                    code = errno.EINVAL
            except OSError as error:
                code, out = error.errno or errno.EIO, b""
            c.sendall(struct.pack(">IIQ", 0x67446698, code, handle) + out)


def _exactly(c: socket.socket, count: int) -> bytes:
    data = bytearray()
    while len(data) < count:
        more = c.recv(min(count - len(data), 1 << 20))
        if not more:
            raise OSError("closed")
        data += more
    return bytes(data)


def can_show_files() -> bool:
    return bool(shutil.which("qemu-storage-daemon") and shutil.which("fusermount3") and os.path.exists("/dev/fuse"))


@contextlib.contextmanager
def as_file(drive: Drive):
    """The path of a file that is this drive. Each write and fsync() of a program arrives here as it is."""
    with tempfile.TemporaryDirectory(prefix="rig") as folder:
        path, ready = Path(folder, "drive"), Path(folder, "pid")
        path.touch()
        with Server(drive, Path(folder, "nbd")) as server:
            daemon = subprocess.Popen(
                ["qemu-storage-daemon", "--blockdev",
                 f"driver=nbd,node-name=d,server.type=unix,server.path={server.path},cache.direct=on,cache.no-flush=off",
                 "--export", f"type=fuse,id=e,node-name=d,mountpoint={path},writable=on,allow-other=off",
                 "--pidfile", str(ready)],
                stdin=subprocess.DEVNULL)
            try:
                for _ in range(500):
                    if ready.exists() or daemon.poll() is not None:
                        break
                    time.sleep(0.01)
                if path.stat().st_size != drive.size:
                    raise OSError("qemu-storage-daemon doesn't show the drive")
                yield path
            finally:
                daemon.terminate()
                try:
                    daemon.wait(5)
                except subprocess.TimeoutExpired:  # it keeps trying to flush to a drive that refuses
                    daemon.kill()
                    daemon.wait()
                # A program that was still looking at it keeps the mount. Without one this fails, and that's fine.
                subprocess.run(["fusermount3", "-u", "-z", str(path)], capture_output=True)
