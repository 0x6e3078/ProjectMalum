#!/usr/bin/env python3
"""However the installer is stopped, the folder with the account's password goes, and it goes first."""
from __future__ import annotations

import fcntl
import os
import pty
import select
import signal
import subprocess
import sys
import tempfile
import termios
import threading
import time
import unittest
from pathlib import Path

import source_tree

XLATE = source_tree.XLATE

# A Mac build with everything but the installer itself replaced. In the environment: SECOND are signals that arrive
# while the folder is being removed, one per try, and BORN is one that arrives as soon as the folder exists.
INSTALLER = """
import os, signal, sys
from pathlib import Path
from types import SimpleNamespace
from unittest import mock
import install_drive as drv, install_media as media, installer_ui as ui, malum_install as mi
here = Path(os.environ["HERE"])
rmtree, mkdir, second = mi.shutil.rmtree, os.mkdir, [int(n) for n in os.environ["SECOND"].split()]

def removed(path, *a, **kw):
    if Path(path).name.startswith("private.") and second:
        os.kill(os.getpid(), second.pop())
    return rmtree(path, *a, **kw)

def made(path, *a, **kw):
    mkdir(path, *a, **kw)
    if Path(path).name.startswith("private.") and os.environ["BORN"]:
        os.kill(os.getpid(), int(os.environ["BORN"]))

def kernel(args, rep, p, ipsw, out):
    p.kernel = {"sha256": "k" * 64, "boot_args": args.boot_args}

def stage(boot, args):
    boot.mkdir(parents=True, exist_ok=True)
    (boot / "kernel_2712.img").write_bytes(b"kernel")
    return ["kernel_2712.img"]

def command(args, image, size, boot, work, private):
    return [sys.executable, str(here / "helper.py"), str(private), str(image), str(work / "receipt.json"), str(here)]

if os.environ["SYSTEM"] == "Darwin":  # its helper isn't started with sudo here
    mock.patch.object(mi, "check_sudo", lambda args: None).start()

# The Linux flow: linux_build.py's stand-in is started the real way, through install_helper.py.
if os.environ["SYSTEM"] == "Linux":
    real = mi.helper
    for target, name, new in (
            (mi.install_linux.platform, "system", lambda: "Linux"), (mi.install_linux, "SPACE_IMAGE", 1),
            (mi.install_linux, "missing_tools", lambda drive=True: []), (mi.install_linux, "SPACE_CACHE", 1),
            (mi.install_linux, "fetch_parts", lambda args, rep: here / "x.ipsw"),
            (mi, "helper", lambda args, script, root=True: real(args, str(here / "linux.py"), root))):
        mock.patch.object(target, name, new).start()
for target, name, new in (
        (mi.shutil, "rmtree", removed), (os, "mkdir", made), (mi, "check_host", lambda: "27.4"),
        (drv, "host", lambda: "linux" if os.environ["SYSTEM"] == "Linux" else "darwin"), (drv, "drives", lambda *a, **kw: ([], [])),
        (mi.shutil, "disk_usage", lambda p: SimpleNamespace(free=10 ** 12)),
        (media, "download_ipsw", lambda cache: cache / "x.ipsw"),
        (media, "fetch_plugin", lambda d: d / "MalumV3DMetal.bundle"),
        (mi, "bundle_cdhashes", lambda b: list(mi.metal_plugin.CDHASHES)), (mi, "make_kernel", kernel),
        (mi, "stage_boot", stage), (media, "extract_images", lambda ipsw, d: {"os": "sha"}),
        (mi, "stage_radio", lambda k, args: "pinned"), (mi, "build_command", command),
        (ui.Screen, "before_sudo", lambda self, why: None), (ui, "voiceover", lambda: False),
        (ui, "desktop", lambda: False)):
    mock.patch.object(target, name, new).start()
sys.exit(mi.main(sys.argv[1:]))
"""

