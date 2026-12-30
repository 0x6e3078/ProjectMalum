"""Wake on LAN: the note, the search for a magic packet, and the listener on QEMU with real frames."""
import random
import shutil
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import source_tree  # first: it finds the folder of malum_pack
import malum_pack

TESTS = Path(__file__).resolve().parent
BOOT = TESTS.parent / "boards/raspberry-pi-5/boot"
CC, QEMU = "aarch64-linux-gnu-gcc", "qemu-system-aarch64"
MAC, OTHER = bytes.fromhex("024d616c756d"), bytes.fromhex("024d616c756e")
EVERYBODY = b"\xff" * 6
CFLAGS = ["-ffreestanding", "-nostdlib", "-Os", "-mstrict-align", "-mgeneral-regs-only", "-fno-pie", "-fno-builtin",
          "-fno-stack-protector", "-fno-asynchronous-unwind-tables", "-Wall", "-Wextra", "-Werror"]


def magic(mac: bytes) -> bytes:
    return b"\xff" * 6 + mac * 16


def raw_frame(mac: bytes, to: bytes) -> bytes:
    return to + bytes.fromhex("020000000001") + b"\x08\x42" + magic(mac)


def udp_frame(payload: bytes, to: bytes, port: int = 9) -> bytes:
    udp = 8 + len(payload)
    ip = b"\x45\0" + (20 + udp).to_bytes(2, "big") + bytes(4) + b"\x40\x11\0\0" + bytes([10, 0, 0, 1]) + b"\xff" * 4
    return (to + bytes.fromhex("020000000001") + b"\x08\0" + ip + (4000).to_bytes(2, "big") + port.to_bytes(2, "big")
            + udp.to_bytes(2, "big") + b"\0\0" + payload)


