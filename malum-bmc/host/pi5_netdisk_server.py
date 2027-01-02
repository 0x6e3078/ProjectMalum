#!/usr/bin/env python3
"""
pi5_netdisk_server.py: serve a disk image file to the Pi 5 over the direct Ethernet cable
(malum_netdisk=1 or 2; client: malum-kext/netdisk_core.hpp, which also describes the protocol).

    python pi5_netdisk_server.py IMAGE --overlay DIR   base image stays untouched, writes go to DIR
    python pi5_netdisk_server.py IMAGE --direct        writes go into IMAGE itself
    python pi5_netdisk_server.py IMAGE --read-only
    python pi5_netdisk_server.py NEW --create 32G      make an empty sparse image and stop
    python pi5_netdisk_server.py NEW --import OLD      make a sparse copy of OLD and stop

What is promised to the client:
  - WRITE is answered after the data was written to the file, so killing or crashing this program
    loses nothing: start it again with the same arguments and the Pi carries on.
  - FLUSH is answered after the data is on the PC's disk (FlushFileBuffers / fsync).
  - If Windows itself went down while a Pi was attached, writes after the last FLUSH may be gone.
    The disk then gets a new id, and a Pi that is still running stops using it instead of carrying
    on with a damaged disk. A freshly booted Pi sees an ordinary power cut.
  - When the PC's disk is nearly full, writes wait (the Pi hangs, with a message here) until there
    is space again. They are never failed or dropped.

The socket is bound to one address of the cable, never to Wi-Fi. Python standard library only.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import secrets
import shutil
import socket
import struct
import sys
import time
import zlib
from pathlib import Path

WINDOWS = sys.platform == "win32"

MAGIC, VERSION, SECTOR = 0x31444E4D, 1, 512
HELLO, READ, WRITE, FLUSH, BYE, REPLY = 1, 2, 3, 4, 5, 0x80
OK, BAD_RANGE, IO_ERROR, READ_ONLY, NO_SESSION, REFUSED = range(6)
HEAD = struct.Struct("<IBBHIIIIQII")  # magic op status frag session epoch id floor lba bytes have
CRC = struct.Struct("<I")
HELLO_BODY = struct.Struct("<QQII24s")  # disk_id sectors version flags name
HEAD_LEN = HEAD.size + CRC.size
PAYLOAD = 1500 - 20 - 8 - HEAD_LEN
CHUNK = 32768
DATAGRAM = HEAD_LEN + PAYLOAD
UDP_SEND_SEGMENT = (socket.IPPROTO_UDP, 2) if WINDOWS else (17, 103)  # UDP_SEND_MSG_SIZE / UDP_SEGMENT
assert HEAD_LEN == 44 and PAYLOAD == 1428


def log(msg: str) -> None:
    print(f"[NETDISK] {time.strftime('%H:%M:%S')} {msg}", flush=True)


def boot_id() -> str:
    """Changes when the PC restarts; unwritten file cache does not survive that."""
    if not WINDOWS:
        return Path("/proc/sys/kernel/random/boot_id").read_text().strip()
    import ctypes

    # KUSER_SHARED_DATA.BootId, set by the kernel at every start. (The BootId in the registry belongs
    # to the prefetcher and can lag behind.)
    return f"windows-{ctypes.c_uint32.from_address(0x7FFE0000 + 0x2C4).value}"


def open_exclusive(path: Path, write: bool, create: bool = False) -> int:
    """Open so that nobody else can write the file; a writer keeps everybody else out."""
    if not WINDOWS:
        import fcntl

        fd = os.open(path, (os.O_RDWR if write else os.O_RDONLY) | (os.O_CREAT if create else 0), 0o644)
        try:
            fcntl.flock(fd, (fcntl.LOCK_EX if write else fcntl.LOCK_SH) | fcntl.LOCK_NB)
        except OSError:
            os.close(fd)
            raise SystemExit(f"{path} is in use by another program") from None
        return fd
    import ctypes
    import msvcrt
    from ctypes import wintypes

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    access = 0x80000000 | (0x40000000 if write else 0)
    share = 0 if write else 1  # FILE_SHARE_READ
    handle = k32.CreateFileW(str(path), access, share, None, 4 if create else 3, 0x80, None)
    if handle == wintypes.HANDLE(-1).value:
        err = ctypes.get_last_error()
        if err == 32:
            raise SystemExit(f"{path} is in use by another program")
        raise SystemExit(f"cannot open {path}: {ctypes.FormatError(err)}")
    if write:
        got = wintypes.DWORD()
        k32.DeviceIoControl.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                                        ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD),
                                        ctypes.c_void_p]
        if create and not k32.DeviceIoControl(handle, 0x900C4, None, 0, None, 0, ctypes.byref(got), None):
            raise SystemExit(f"{path}: this drive cannot hold sparse files")  # FSCTL_SET_SPARSE
    return msvcrt.open_osfhandle(handle, (os.O_RDWR if write else os.O_RDONLY) | os.O_BINARY)


def set_size(fd: int, size: int) -> None:
    if not WINDOWS:
        os.ftruncate(fd, size)
        return
    import ctypes
    import msvcrt
    from ctypes import wintypes

    # os.ftruncate() writes zeros over the whole new length on Windows, which fills the PC's disk.
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.SetFileInformationByHandle.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    end = ctypes.c_int64(size)
    if not k32.SetFileInformationByHandle(msvcrt.get_osfhandle(fd), 6, ctypes.byref(end), 8):  # FileEndOfFileInfo
        raise ctypes.WinError(ctypes.get_last_error())


def read_at(fd: int, offset: int, size: int) -> bytes:
    os.lseek(fd, offset, os.SEEK_SET)
    parts = []
    while size:
        part = os.read(fd, size)
        if not part:
            raise OSError("read past the end of the file")
        parts.append(part)
        size -= len(part)
    return parts[0] if len(parts) == 1 else b"".join(parts)


def write_at(fd: int, offset: int, data: bytes | memoryview) -> None:
    os.lseek(fd, offset, os.SEEK_SET)
    view = memoryview(data)
    while view:
        view = view[os.write(fd, view):]


def write_file_durably(path: Path, data: bytes) -> None:
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


class State:
    """<name>.netdisk.json: the disk id, and whether it may have lost acknowledged writes."""

    def __init__(self, path: Path, facts: dict) -> None:
        self.path = path
        self.boot = boot_id()
        old = json.loads(path.read_text()) if path.is_file() else {}
        self.disk_id = old.get("disk_id", 0)
        self.active = bool(old.get("active"))
        why = ""
        if not self.disk_id:
            why = "first use"
        elif self.active and old.get("boot") != self.boot:
            why = "the PC restarted while a Pi was attached"
        elif any(old.get("facts", {}).get(k) != v for k, v in facts.items()):
            why = "the image file was replaced or changed"
        if why:
            self.disk_id = secrets.randbits(63) | 1
            self.active = False
            log(f"new disk id ({why})")
        self.facts = facts
        self.save()

    def save(self) -> None:
        data = {"disk_id": self.disk_id, "active": self.active, "boot": self.boot, "facts": self.facts}
        write_file_durably(self.path, json.dumps(data, indent=1).encode())

    def set_active(self, active: bool) -> None:
        if active != self.active:
            self.active = active
            self.save()


def file_facts(path: Path, with_time: bool) -> dict:
    st = path.stat()
    facts = {"size": st.st_size, "file": st.st_ino}
    if with_time:
        facts["mtime_ns"] = st.st_mtime_ns
    return facts


class DirectDisk:
    def __init__(self, image: Path, read_only: bool) -> None:
        self.read_only = read_only
        self.fd = open_exclusive(image, write=not read_only)
        self.size = os.fstat(self.fd).st_size
        self.state = State(image.with_name(image.name + ".netdisk.json"), file_facts(image, False))
        self.space_path = image

    def read(self, offset: int, size: int) -> bytes:
        return read_at(self.fd, offset, size)

    def write(self, offset: int, data: bytes | memoryview) -> None:
        write_at(self.fd, offset, data)

    def flush(self) -> None:
        if not self.read_only:
            os.fsync(self.fd)

    def close(self) -> None:
        self.flush()
        os.close(self.fd)


class OverlayDisk:
    """The base is only read. Written sectors live in a sparse file of the same size (.ovl); .map has
    one bit for each sector that is there.

    A bit reaches .map only in flush(), after the data it stands for is on the disk. Until then it is
    in .new, a log that is good for a restart of this program but thrown away after a restart of the
    PC: those sectors then read as they were before, like writes a real disk had not finished."""

    read_only = False
    PAGE = 4096
    ENTRY = struct.Struct("<QII")

    def __init__(self, base: Path, folder: Path) -> None:
        folder.mkdir(parents=True, exist_ok=True)
        stem = folder / base.name
        paths = [stem.with_name(stem.name + ext) for ext in (".ovl", ".map", ".new")]
        self.space_path = paths[0]
        self.base = open_exclusive(base, write=False)
        self.size = os.fstat(self.base).st_size
        state_path = stem.with_name(stem.name + ".netdisk.json")
        facts = file_facts(base, True)
        existing = [p for p in [*paths, state_path] if p.exists()]
        if existing:
            if len(existing) != 4:
                raise SystemExit(f"{folder}: incomplete overlay; start over with --fresh")
            if json.loads(state_path.read_text()).get("facts") != facts:
                raise SystemExit(f"{base} changed since this overlay was made; the overlay is useless now. "
                                 "Start over with --fresh")
        self.fd, self.map_fd, self.new_fd = (open_exclusive(p, True, create=True) for p in paths)
        map_bytes = (self.size // SECTOR + 7) // 8
        if os.fstat(self.fd).st_size != self.size:
            set_size(self.fd, self.size)
        if os.fstat(self.map_fd).st_size != map_bytes:
            set_size(self.map_fd, map_bytes)
        self.map = bytearray(read_at(self.map_fd, 0, map_bytes))
        self.dirty: set[int] = set()
        log_data = read_at(self.new_fd, 0, os.fstat(self.new_fd).st_size)
        tag = zlib.crc32(boot_id().encode())
        kept = 0
        for at in range(0, len(log_data) - self.ENTRY.size + 1, self.ENTRY.size):
            first, count, check = self.ENTRY.unpack_from(log_data, at)
            if check != zlib.crc32(log_data[at:at + 12], tag):
                break
            self.mark(first, count)
            kept += 1
        self.tag = tag
        self.new_at = kept * self.ENTRY.size
        self.state = State(state_path, facts)
        if log_data:
            log(f"overlay: {kept} unflushed entries kept, {len(log_data) // self.ENTRY.size - kept} dropped")
            self.flush()

    def bits(self, first: int, count: int) -> tuple[int, int]:
        lo, hi = first // 8, (first + count + 7) // 8
        return int.from_bytes(self.map[lo:hi], "little") >> (first % 8) & ((1 << count) - 1), (1 << count) - 1

    def mark(self, first: int, count: int) -> None:
        lo, hi = first // 8, (first + count + 7) // 8
        value = int.from_bytes(self.map[lo:hi], "little") | ((1 << count) - 1) << (first % 8)
        self.map[lo:hi] = value.to_bytes(hi - lo, "little")
        self.dirty.update(range(lo // self.PAGE, (hi - 1) // self.PAGE + 1))

    def read(self, offset: int, size: int) -> bytes:
        first, count = offset // SECTOR, size // SECTOR
        have, full = self.bits(first, count)
        if have == full:
            return read_at(self.fd, offset, size)
        if not have:
            return read_at(self.base, offset, size)
        parts, at = [], 0
        while at < count:
            ours = have >> at & 1
            end = at + 1
            while end < count and have >> end & 1 == ours:
                end += 1
            parts.append(read_at(self.fd if ours else self.base, offset + at * SECTOR, (end - at) * SECTOR))
            at = end
        return b"".join(parts)

    def write(self, offset: int, data: bytes | memoryview) -> None:
        first, count = offset // SECTOR, len(data) // SECTOR
        write_at(self.fd, offset, data)
        have, full = self.bits(first, count)
        if have != full:
            entry = struct.pack("<QI", first, count)
            write_at(self.new_fd, self.new_at, entry + CRC.pack(zlib.crc32(entry, self.tag)))
            self.new_at += self.ENTRY.size
            self.mark(first, count)

    def flush(self) -> None:
        os.fsync(self.fd)
        if self.dirty:
            for page in sorted(self.dirty):
                write_at(self.map_fd, page * self.PAGE, self.map[page * self.PAGE:(page + 1) * self.PAGE])
            os.fsync(self.map_fd)
            self.dirty.clear()
        if self.new_at:
            set_size(self.new_fd, 0)
            self.new_at = 0

    def close(self) -> None:
        self.flush()
        for fd in (self.fd, self.map_fd, self.new_fd, self.base):
            os.close(fd)


class Server:
    IDLE_REBIND_S = 5

    def __init__(self, disk, address: tuple[str, int], client_ip: str, name: str, reserve: int) -> None:
        self.disk, self.address, self.client_ip, self.reserve = disk, address, client_ip, reserve
        self.name = name.encode("ascii", "replace")[:23]
        self.epoch = secrets.randbits(31) | 1
        self.session = 0
        self.retired: set[int] = set()
        self.floor = 0
        self.done: dict[int, int] = {}  # finished WRITE/FLUSH ids at or above the floor
        self.partial: dict[int, list] = {}
        self.stuck_until = 0.0
        self.count = dict.fromkeys(("read", "write", "flush", "repeat", "bad"), 0)
        self.reported = dict(self.count)
        self.report_at = time.monotonic() + 10
        self.open()

    def open(self) -> None:
        self.sock = bind(*self.address)
        try:
            self.sock.setsockopt(*UDP_SEND_SEGMENT, DATAGRAM)
            self.segments = True
        except OSError:
            self.segments = False

    def reply(self, addr, op: int, status: int, ident: int, lba: int = 0, size: int = 0, body: bytes = b"") -> None:
        head = HEAD.pack(MAGIC, op | REPLY, status, 0, self.session, self.epoch, ident, 0, lba, size, 0)
        self.send(head + CRC.pack(zlib.crc32(body, zlib.crc32(head))) + body, addr)

    def send(self, data: bytes, addr) -> None:
        try:
            self.sock.sendto(data, addr)
        except OSError:
            pass  # cable out or no buffer: the client asks again

    def send_data(self, addr, ident: int, lba: int, data: bytes, have: int) -> None:
        out = []
        size = len(data)
        for frag in range((size + PAYLOAD - 1) // PAYLOAD):
            if have >> frag & 1:
                continue
            body = data[frag * PAYLOAD:(frag + 1) * PAYLOAD]
            head = HEAD.pack(MAGIC, READ | REPLY, OK, frag, self.session, self.epoch, ident, 0, lba, size, 0)
            out += (head, CRC.pack(zlib.crc32(body, zlib.crc32(head))), body)
        if self.segments:  # the network stack cuts this into DATAGRAM sized packets; only the last is shorter
            self.send(b"".join(out), addr)
        else:
            for i in range(0, len(out), 3):
                self.send(b"".join(out[i:i + 3]), addr)

    def no_space(self) -> bool:
        """True while the PC's disk is nearly full. Checked at most once a second."""
        now = time.monotonic()
        if now < self.stuck_until:
            return self.full
        self.stuck_until = now + 1
        free = shutil.disk_usage(self.disk.space_path.parent).free
        self.full = free < self.reserve
        if self.full:
            log(f"WRITES ARE WAITING: only {free >> 20} MiB free on the PC, {self.reserve >> 20} MiB kept back. "
                "Make room and the Pi carries on.")
        return self.full

    full = False

    def hello(self, addr, session: int, ident: int, body: bytes) -> None:
        if len(body) != HELLO_BODY.size:
            return
        want, _, version, _, _ = HELLO_BODY.unpack(body)
        state = self.disk.state
        accept = version == VERSION and session not in self.retired
        if accept and session != self.session:
            if want:  # a running Pi that knew an earlier server
                accept = want == state.disk_id and not self.session
            if accept:
                if self.session:
                    self.retired.add(self.session)
                    self.disk.flush()
                self.session, self.floor = session, 0
                self.done.clear()
                self.partial.clear()
                if not self.disk.read_only:
                    state.set_active(True)
                log(f"Pi {'reconnected' if want else 'connected'} from {addr[0]}, session {session:08x}")
        elif accept and want not in (0, state.disk_id):
            accept = False
        if not accept:
            log(f"refused {addr[0]} session {session:08x}: version {version}, disk id "
                f"{'matches' if want == state.disk_id else 'differs'}, "
                f"{'old session' if session in self.retired else 'another session is active'}")
        info = HELLO_BODY.pack(state.disk_id, self.disk.size // SECTOR, VERSION, int(self.disk.read_only), self.name)
        head = HEAD.pack(MAGIC, HELLO | REPLY, OK if accept else REFUSED, 0, session, self.epoch, ident, 0, 0, 0, 0)
        self.send(head + CRC.pack(zlib.crc32(info, zlib.crc32(head))) + info, addr)

    def finish(self, addr, op: int, ident: int, status: int) -> None:
        self.done[ident] = status
        self.reply(addr, op, status, ident)

    def handle(self, packet: bytes, addr) -> None:
        if addr[0] != self.client_ip or len(packet) < HEAD_LEN:
            return
        magic, op, _, frag, session, epoch, ident, floor, lba, size, have = HEAD.unpack_from(packet)
        body = packet[HEAD_LEN:]
        if magic != MAGIC or CRC.unpack_from(packet, HEAD.size)[0] != zlib.crc32(body, zlib.crc32(packet[:HEAD.size])):
            self.count["bad"] += 1
            return
        if op == HELLO:
            self.hello(addr, session, ident, body)
            return
        if session != self.session or epoch != self.epoch:
            head = HEAD.pack(MAGIC, op | REPLY, NO_SESSION, 0, session, self.epoch, ident, 0, 0, 0, 0)
            self.send(head + CRC.pack(zlib.crc32(head)), addr)
            return
        if floor > self.floor:
            self.floor = floor
            for table in (self.done, self.partial):
                for old in [i for i in table if i < floor]:
                    del table[old]
        if ident < self.floor:
            self.count["repeat"] += 1
            return
        if ident in self.done:
            self.count["repeat"] += 1
            self.reply(addr, op, self.done[ident], ident)
            return
        if op in (READ, WRITE) and (not 0 < size <= CHUNK or size % SECTOR or lba * SECTOR + size > self.disk.size):
            self.finish(addr, op, ident, BAD_RANGE)
        elif op == READ:
            self.count["read"] += size
            try:
                self.send_data(addr, ident, lba, self.disk.read(lba * SECTOR, size), have)
            except OSError as e:
                log(f"read error at sector {lba}: {e}")
                self.reply(addr, op, IO_ERROR, ident)
        elif op == WRITE:
            self.write(addr, ident, frag, lba, size, body)
        elif op == FLUSH or op == BYE:
            self.count["flush"] += 1
            try:
                self.disk.flush()
            except OSError as e:
                log(f"flush error: {e}")
                self.finish(addr, op, ident, IO_ERROR)
                return
            if op == BYE and not self.disk.read_only:
                self.disk.state.set_active(False)
            self.finish(addr, op, ident, OK)
            if op == BYE:
                log("Pi said goodbye: everything is written, the image is complete")

    def write(self, addr, ident: int, frag: int, lba: int, size: int, body: bytes) -> None:
        if self.disk.read_only:
            self.finish(addr, WRITE, ident, READ_ONLY)
            return
        at = frag * PAYLOAD
        if len(body) != min(PAYLOAD, size - at):
            return
        entry = self.partial.get(ident)
        if entry is None:
            entry = self.partial[ident] = [bytearray(size), 0]
        elif entry[1] >> frag & 1:
            self.count["repeat"] += 1
        entry[0][at:at + len(body)] = body
        entry[1] |= 1 << frag
        if entry[1] != (1 << (size + PAYLOAD - 1) // PAYLOAD) - 1 or self.no_space():
            return
        try:
            self.disk.state.set_active(True)
            self.disk.write(lba * SECTOR, entry[0])
        except OSError as e:
            log(f"write error at sector {lba}, waiting for the Pi to repeat it: {e}")
            return
        del self.partial[ident]
        self.count["write"] += size
        self.finish(addr, WRITE, ident, OK)

    def report(self) -> None:
        now = time.monotonic()
        if now < self.report_at:
            return
        self.report_at = now + 10
        if self.count != self.reported:
            c, o = self.count, self.reported
            log(f"10 s: read {(c['read'] - o['read']) / 1e6:.1f} MB, written {(c['write'] - o['write']) / 1e6:.1f} MB, "
                f"{c['flush'] - o['flush']} flushes, {c['repeat'] - o['repeat']} repeats, {c['bad'] - o['bad']} damaged")
            self.reported = dict(c)

    def run(self) -> None:
        idle = 0
        while True:
            try:
                packet, addr = self.sock.recvfrom(2048)
                idle = 0
            except TimeoutError:
                self.report()
                idle += 1
                if idle == self.IDLE_REBIND_S:
                    # The link drops at every Pi boot, and Windows then takes the address away for a
                    # moment. A fresh socket is sure to be on the address that came back.
                    self.sock.close()
                    self.open()
                    idle = 0
                continue
            except OSError:  # Windows reports a client that went away, or a pulled cable, here
                time.sleep(0.01)
                continue
            self.handle(packet, addr)
            self.report()


def parse_size(text: str) -> int:
    m = re.fullmatch(r"(\d+)([KMGT]?)", text.upper())
    if not m:
        raise argparse.ArgumentTypeError("use a number with K, M, G or T")
    return int(m[1]) << (10 * " KMGT".index(m[2] or " "))


def make_image(path: Path, size: int, source: Path | None) -> None:
    if path.exists():
        raise SystemExit(f"{path} exists already")
    fd = open_exclusive(path, True, create=True)
    if source:
        size = source.stat().st_size
    if size == 0 or size % SECTOR:
        raise SystemExit("the size must be a multiple of 512 bytes")
    set_size(fd, size)
    kept = 0
    if source:
        zero = bytes(1 << 20)
        with open(source, "rb") as f:
            at = 0
            while block := f.read(1 << 20):
                if block != zero[:len(block)]:
                    for sub in range(0, len(block), 65536):
                        part = block[sub:sub + 65536]
                        if part != zero[:len(part)]:
                            write_at(fd, at + sub, part)
                            kept += len(part)
                at += len(block)
    os.fsync(fd)
    os.close(fd)
    log(f"{path}: {size / 1e9:.1f} GB, {kept / 1e9:.1f} GB used")


def bind(ip: str, port: int) -> socket.socket:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if WINDOWS:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    if sys.platform == "linux":
        try:
            sock.setsockopt(socket.SOL_SOCKET, 33, 8 << 20)  # SO_RCVBUFFORCE, for root
        except OSError:
            pass
    if sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF) < 2 << 20:  # 16 writes in flight need about 1 MB
        log("the receive buffer is small, so writes will be slow; on Linux: sysctl net.core.rmem_max=8388608")
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8 << 20)
    waiting = False
    while True:
        try:
            sock.bind((ip, port))
            break
        except OSError as e:
            if not waiting:
                log(f"cannot use {ip}:{port} yet ({e}); is the cable in and the Pi on? Trying again")
                waiting = True
            time.sleep(1)
    sock.settimeout(1.0)
    return sock


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("image", type=Path)
    how = ap.add_mutually_exclusive_group(required=True)
    how.add_argument("--overlay", type=Path, metavar="DIR")
    how.add_argument("--direct", action="store_true")
    how.add_argument("--read-only", action="store_true")
    how.add_argument("--create", type=parse_size, metavar="SIZE")
    how.add_argument("--import", type=Path, dest="source", metavar="OLD")
    ap.add_argument("--fresh", action="store_true", help="with --overlay: throw the old overlay away first")
    ap.add_argument("--bind", default="192.168.77.1", help="address on the cable (default %(default)s)")
    ap.add_argument("--client", default="192.168.77.3", help="the disk's own address on the Pi")
    ap.add_argument("--port", type=int, default=7750)
    ap.add_argument("--reserve", type=parse_size, default=10 << 30, help="keep this much of the PC's disk free (10G)")
    args = ap.parse_args()

    if args.create or args.source:
        make_image(args.image, args.create or 0, args.source)
        return
    if not re.fullmatch(r"(192\.168\.77|127\.0\.0)\.\d{1,3}", args.bind):
        raise SystemExit(f"--bind {args.bind}: only an address of the direct cable (192.168.77.x) is allowed")
    if args.fresh:
        if not args.overlay:
            raise SystemExit("--fresh needs --overlay")
        for ext in (".ovl", ".map", ".new", ".netdisk.json"):
            (args.overlay / (args.image.name + ext)).unlink(missing_ok=True)
    disk = OverlayDisk(args.image, args.overlay) if args.overlay else DirectDisk(args.image, args.read_only)
    if disk.size == 0 or disk.size % SECTOR:
        raise SystemExit(f"{args.image}: the size must be a multiple of 512 bytes")
    if WINDOWS:  # no sleep while the Pi's disk lives here; ends with this program, changes no setting
        import ctypes

        ctypes.windll.kernel32.SetThreadExecutionState(0x80000001)
    server = Server(disk, (args.bind, args.port), args.client, args.image.stem, args.reserve)
    log(f"{args.image} ({disk.size / 1e9:.1f} GB, {'read-only' if disk.read_only else 'overlay' if args.overlay else 'DIRECT'})"
        f" on {args.bind}:{args.port} for {args.client}, epoch {server.epoch:08x}")
    try:
        server.run()
    except KeyboardInterrupt:
        log("stopping")
    finally:
        disk.close()


if __name__ == "__main__":
    main()
