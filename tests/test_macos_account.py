#!/usr/bin/env python3
"""Tests for core/installer/macos_account.py (account record and Data volume install)."""
from __future__ import annotations

import hashlib
import os
import plistlib
import stat
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import macos_account as acct  # noqa: E402

SECRET = "correct horse"


class TestRecord(unittest.TestCase):
    def test_shadow_hash_matches_pbkdf2(self) -> None:
        salt = bytes(range(32))
        rec = acct.record("cam", SECRET, salt)
        shadow = plistlib.loads(rec["ShadowHashData"][0])["SALTED-SHA512-PBKDF2"]
        self.assertEqual(shadow["salt"], salt)
        self.assertEqual(shadow["iterations"], acct.PBKDF2_ITERATIONS)
        self.assertEqual(shadow["entropy"], hashlib.pbkdf2_hmac("sha512", SECRET.encode(), salt,
                                                                acct.PBKDF2_ITERATIONS, 128))
        self.assertEqual((rec["uid"], rec["gid"], rec["home"]), (["501"], ["20"], ["/Users/cam"]))
        self.assertNotIn(SECRET.encode(), plistlib.dumps(rec, fmt=plistlib.FMT_BINARY))

    def test_names_and_passwords(self) -> None:
        for bad in ("root", "admin", "Cam", "1cam", "c am", "a" * 32, ""):
            with self.assertRaises(ValueError, msg=bad):
                acct.check_name(bad)
        for bad in ("", "a\nb", "a\0b"):
            with self.assertRaises(ValueError):
                acct.check_password(bad)

    def test_kcpassword_format(self) -> None:
        # Same vector as Pectin's test_login_password_format.
        self.assertEqual(acct.kcpassword("abc"), bytes.fromhex("1ceb3123d2bcddeaa3b91f7d"))
        self.assertEqual(len(acct.kcpassword("x" * 12)), 24)

    def test_write_private_is_0600_and_exclusive(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "account.plist"
            acct.write_private(path, b"x")
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
            with self.assertRaises(FileExistsError):
                acct.write_private(path, b"y")


class TestInstall(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.data, self.system = root / "data", root / "system"
        db = self.data / "private/var/db/dslocal/nodes/Default"
        (db / "users").mkdir(parents=True)
        (db / "groups").mkdir()
        for group in ("admin", "staff"):
            (db / "groups" / f"{group}.plist").write_bytes(
                plistlib.dumps({"name": [group], "users": ["root"]}, fmt=plistlib.FMT_BINARY))
        template = self.system / "System/Library/User Template/Non_localized/Library"
        template.mkdir(parents=True)
        (template / "x").write_text("t")
        version = self.system / "System/Library/CoreServices/SystemVersion.plist"
        version.parent.mkdir(parents=True)
        version.write_bytes(plistlib.dumps({"ProductVersion": "27.2.1", "ProductBuildVersion": "26B131"}))
        self.record = root / "account.plist"
        acct.write_private(self.record, plistlib.dumps(acct.record("cam", SECRET)))
        self.kc = root / "kcpassword"
        acct.write_private(self.kc, acct.kcpassword(SECRET))
        self.db = db

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def install(self, **kw) -> str:
        with mock.patch("os.chown"), mock.patch("os.lchown"):
            return acct.install(self.data, self.system, self.record, **kw)

    def test_creates_admin_home_and_skips_setup(self) -> None:
        self.assertEqual(self.install(ssh_key="ssh-ed25519 AAAA test"), "cam")
        user = plistlib.loads((self.db / "users/cam.plist").read_bytes())
        self.assertEqual(user["name"], ["cam"])
        for group in ("admin", "staff"):
            g = plistlib.loads((self.db / "groups" / f"{group}.plist").read_bytes())
            self.assertEqual(g["users"], ["root", "cam"])
            self.assertEqual(g["groupmembers"], user["generateduid"])
        home = self.data / "Users/cam"
        self.assertEqual((home / "Library/x").read_text(), "t")
        self.assertEqual((home / ".ssh/authorized_keys").read_text(), "ssh-ed25519 AAAA test\n")
        self.assertTrue((self.data / "private/var/db/.AppleSetupDone").exists())
        login = plistlib.loads((self.data / "Library/Preferences/com.apple.loginwindow.plist").read_bytes())
        self.assertEqual(login, {"SHOWFULLNAME": True})
        self.assertFalse((self.data / "private/etc/kcpassword").exists())

    def test_secrets_are_private_before_they_are_written(self) -> None:
        modes = {}
        write = Path.write_bytes

        def write_bytes(path: Path, data: bytes) -> int:
            modes[path.name] = stat.S_IMODE(path.stat().st_mode) if path.exists() else None
            return write(path, data)

        self.addCleanup(os.umask, os.umask(0o022))
        with mock.patch.object(Path, "write_bytes", write_bytes):
            self.install(kcpassword_file=self.kc)
        self.assertEqual((modes["cam.plist"], modes["kcpassword"]), (0o600, 0o600))

    def test_setup_assistant_has_nothing_left_to_show(self) -> None:
        self.install()
        path = self.data / "Users/cam/Library/Preferences/com.apple.SetupAssistant.plist"
        prefs = plistlib.loads(path.read_bytes())
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        self.assertTrue(all(v is True for k, v in prefs.items() if k.startswith("DidSee")))
        self.assertEqual({v for k, v in prefs.items() if k.endswith("ProductVersion")}, {"27.2.1"})
        self.assertEqual(prefs["LastSeenBuddyBuildVersion"], "26B131")
        self.assertIs(prefs["MiniBuddyShouldLaunchToResumeSetup"], False)

    def test_automatic_login(self) -> None:
        self.install(kcpassword_file=self.kc)
        login = plistlib.loads((self.data / "Library/Preferences/com.apple.loginwindow.plist").read_bytes())
        self.assertEqual((login["autoLoginUser"], login["autoLoginUserUID"]), ("cam", 501))
        kc = self.data / "private/etc/kcpassword"
        self.assertEqual(kc.read_bytes(), acct.kcpassword(SECRET))
        self.assertEqual(stat.S_IMODE(kc.stat().st_mode), 0o600)

    def test_refuses_existing_account_and_missing_directory(self) -> None:
        self.install()
        with self.assertRaisesRegex(ValueError, "already exists"):
            self.install()
        os.remove(self.db / "groups/admin.plist")
        with self.assertRaisesRegex(ValueError, "no local directory"):
            self.install()

    # The wallpaper and launchd override checks follow Sven Guenther's PR #33 test (1860236).
    def test_still_image_wallpaper(self) -> None:
        self.install()
        home_index = self.data / "Users/cam" / acct.WALLPAPER_INDEX
        self.assertEqual(home_index.read_bytes(), (self.data / acct.WALLPAPER_INDEX).read_bytes())
        index = plistlib.loads(home_index.read_bytes())
        self.assertEqual(index["SystemDefault"], index["AllSpacesAndDisplays"])
        for space in ("Desktop", "Idle", "Linked"):
            choice = index["AllSpacesAndDisplays"][space]["Content"]["Choices"][0]
            self.assertEqual(choice["Provider"], "com.apple.wallpaper.choice.image")
            config = plistlib.loads(choice["Configuration"])
            self.assertEqual(config, {"type": "imageFile", "url": {"relative": acct.WALLPAPER_URL}})

    def test_wallpaper_timestamps_are_utc(self) -> None:
        when = datetime(2026, 12, 19, 10, 0, tzinfo=timezone(timedelta(hours=1)))
        entry = acct.wallpaper_index(now=when)["AllSpacesAndDisplays"]["Desktop"]
        self.assertEqual((entry["LastSet"], entry["LastUse"]), (datetime(2026, 12, 19, 9, 0),) * 2)

    def test_sepless_overrides_merge_and_keep_explicit_settings(self) -> None:
        launchd = self.data / "private/var/db/com.apple.xpc.launchd"
        launchd.mkdir(parents=True)
        (launchd / "disabled.plist").write_bytes(plistlib.dumps({"com.apple.rapportd": True}))
        (launchd / "disabled.501.plist").write_bytes(plistlib.dumps({"com.apple.ScreenTimeAgent": False}))
        self.install()
        self.assertEqual(plistlib.loads((launchd / "disabled.plist").read_bytes()),
                         {"com.apple.rapportd": True, "com.apple.AppSSODaemon": True})
        self.assertEqual(plistlib.loads((launchd / "disabled.501.plist").read_bytes()),
                         {"com.apple.ScreenTimeAgent": False})

    def test_rejects_a_foreign_record(self) -> None:
        other = Path(self.tmp.name) / "other.plist"
        rec = acct.record("cam", SECRET)
        rec["uid"] = ["0"]
        other.write_bytes(plistlib.dumps(rec))
        with self.assertRaises(ValueError):
            acct.load_record(other)


if __name__ == "__main__":
    unittest.main()