class TestPacket(unittest.TestCase):
    def test_note_and_search(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "wol_packet"
            subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-I", BOOT, *source_tree.KEXT.includes, TESTS / "wol_packet_test.cpp", "-o", exe], check=True)
            subprocess.run([exe], check=True)


class Machine:
    """The listener in QEMU. Its serial port is a pipe, its cable a pair of UDP ports."""

    def __init__(self, elf: Path, *more: str) -> None:
        self.cable = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.cable.bind(("127.0.0.1", 0))
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.log = tempfile.TemporaryFile()
        self.process = subprocess.Popen(
            [QEMU, "-M", "xlnx-zcu102,virtualization=on", "-m", "1G", "-display", "none", "-no-reboot", "-monitor", "none",
             "-serial", "stdio", "-kernel", elf, "-nic",
             f"socket,udp=127.0.0.1:{self.cable.getsockname()[1]},localaddr=127.0.0.1:{self.port}", *more],
            stdin=subprocess.PIPE, stdout=self.log, stderr=subprocess.STDOUT)

    def text(self) -> str:
        self.log.seek(0)
        return self.log.read().decode(errors="replace")

    def wait_for(self, words: str, seconds: float = 20) -> None:
        end = time.monotonic() + seconds
        while words not in self.text():
            if time.monotonic() > end:
                raise AssertionError(f"no {words!r} in:\n{self.text()}")
            time.sleep(0.05)

    def send(self, *frames: bytes) -> None:
        for frame in frames:
            self.cable.sendto(frame, ("127.0.0.1", self.port))

    def press(self, key: bytes) -> None:
        self.process.stdin.write(key)
        self.process.stdin.flush()

    def still_listens(self, seconds: float = 0.7) -> bool:
        time.sleep(seconds)
        return self.process.poll() is None

    def __enter__(self):
        return self

    def __exit__(self, *_) -> None:
        self.process.kill()
        self.process.wait()
        self.process.stdin.close()
        self.log.close()
        self.cable.close()


@unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
class TestListener(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        cls.work = Path(work.name)

    @staticmethod
    def build(elf: Path, *what: str | Path) -> None:
        subprocess.run([CC, *CFLAGS, *what, "-I", BOOT, "-Wl,-Ttext=0x80000,--build-id=none,-z,noexecstack,"
                        "--no-warn-rwx-segments", "-o", elf], check=True)

    def machine(self, note: int = 1, held: int = 0) -> Machine:
        elf = self.work / f"wol_{note}{held}.elf"
        if not elf.exists():
            self.build(elf, f"-DNOTE={note}", f"-DHELD={held}", f'-DWOL_TEST_BOARD="{TESTS / "wol_zcu102.h"}"',
                       TESTS / "wol_qemu.c", BOOT / "stage1_wol.c")
        return Machine(elf)

    def listening(self, **kind: int) -> Machine:
        m = self.machine(**kind)
        try:
            m.wait_for("[WOL] listening 0 s")
        except AssertionError:
            m.__exit__()
            raise
        return m

    def assert_starts(self, m: Machine, why: str) -> None:
        m.wait_for(f"[WOL] {why}: starting")
        self.assertEqual(m.process.wait(10), 0)
        self.assertNotIn("NORMAL START", m.text())

    def test_no_note_or_a_broken_one_starts_as_always(self) -> None:
        for note in (0, 3):
            with self.machine(note=note) as m:
                self.assertEqual(m.process.wait(20), 0)
                self.assertIn("NORMAL START", m.text())
                self.assertNotIn("[WOL]", m.text())

    def test_the_packed_listener_returns_without_a_note(self) -> None:
        """What malum_pack.py puts into the image, at the address it is linked for."""
        at = 0x1412340
        blob, elf = self.work / "wol.bin", self.work / "packed.elf"
        blob.write_bytes(malum_pack.build_wol(at))
        self.build(elf, "-DNOTE=0", "-DHELD=0", f"-DWOL_AT={at:#x}", TESTS / "wol_qemu.c")
        with Machine(elf, "-device", f"loader,file={blob},addr={at:#x},force-raw=on") as m:
            self.assertEqual(m.process.wait(20), 0)
            self.assertIn("NORMAL START", m.text())

    def test_magic_packets(self) -> None:
        tail = bytes(300)
        for frame in (raw_frame(MAC, EVERYBODY), raw_frame(MAC, MAC), udp_frame(magic(MAC), EVERYBODY),
                      udp_frame(magic(MAC), MAC, port=40000), udp_frame(b"x" * 57 + magic(MAC) + tail, EVERYBODY)):
            with self.listening() as m:
                m.send(frame)
                self.assert_starts(m, "magic packet for this Pi")

    def test_the_copy_of_the_note_is_enough(self) -> None:
        with self.listening(note=2) as m:
            m.send(raw_frame(MAC, EVERYBODY))
            self.assert_starts(m, "magic packet for this Pi")

    def test_other_frames_dont_start_it_even_in_a_flood(self) -> None:
        rng = random.Random(1)
        short = raw_frame(MAC, EVERYBODY)[:-1]
        wrong = [raw_frame(OTHER, EVERYBODY), raw_frame(OTHER, OTHER), raw_frame(MAC, OTHER), short,
                 raw_frame(MAC, EVERYBODY)[:14] + b"\xff" * 5 + MAC * 16 + bytes(8), udp_frame(magic(OTHER), EVERYBODY),
                 udp_frame(MAC * 200, EVERYBODY), raw_frame(MAC, EVERYBODY)[:14] + b"\xff" * 6 + MAC * 15 + OTHER,
                 EVERYBODY + bytes(1508), EVERYBODY + bytes(2500), EVERYBODY + bytes(9000)]
        with self.listening() as m:
            for _ in range(40):
                m.send(*(rng.choice(wrong) for _ in range(500)))
            self.assertTrue(m.still_listens(1.5), m.text())
            m.send(raw_frame(MAC, EVERYBODY))
            self.assert_starts(m, "magic packet for this Pi")

    def test_power_button(self) -> None:
        with self.listening() as m:
            m.press(b"d")
            self.assertTrue(m.still_listens())
            m.press(b"u")
            self.assert_starts(m, "power button")

    def test_a_button_still_held_from_the_shutdown_isnt_a_press(self) -> None:
        with self.listening(held=1) as m:
            m.press(b"u")
            self.assertTrue(m.still_listens())
            m.press(b"d")
            self.assertTrue(m.still_listens(0.3))
            m.press(b"u")
            self.assert_starts(m, "power button")


if __name__ == "__main__":
    unittest.main()
