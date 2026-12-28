#!/usr/bin/env python3
"""Network disk: the kext's client against the real server program over a bad cable, with either side
killed, and the server's files after a simulated PC power cut."""
from __future__ import annotations

import importlib.util
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

import source_tree

REPO_ROOT = Path(__file__).resolve().parent.parent
SERVER = REPO_ROOT / "malum-bmc" / "host" / "pi5_netdisk_server.py"
DRIVER = Path(__file__).resolve().parent / "netdisk_driver.cpp"
SIZE = 8 << 20

spec = importlib.util.spec_from_file_location("pi5_netdisk_server", SERVER)
assert spec and spec.loader
netdisk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(netdisk)


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@unittest.skipUnless(sys.platform == "linux", "the simulation needs Linux")
class TestSimulation(unittest.TestCase):
    _tmp: tempfile.TemporaryDirectory[str]
    exe: Path

    @classmethod
    def setUpClass(cls) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if cxx is None:
            raise unittest.SkipTest("no C++ compiler (clang++ or g++)")
        cls._tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls._tmp.name) / "netdisk_driver"
        cmd = [cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
               *source_tree.KEXT.includes, str(DRIVER), "-o", str(cls.exe)]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            cls._tmp.cleanup()
            raise AssertionError(proc.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        self.image = self.dir / "disk.img"
        self.empty_image()
        self.port = free_port()
        self.log = self.dir / "client.log"
        self.server: subprocess.Popen[bytes] | None = None
        self.addCleanup(self.stop_server)

    def empty_image(self) -> None:
        with open(self.image, "wb") as f:
            f.truncate(SIZE)

    def start_server(self, *how: str) -> None:
        self.server = subprocess.Popen(
            [sys.executable, str(SERVER), str(self.image), *how, "--bind", "127.0.0.1", "--client", "127.0.0.2",
             "--port", str(self.port), "--reserve", "1M"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def stop_server(self) -> None:
        if self.server:
            self.server.kill()
            self.server.wait()
            self.server = None

    def client(self, seed: int, ops: int, loss: int, dup: int, delay: int) -> subprocess.Popen[str]:
        args = [str(self.exe), "run", str(self.port), str(self.log), *map(str, (seed, ops, loss, dup, delay))]
        return subprocess.Popen(args, stdout=subprocess.PIPE, text=True)

    def finish(self, client: subprocess.Popen[str], code: int = 0) -> str:
        out = client.communicate(timeout=120)[0]
        self.assertEqual(client.returncode, code, out)
        return out

    def verify(self, level: str) -> None:
        proc = subprocess.run([str(self.exe), "verify", str(self.port), str(self.log), level],
                              capture_output=True, text=True, timeout=120, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_frames(self) -> None:
        proc = subprocess.run([str(self.exe), "frames"], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_clean_cable(self) -> None:
        for how in (["--direct"], ["--overlay", str(self.dir / "o")]):
            self.empty_image()
            self.start_server(*how)
            self.finish(self.client(1, 3000, 0, 0, 0))
            self.verify("acked")
            self.stop_server()

    def test_bad_cable(self) -> None:
        self.start_server("--overlay", str(self.dir / "o"))
        out = self.finish(self.client(2, 1500, 3, 10, 20))
        self.assertNotIn("lost=0 ", out)
        self.verify("acked")
        self.assertEqual(self.image.read_bytes().strip(b"\0"), b"", "the base image was written")

    def test_server_killed_again_and_again(self) -> None:
        for how in (["--direct"], ["--overlay", str(self.dir / "o")]):
            self.empty_image()
            self.start_server(*how)
            client = self.client(3, 4000, 1, 5, 10)
            assert client.stdout
            self.assertEqual(client.stdout.readline(), "ATTACHED\n")
            kills = 0
            rng = random.Random(3)
            while client.poll() is None and kills < 8:
                time.sleep(rng.uniform(0.05, 0.4))
                self.stop_server()
                kills += 1
                time.sleep(rng.uniform(0, 0.3))
                self.start_server(*how)
            self.assertGreater(kills, 2)
            self.finish(client)
            self.verify("acked")
            self.stop_server()

    def test_pi_power_cut(self) -> None:
        self.start_server("--direct")
        for seed in range(4):
            client = self.client(10 + seed, 100000, 1, 5, 10)
            assert client.stdout
            client.stdout.readline()
            time.sleep(0.5)
            client.send_signal(signal.SIGKILL)
            client.communicate()
            self.verify("acked")
            self.stop_server()
            self.empty_image()
            self.start_server("--direct")

    def test_changed_disk_is_refused_by_a_running_client(self) -> None:
        self.start_server("--direct")
        client = self.client(5, 1000000, 0, 0, 0)
        assert client.stdout
        client.stdout.readline()
        time.sleep(0.2)
        self.stop_server()
        fresh = self.dir / "new.img"  # another file under the same name
        with open(fresh, "wb") as f:
            f.truncate(SIZE)
        os.replace(fresh, self.image)
        self.start_server("--direct")
        self.assertIn("ENDED", self.finish(client, 3))

    def test_read_only(self) -> None:
        self.start_server("--read-only")
        self.assertIn("status=3", self.finish(self.client(6, 100, 0, 0, 0), 3))


class PowerCut:
    """Records what the server's files get, and what of it is safe after a power cut."""

    def __init__(self) -> None:
        self.names: dict[int, Path] = {}
        self.durable: dict[Path, bytearray] = {}
        self.pending: dict[Path, list[tuple[int, bytes] | int]] = {}

    def opened(self, fd: int, path: Path, write: bool) -> None:
        self.names[fd] = path
        if not write:
            return
        self.durable.setdefault(path, bytearray(path.read_bytes()))
        self.pending.setdefault(path, [])

    def apply(self, path: Path, op: tuple[int, bytes] | int, rng: random.Random | None = None) -> None:
        data = self.durable[path]
        if isinstance(op, int):
            del data[op:]
            data.extend(bytes(op - len(data)))
            return
        offset, body = op
        for at in range(0, len(body), 512):  # sectors reach the disk one by one, in any order
            if rng and rng.random() < 0.5:
                continue
            piece = body[at:at + 512]
            end = offset + at + len(piece)
            if end > len(data):
                data.extend(bytes(end - len(data)))
            data[offset + at:end] = piece

    def fsync(self, fd: int) -> None:
        path = self.names[fd]
        for op in self.pending[path]:
            self.apply(path, op)
        self.pending[path].clear()

    def cut(self, rng: random.Random) -> None:
        for path, ops in self.pending.items():
            for op in ops:
                if not isinstance(op, int) or rng.random() < 0.5:
                    self.apply(path, op, rng)
            path.write_bytes(self.durable[path])


@unittest.skipUnless(sys.platform == "linux", "uses Linux file locks")
class TestPcPowerCut(unittest.TestCase):
    """Sectors flushed before the cut must be there; every other sector may be old or new, never junk."""

    def round(self, seed: int, overlay: bool) -> None:
        rng = random.Random(seed)
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            base = folder / "base.img"
            sectors = 2048
            base.write_bytes(b"".join(i.to_bytes(4, "little") * 128 for i in range(sectors)))
            before = base.read_bytes()
            make = (lambda: netdisk.OverlayDisk(base, folder / "o")) if overlay else (
                lambda: netdisk.DirectDisk(base, False))
            boot = "first"
            now = [{before[i * 512:(i + 1) * 512]} for i in range(sectors)]  # contents each sector may have
            last_id = 0
            for _ in range(3):
                fs = PowerCut()
                real_open, real_write = netdisk.open_exclusive, netdisk.write_at
                real_sync, real_cut = os.fsync, netdisk.set_size

                def opener(path, write, create=False):
                    fd = real_open(path, write, create)
                    fs.opened(fd, path, write)
                    return fd

                def writer(fd, offset, data):
                    fs.pending[fs.names[fd]].append((offset, bytes(data)))
                    real_write(fd, offset, data)

                def sync(fd):
                    if fd in fs.names:
                        fs.fsync(fd)
                    real_sync(fd)

                def truncate(fd, size):
                    fs.pending[fs.names[fd]].append(size)
                    real_cut(fd, size)

                with mock.patch.object(netdisk, "open_exclusive", opener), \
                        mock.patch.object(netdisk, "write_at", writer), \
                        mock.patch.object(netdisk, "boot_id", lambda: boot), \
                        mock.patch.object(os, "fsync", sync), mock.patch.object(netdisk, "set_size", truncate):
                    disk = make()
                    self.assertNotEqual(disk.state.disk_id, last_id, "a cut must change the disk id")
                    last_id = disk.state.disk_id
                    disk.state.set_active(True)
                    for i in range(sectors):
                        got = disk.read(i * 512, 512)
                        self.assertIn(got, now[i], f"seed {seed} sector {i}")
                        now[i] = {got}
                    live = [next(iter(s)) for s in now]
                    for _ in range(rng.randrange(120)):
                        if rng.random() < 0.08:
                            disk.flush()
                            now = [{c} for c in live]
                            continue
                        count = rng.randrange(1, 65)
                        first = rng.randrange(sectors - count)
                        data = b"".join(rng.randbytes(4) * 128 for _ in range(count))
                        disk.write(first * 512, data)
                        for k in range(count):
                            live[first + k] = data[k * 512:(k + 1) * 512]
                            now[first + k].add(live[first + k])
                        self.assertEqual(disk.read(first * 512, len(data)), data)
                    for fd in fs.names:
                        os.close(fd)
                    fs.cut(rng)
                if overlay:
                    self.assertEqual(base.read_bytes(), before)
                boot = f"after {seed} {rng.random()}"

    def test_overlay(self) -> None:
        for seed in range(40):
            self.round(seed, True)

    def test_direct(self) -> None:
        for seed in range(15):
            self.round(seed, False)


class TestTools(unittest.TestCase):
    def test_import_is_exact(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            old, new = Path(tmp) / "a", Path(tmp) / "b"
            old.write_bytes(bytes(3 << 20) + b"x" * 512 + bytes(1 << 20) + b"y" * 1024)
            netdisk.make_image(new, 0, old)
            self.assertEqual(new.read_bytes(), old.read_bytes())

    def test_only_the_cable_address(self) -> None:
        for ip in ("0.0.0.0", "10.0.0.5", "192.168.0.5"):
            proc = subprocess.run([sys.executable, str(SERVER), "x", "--direct", "--bind", ip],
                                  capture_output=True, text=True, check=False)
            self.assertIn("only an address of the direct cable", proc.stderr)


if __name__ == "__main__":
    unittest.main()
