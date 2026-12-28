"""build_nvme_image.py must not leave images attached when a step fails or it is stopped (macOS tools are mocked)."""

import contextlib
import errno
import io
import os
import signal
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import build_nvme_image as bni  # noqa: E402


class TestDetach(unittest.TestCase):
    def test_a_failed_partitioning_detaches_both_images(self) -> None:
        detached = []

        def run(*cmd: str) -> str:
            if cmd[:2] == ("hdiutil", "detach"):
                detached.append(cmd[2])
            if cmd[:2] == ("diskutil", "partitionDisk"):
                raise RuntimeError("boom")
            return ""

        with tempfile.TemporaryDirectory() as tmp:
            for name in (bni.OS_DMG, bni.SYSTEMOS_DMG, bni.APPOS_DMG):
                Path(tmp, name).write_bytes(b"x")
            argv = ["x", "--rootfs-dir", tmp, "--out", str(Path(tmp, "out.img"))]
            attached = iter(["disk-os", "disk-out"])
            with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "platform", "darwin"), \
                    mock.patch.object(bni.os, "geteuid", lambda: 0), mock.patch.object(bni, "build_apfs_grow"), \
                    mock.patch.object(bni, "attach", lambda *a: next(attached)), \
                    mock.patch.object(bni, "whole_disk", lambda ents: ents), mock.patch.object(bni, "run", run), \
                    mock.patch.object(bni, "apfs_partition", lambda d: d + "s2"), \
                    mock.patch.object(bni, "plist", lambda *a: {"TotalSize": 1 << 30}), \
                    self.assertRaisesRegex(RuntimeError, "boom"):
                bni.main()
        self.assertEqual(sorted(detached), ["disk-os", "disk-out"])

    def build(self, at: str, stop: bool = True, busy: int = 0, exists: bool = False) -> None:
        """bni.main() up to the step at, where a signal (or an error) arrives. The first busy detaches of the new image
        fail. Sets events (opens, closes and detaches in their order), code and left (what the file is at the end)."""
        self.events, attached, there = [], [], os.path.exists

        def reached(what: str) -> None:
            if f" {at} " not in f" {what} ":  # whole words: a folder can be called anything
                return
            if stop:
                bni.stop_once(signal.SIGTERM, None)
            raise SystemExit("diskutil failed (1)")

        def run(*cmd: str) -> str:
            if cmd[0] == "mkfile":
                Path(cmd[-1]).write_bytes(b"unfinished")
            if cmd[:2] == ("hdiutil", "detach"):
                self.assertIn(cmd[2], attached)
                self.events.append("detach " + cmd[2])
                if cmd[2] == "disk-out" and self.events.count("detach disk-out") <= busy:
                    raise SystemExit("hdiutil failed (16)")
                attached.remove(cmd[2])
                return ""
            reached(" ".join(cmd))
            return ""

        def attach(path: Path, *_opts: str) -> str:
            attached.append("disk-os" if path.suffix == ".dmg" else "disk-out")
            return attached[-1]

        def plist(*cmd: str) -> dict:
            reached(" ".join(cmd))
            return {"TotalSize": 1 << 30}

        def opening(*_a) -> int:
            self.events.append("open")
            if at in ("wait", "hdiutil info") and self.events.count("open") == 1:
                raise OSError(errno.EBUSY, "Resource busy")
            return 7

        with tempfile.TemporaryDirectory() as tmp:
            for name in (bni.OS_DMG, bni.SYSTEMOS_DMG, bni.APPOS_DMG):
                Path(tmp, name).write_bytes(b"x")
            out, finished = Path(tmp, "x.img.malum-partial"), Path(tmp, "x.img")
            finished.write_bytes(b"finished")
            if exists:
                out.write_bytes(b"somebody else's")
            for number in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
                self.addCleanup(signal.signal, number, signal.getsignal(number))
            with mock.patch.object(sys, "argv", ["x", "--rootfs-dir", tmp, "--out", str(out)]), \
                    mock.patch.object(sys, "platform", "darwin"), mock.patch.object(bni.os, "geteuid", lambda: 0), \
                    mock.patch.object(bni, "build_apfs_grow"), mock.patch.object(bni, "build_display_keep"), \
                    mock.patch.object(bni, "attach", attach), mock.patch.object(bni, "whole_disk", lambda ents: ents), \
                    mock.patch.object(bni, "run", run), mock.patch.object(bni, "apfs_partition", lambda d: d + "s2"), \
                    mock.patch.object(bni, "plist", plist), mock.patch.object(bni, "STOPPED", []), \
                    mock.patch.object(bni.subprocess, "run", lambda cmd, **_kw: reached(cmd[0])), \
                    mock.patch.object(bni.os, "open", opening), \
                    mock.patch.object(bni.os, "close", lambda fd: self.events.append("close")), \
                    mock.patch.object(bni.os.path, "exists", lambda path: path in attached or there(path)), \
                    mock.patch.object(bni.time, "sleep", lambda s: reached("wait")), \
                    mock.patch.object(bni.gpt, "add_partition", lambda *a: (1, 2)), \
                    contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as caught:
                bni.main()
            self.code, self.left = caught.exception.code, out.read_bytes() if out.exists() else None
            self.assertEqual(finished.read_bytes(), b"finished")
        self.assertEqual(attached, [])

    BOTH = ["detach disk-out", "detach disk-os"]

    def test_a_stop_detaches_both_images_and_deletes_the_file(self) -> None:
        for at, events in (("mkfile", ["detach disk-os"]), ("partitionDisk", self.BOTH),
                           ("dd", ["open", "close", *self.BOTH]),
                           ("resizeContainer", ["open", "close", *self.BOTH, "detach disk-out"])):
            with self.subTest(at):
                self.build(at)
                self.assertEqual((self.events, self.code, self.left), (events, 143, None))

    def test_a_stop_while_the_partition_is_busy_closes_it_first(self) -> None:
        self.build("wait")
        self.assertEqual((self.events, self.code, self.left), (["open", *self.BOTH], 143, None))
        self.build("hdiutil info")
        self.assertEqual((self.events, self.code, self.left), (["open", "open", "close", *self.BOTH], 143, None))

    def test_a_disk_that_is_busy_after_the_stop(self) -> None:
        self.build("partitionDisk", busy=3)
        self.assertEqual((self.events, self.code, self.left), (["detach disk-out"] * 4 + ["detach disk-os"], 143, None))

    def test_an_error_leaves_the_file_for_a_look(self) -> None:
        self.build("resizeContainer", stop=False)
        self.assertEqual((self.code, self.left), ("diskutil failed (1)", b"unfinished"))

    def test_a_file_that_was_there_already_stays(self) -> None:
        self.build("mkfile", exists=True)
        self.assertIn("remove it first", self.code)
        self.assertEqual((self.events, self.left), ([], b"somebody else's"))

    def tries(self, results: dict, *disks: str, there: bool = True) -> tuple:
        """The detach calls that detach() makes, how often it slept, and what it exits with. results: disk -> one result
        per try."""
        calls = []

        def run(*cmd: str) -> str:
            calls.append(cmd[2])
            code = results.get(cmd[2], []).pop(0) if results.get(cmd[2]) else None
            if code is not None:
                raise SystemExit(code)
            return ""

        with mock.patch.object(bni, "run", run), mock.patch.object(bni.time, "sleep") as sleep, \
                mock.patch.object(bni.os.path, "exists", return_value=there):
            try:
                bni.detach(*disks)
                code = None
            except SystemExit as e:
                code = e.code
        return calls, sleep.call_count, code

    def test_the_first_try_works(self) -> None:
        self.assertEqual(self.tries({}, "a", "b"), (["a", "b"], 0, None))  # a normal build does nothing more

    def test_a_busy_disk_is_tried_again(self) -> None:
        self.assertEqual(self.tries({"a": ["busy", "busy"]}, "a"), (["a"] * 3, 2, None))

    def test_a_disk_that_stays_busy_is_an_error_and_the_next_one_still_goes(self) -> None:
        calls, _, code = self.tries({"a": ["busy"] * 99}, "a", "b")
        self.assertEqual(calls, ["a"] * bni.DETACH_TRIES + ["b"])
        self.assertEqual(code, "a is still attached: busy")

    def test_a_stop_during_the_last_try_gets_another_one(self) -> None:
        last = ["busy"] * (bni.DETACH_TRIES - 1)
        self.assertEqual(self.tries({"a": [*last, 130]}, "a"), (["a"] * (bni.DETACH_TRIES + 1), bni.DETACH_TRIES, 130))
        self.assertEqual(self.tries({"a": [130, "no such disk"]}, "a", there=False), (["a"] * 2, 0, 130))


if __name__ == "__main__":
    unittest.main()
