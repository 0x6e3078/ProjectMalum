#!/usr/bin/env python3
"""install_helper.py: a script that runs as root ends with the installer, and no other run starts before that."""
from __future__ import annotations

import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

XLATE = source_tree.XLATE

import install_drive as drv  # noqa: E402
import install_events as events  # noqa: E402
import install_media as media  # noqa: E402
import malum_install as mi  # noqa: E402

# Like build_nvme_image.py: a long step in another program, and something to tidy up. It takes its time over that.
SCRIPT = """
import signal, subprocess, sys, time
signal.signal(signal.SIGTERM, lambda number, _: sys.exit(128 + number))
try:
    print("works", *sys.argv[1:], flush=True)
    subprocess.run(["sleep", "60"])
    print("too long", flush=True)
finally:
    time.sleep(float(sys.argv[1]))
    print("tidied up", flush=True)
"""


class HelperTest(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cache = Path(tmp.name)
        self.script = self.cache / "script.py"
        self.script.write_text(SCRIPT)
        with media.Lock(self.cache):  # makes the lock files
            pass

    def process(self, *cmd: str, **options) -> subprocess.Popen:
        process = subprocess.Popen(cmd, **options)
        if process.stdout:
            self.addCleanup(process.stdout.close)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        return process

    def installer(self) -> subprocess.Popen:
        """Holds the cache like malum_install.py."""
        code = ("import sys, time; from pathlib import Path; import install_media; "
                "lock = install_media.Lock(Path(sys.argv[1])); lock.__enter__(); print('up', flush=True); time.sleep(60)")
        process = self.process(sys.executable, "-c", code, str(self.cache), stdout=subprocess.PIPE, text=True,
                               env={**os.environ, "PYTHONPATH": XLATE.python_path})
        self.assertEqual(process.stdout.readline(), "up\n")
        return process

    def helper(self, *args: str) -> subprocess.Popen:
        return self.process(sys.executable, str(XLATE / "install_helper.py"), str(self.cache), str(self.script), *args,
                            stdout=subprocess.PIPE, text=True)

    def test_it_ends_with_the_installer_and_tidies_up(self) -> None:
        installer = self.installer()
        helper = self.helper("0", "x y")
        self.assertEqual(helper.stdout.readline(), "works 0 x y\n")
        with self.assertRaises(subprocess.TimeoutExpired):  # not while the installer is there
            helper.wait(2)
        installer.kill()  # it isn't waited for, so its process number stays taken; that must not matter
        self.assertEqual(helper.stdout.read(), "tidied up\n")
        self.assertEqual(helper.wait(20), 128 + signal.SIGTERM)

    def test_no_run_starts_before_the_helper_has_ended(self) -> None:
        """Neither a build nor clean touches what it still uses. Afterwards everything is free again."""
        (self.cache / "work").mkdir()
        partial = self.cache / "x.img.malum-partial"
        partial.write_text("in use")
        installer = self.installer()
        helper = self.helper("4")
        helper.stdout.readline()
        with self.assertRaisesRegex(media.MediaError, "another malum-install"), media.Lock(self.cache):
            pass
        installer.kill()
        installer.wait()
        time.sleep(1)
        plan = mock.Mock(reuse=None, image=self.cache / "x.img", drive=None)
        with self.assertRaisesRegex(media.MediaError, "helper is still finishing.*restart the computer") as caught:
            mi.build_flow(mock.Mock(cache=self.cache, account=None), mock.Mock(), plan)
        self.assertEqual(caught.exception.code, events.PREFLIGHT)
        with self.assertRaisesRegex(media.MediaError, "helper is still finishing"):
            mi.clean(mock.Mock(cache=self.cache, out=self.cache / "x.img", dry_run=False), mock.Mock(), False)
        self.assertEqual(partial.read_text(), "in use")
        self.assertTrue((self.cache / "work").is_dir())
        self.assertIsNone(helper.poll())
        helper.wait(20)
        with media.Lock(self.cache):
            pass

    def test_a_killed_helper_leaves_no_lock_behind(self) -> None:
        """Like a crash or a restart: the files stay, the locks don't."""
        self.script.write_text("import time; print('works', flush=True); time.sleep(60)")
        installer = self.installer()
        helper = self.helper("0")
        helper.stdout.readline()
        for process in (installer, helper):
            process.kill()
            process.wait()
        self.assertTrue((self.cache / "helper.lock").exists())
        with media.Lock(self.cache):
            pass

    def test_it_does_nothing_when_the_installer_is_already_gone(self) -> None:
        helper = self.helper("0")
        self.assertEqual(helper.stdout.read(), "")
        self.assertEqual(helper.wait(20), events.INTERRUPTED)

    def test_the_result_of_the_script_is_passed_on(self) -> None:
        self.script.write_text("import sys; print(sys.argv[1:], __name__); sys.exit(6)")
        self.installer()
        helper = self.helper("write", "--json")
        self.assertEqual(helper.stdout.read(), "['write', '--json'] __main__\n")
        self.assertEqual(helper.wait(20), 6)

    def test_both_root_scripts_run_under_it(self) -> None:
        args = mi.build_parser().parse_args(["--disk", "sdb", "--cache", str(self.cache)])
        start = [sys.executable, str(XLATE / "install_helper.py"), str(self.cache)]
        cmd = mi.build_command(args, Path("i"), "28g", Path("b"), Path("w"), None)
        at = cmd.index(sys.executable)
        self.assertEqual(cmd[at:at + 4], [*start, str(XLATE / "build_nvme_image.py")])
        (self.cache / "work").mkdir()
        drive = drv.Drive("sdb", 1, "m", "USB", (), "f")
        for rep in (mock.Mock(json=False, pretty=False), mock.Mock(json=True, pretty=False)):
            with mock.patch.object(mi, "protect_paths", return_value=[]), \
                    mock.patch.object(mi.subprocess, "run", side_effect=InterruptedError) as run, \
                    mock.patch.object(mi.subprocess, "Popen", side_effect=InterruptedError) as popen, \
                    self.assertRaises(InterruptedError):
                mi.write_drive(args, rep, drive, Path("i"))
            cmd = (run.call_args or popen.call_args).args[0]
            at = cmd.index(sys.executable)
            self.assertEqual(cmd[at:at + 5], [*start, str(XLATE / "install_drive.py"), "write"])


class StoppedDriveTest(unittest.TestCase):
    def test_no_partition_table_stays_whenever_it_is_stopped(self) -> None:
        """Even during the check at the end, when the table was already there."""
        with tempfile.TemporaryDirectory() as tmp:
            image, target = Path(tmp, "image"), Path(tmp, "drive")
            size = 8 * drv.MIB
            image.write_bytes(b"\x55" * size)
            before = signal.getsignal(signal.SIGTERM)
            self.addCleanup(signal.signal, signal.SIGTERM, before)
            for step in ("write", "write.table", "verify"):
                with self.subTest(step=step), target.open("w+b") as file:
                    file.truncate(size)
                    signal.signal(signal.SIGTERM, drv._stop)

                    def progress(at: str, *_, stop: str = step) -> None:
                        if at == stop:
                            os.kill(os.getpid(), signal.SIGTERM)

                    with mock.patch.object(events.CURRENT, "progress", progress), \
                            self.assertRaisesRegex(drv.DriveError, "has ended") as caught:
                        drv.transfer(image, file.fileno(), [(0, size)])
                    self.assertEqual(caught.exception.code, events.INTERRUPTED)
                    data = target.read_bytes()
                    self.assertEqual(data[:drv.HEAD], bytes(drv.HEAD))
                    if step != "write":  # until then the drive's end holds zeros or the image's last bytes
                        self.assertEqual(data[-drv.TAIL:], bytes(drv.TAIL))

    def test_clearing_the_tables_is_not_interrupted(self) -> None:
        """With the screens the lost pipe is noticed first, and the signal comes while the tables are cleared."""
        with tempfile.TemporaryDirectory() as tmp:
            image, target = Path(tmp, "image"), Path(tmp, "drive")
            size = 8 * drv.MIB
            image.write_bytes(b"\x55" * size)
            self.addCleanup(signal.signal, signal.SIGTERM, signal.getsignal(signal.SIGTERM))
            signal.signal(signal.SIGTERM, drv._stop)
            writes, pwrite = [], os.pwrite

            def write(fd: int, data: bytes, at: int) -> int:
                if writes:
                    os.kill(os.getpid(), signal.SIGTERM)
                return pwrite(fd, data, at)

            def progress(at: str, *_) -> None:
                if at == "verify":
                    writes.append(at)
                    raise BrokenPipeError

            with target.open("w+b") as file, mock.patch.object(events.CURRENT, "progress", progress), \
                    mock.patch.object(drv.os, "pwrite", write), self.assertRaises(BrokenPipeError):
                file.truncate(size)
                drv.transfer(image, file.fileno(), [(0, size)])
            data = target.read_bytes()
            self.assertEqual((data[:drv.HEAD], data[-drv.TAIL:]), (bytes(drv.HEAD), bytes(drv.TAIL)))


if __name__ == "__main__":
    unittest.main()