# With build_nvme_image.py's signals: it needs a moment to tidy up, and then notes whether the folder was still there.
HELPER = """
import json, os, sys, time
from pathlib import Path
import build_nvme_image
private, image, receipt, here = map(Path, sys.argv[1:])
build_nvme_image.handle_stops()
assert {p.name for p in private.iterdir()} == {"account.plist", "kcpassword"}
print("[NVME-IMG] works", flush=True)
(here / "ready").touch()
end = time.monotonic() + 30
try:
    while not (here / "go").exists() and time.monotonic() < end:
        time.sleep(0.05)
except SystemExit:
    time.sleep(0.5)
    (here / "at the end").write_text(str(private.exists()))
    raise
image.write_bytes(b"image")
receipt.write_text(json.dumps({**json.loads(receipt.read_text()), "layout": {"root_partuuid": "X"}}))
"""

# Like linux_build.py: Ctrl-C is an exception, any other signal ends it at once, like a power cut.
LINUX = """
import json, os, sys, time
from pathlib import Path
here, spec = Path(os.environ["HERE"]), json.loads(Path(sys.argv[1]).read_text())
private, = Path(sys.argv[1]).parent.glob("private.*")
assert {p.name for p in private.iterdir()} == {"account.plist", "kcpassword"}
(here / "pid").write_text(str(os.getpid()))
(here / "ready").touch()
end = time.monotonic() + 30
try:
    while not (here / "go").exists() and time.monotonic() < end:
        time.sleep(0.05)
except KeyboardInterrupt:
    time.sleep(0.5)
    (here / "at the end").write_text(str(private.exists()))
    sys.exit(130)
with open(spec["out"], "wb") as f:
    f.truncate(1 << 20)  # its checksum is taken at the end
Path(sys.argv[sys.argv.index("--result") + 1]).write_text(json.dumps(
    {**spec["receipt"], "layout": {"root_partuuid": "X"}}))
"""

HUP, INT, TERM = signal.SIGHUP, signal.SIGINT, signal.SIGTERM
MODES = {"screens": [], "plain": ["--plain"], "json": ["--json"]}


