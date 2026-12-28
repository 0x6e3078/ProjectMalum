#!/usr/bin/env python3
"""Tests for update_metal_bundle.replace_bundle: which copy is left where, also after an interrupted run."""
from __future__ import annotations

import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import build_nvme_image as bni  # noqa: E402
import update_metal_bundle as umb  # noqa: E402


class TestReplaceBundle(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.system, self.data = self.root / "sys", self.root / "data"
        self.dir = self.system / bni.METAL_BUNDLE_DIR
        self.override = self.data / bni.METAL_OVERRIDE_DIR / umb.BUNDLE_NAME
        self.new = self.make(self.root / "build" / umb.BUNDLE_NAME, "new")
        self.make(self.dir / umb.BUNDLE_NAME, "old")
        self.make(self.override, "override")
        self.fail_on: str | None = None

    def make(self, path: Path, text: str) -> Path:
        (path / "Contents").mkdir(parents=True)
        (path / "Contents/v").write_text(text)
        return path

    def fake_run(self, *cmd: str) -> str:
        if cmd[0] == self.fail_on:
            sys.exit("failed")
        if cmd[0] == "ditto":
            shutil.copytree(cmd[1], cmd[2])
        return ""

    def replace(self) -> None:
        with mock.patch.object(bni, "run", self.fake_run):
            umb.replace_bundle(self.new, self.system, self.data)

    def check_done(self) -> None:
        self.assertEqual([p.name for p in self.dir.iterdir()], [umb.BUNDLE_NAME])
        self.assertEqual((self.dir / umb.BUNDLE_NAME / "Contents/v").read_text(), "new")
        self.assertFalse(self.override.exists())

    def test_replaces_both_copies(self) -> None:
        self.replace()
        self.check_done()
        self.replace()
        self.check_done()

    def test_drive_without_a_system_copy(self) -> None:
        shutil.rmtree(self.dir)
        self.dir.mkdir()
        self.replace()
        self.check_done()

    def test_bad_signature_changes_nothing_in_use(self) -> None:
        self.fail_on = "codesign"
        with self.assertRaises(SystemExit):
            self.replace()
        self.assertEqual((self.dir / umb.BUNDLE_NAME / "Contents/v").read_text(), "old")
        self.assertTrue(self.override.exists())
        self.fail_on = None
        self.replace()
        self.check_done()

    def test_interrupted_between_the_renames(self) -> None:
        (self.dir / umb.BUNDLE_NAME).rename(self.dir / (umb.BUNDLE_NAME + ".old"))
        self.make(self.dir / (umb.BUNDLE_NAME + ".new"), "half")
        self.fail_on = "codesign"
        with self.assertRaises(SystemExit):
            self.replace()
        self.assertEqual((self.dir / umb.BUNDLE_NAME / "Contents/v").read_text(), "old")  # usable again at once
        self.fail_on = None
        self.replace()
        self.check_done()

    def test_installs_types_bundle_when_folder_exists(self) -> None:
        parent = self.data / bni.TYPES_DIR
        other = parent / "OtherTypes.bundle/Contents"
        other.mkdir(parents=True)
        (other / "Info.plist").write_text("keep")
        for _ in range(2):
            self.replace()
            self.check_done()
            dest = parent / bni.TYPES_NAME
            self.assertEqual(
                (dest / "Contents/Info.plist").read_bytes(),
                (bni.TYPES_BUNDLE / "Contents/Info.plist").read_bytes(),
            )
            self.assertEqual(
                (dest / "Contents/Resources/RaspberryPi5.icns").read_bytes(),
                (bni.TYPES_BUNDLE / "Contents/Resources/RaspberryPi5.icns").read_bytes(),
            )
            self.assertEqual(sorted(p.name for p in parent.iterdir()), [bni.TYPES_NAME, "OtherTypes.bundle"])
            self.assertEqual((other / "Info.plist").read_text(), "keep")


if __name__ == "__main__":
    unittest.main()