class StopTest(unittest.TestCase):
    SYSTEM, TRIES = "Darwin", 4  # tries to remove the folder after Ctrl-C

    def start(self, mode: str, *second: int, born: int | None = None, nohup: bool = False) -> None:
        """The installer in a terminal of its own, up to the point where the helper works."""
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        for name, text in (("installer.py", INSTALLER), ("helper.py", HELPER), ("linux.py", LINUX),
                           ("password", "correct horse\n")):
            (self.dir / name).write_text(text)
        self.master, terminal = pty.openpty()

        def child() -> None:
            os.setsid()
            fcntl.ioctl(0, termios.TIOCSCTTY, 0)
            signal.signal(INT, signal.default_int_handler)
            signal.signal(HUP, signal.SIG_IGN if nohup else signal.SIG_DFL)

        env = {**os.environ, "PYTHONPATH": XLATE.python_path, "HERE": str(self.dir), "SECOND": " ".join(str(int(n)) for n in second),
               "BORN": str(int(born)) if born else "", "SYSTEM": self.SYSTEM, "TERM": "xterm-256color"}
        self.proc = subprocess.Popen(
            [sys.executable, str(self.dir / "installer.py"), "--cache", str(self.dir / "cache"), "--out",
             str(self.dir / "mac.img"), "--size", "29g", "--account", "cam", "--password-file",
             str(self.dir / "password"), "--auto-login", "--yes", *MODES[mode]],
            stdin=terminal, stdout=terminal, stderr=terminal, env=env, preexec_fn=child)
        os.close(terminal)
        self.addCleanup(self.proc.wait)
        self.addCleanup(self.proc.kill)
        self.addCleanup(lambda: self.close_terminal())
        self.text, self.closed = b"", threading.Event()
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        if not born:
            self.wait_for("ready")

    def read(self) -> None:
        with os.fdopen(self.master, "rb", buffering=0) as master:
            while not self.closed.is_set():
                if select.select([master], [], [], 0.05)[0]:
                    try:
                        data = os.read(master.fileno(), 65536)
                    except OSError:  # Linux, once the installer has closed its end
                        return
                    if not data:  # macOS
                        return
                    self.text += data

    def wait_for(self, name: str) -> None:
        end = time.monotonic() + 30
        while not (self.dir / name).exists():
            self.assertIsNone(self.proc.poll(), self.text)
            self.assertLess(time.monotonic(), end, self.text)
            time.sleep(0.02)

    def close_terminal(self) -> None:
        """What a closed window does: the kernel sends SIGHUP, and nothing can be written any more."""
        self.closed.set()
        self.reader.join()

    def left(self) -> list:
        self.assertTrue((self.dir / "cache/work").is_dir(), self.text)
        return [p.name for p in (self.dir / "cache/work").glob("private*")]

    def test_one_signal_or_two(self) -> None:
        for mode in MODES:
            for first, second in ((HUP, None), (HUP, HUP), (HUP, TERM), (HUP, INT), (TERM, None), (TERM, HUP),
                                  (INT, None), (INT, HUP), (INT, INT)):
                with self.subTest(mode, first=first.name, second=second and second.name):
                    self.start(mode, *[second] if second else [])
                    os.killpg(self.proc.pid, first)
                    code = self.proc.wait(20)
                    self.assertEqual(self.left(), [], self.text)
                    if first != INT:
                        self.assertEqual(code, 128 + first, self.text)
                    elif not second:
                        self.assertEqual(code, 130, self.text)
                        self.reader.join(10)  # its last lines
                        self.assertIn(b"nterrupted" if mode != "screens" else b"Stopped", self.text)

    def test_impatience_changes_nothing(self) -> None:
        """Ctrl-C again at every try to remove the folder: the last one is at the very end of the program."""
        for mode in MODES:
            with self.subTest(mode):
                self.start(mode, *[INT] * (self.TRIES - 1))
                os.killpg(self.proc.pid, INT)
                self.assertEqual(self.proc.wait(20), 130, self.text)
                self.assertEqual(self.left(), [], self.text)

    def test_the_folder_goes_before_the_helper_has_tidied_up(self) -> None:
        for first in (INT, HUP):
            self.start("plain")
            os.killpg(self.proc.pid, first)
            self.wait_until_noted()
            self.assertEqual((self.dir / "at the end").read_text(), "False", first)
            self.proc.wait(20)

    def wait_until_noted(self) -> None:
        end = time.monotonic() + 20
        while not (self.dir / "at the end").exists() or not (self.dir / "at the end").read_text():
            self.assertLess(time.monotonic(), end, self.text)
            time.sleep(0.02)

    def test_a_closed_window(self) -> None:
        for mode in MODES:
            for second in (None, HUP):
                with self.subTest(mode, second=second):
                    self.start(mode, *[second] if second else [])
                    self.close_terminal()
                    self.proc.wait(20)
                    self.assertEqual(self.left(), [])

    def test_a_signal_as_soon_as_the_folder_exists(self) -> None:
        for n in (HUP, INT):
            with self.subTest(n.name):
                self.start("plain", born=n)
                self.proc.wait(20)
                self.assertEqual(self.left(), [], self.text)

    def test_nohup_goes_on(self) -> None:
        for mode in MODES:
            with self.subTest(mode):
                self.start(mode, nohup=True)
                os.killpg(self.proc.pid, HUP)
                time.sleep(0.3)
                self.assertIsNone(self.proc.poll(), self.text)
                (self.dir / "go").touch()
                self.assertEqual(self.proc.wait(20), 0, self.text)
                self.assertTrue((self.dir / "mac.img").exists())
                self.assertEqual(self.left(), [])


@unittest.skipUnless(sys.platform == "linux", "the Linux installer")
class LinuxStopTest(StopTest):
    """The same for macOS written straight to the target."""
    SYSTEM, TRIES = "Linux", 3

    def test_the_folder_goes_before_the_helper_has_tidied_up(self) -> None:
        self.start("plain")
        os.killpg(self.proc.pid, INT)
        self.wait_until_noted()
        self.assertEqual((self.dir / "at the end").read_text(), "False")
        self.assertEqual(self.proc.wait(20), 130, self.text)

    def test_the_helper_ends_with_a_killed_installer(self) -> None:
        """Only the installer is killed. The folder stays then, and the next run removes it."""
        for mode in MODES:
            for number in (signal.SIGKILL, TERM):
                with self.subTest(mode, number=number.name):
                    self.start(mode)
                    helper = os.pidfd_open(int((self.dir / "pid").read_text()))
                    os.kill(self.proc.pid, number)
                    self.assertTrue(select.select([helper], [], [], 10)[0], "the helper goes on")
                    os.close(helper)
                    self.proc.wait(20)
                    self.assertEqual(len(self.left()), number == signal.SIGKILL, self.text)


if __name__ == "__main__":
    unittest.main()
