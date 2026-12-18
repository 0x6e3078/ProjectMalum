#!/usr/bin/env python3
"""Tests for build_nvme_image.provision_data (the headless Data-volume setup)."""
from __future__ import annotations

import ipaddress
import os
import plistlib
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "malum-xlate"))

import build_nvme_image as bni  # noqa: E402

KEY = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAITestKey jeff@macmini"


class TestValidateNtpServer(unittest.TestCase):
    def test_valid_servers(self) -> None:
        for host in ("time.apple.com", "pool.ntp.org", "0.us.pool.ntp.org", "192.168.1.1"):
            self.assertTrue(bni.validate_ntp_server(host), host)

    def test_invalid_servers(self) -> None:
        for host in ("", "-bad.host", "bad.host-", ".leading", "trailing.", "a..b", "time.apple.com;id", "a b"):
            self.assertFalse(bni.validate_ntp_server(host), host)


class TestProvisionDataHost(unittest.TestCase):
    """Non-root unit tests for provision_data (mocking os.chown so they run in Linux CI)."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.data = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def disabled(self) -> dict:
        return plistlib.loads((self.data / "private/var/db/com.apple.xpc.launchd/disabled.plist").read_bytes())

    def test_ntp_server_configures_timed_and_netsetup(self) -> None:
        with mock.patch("os.chown"):
            bni.provision_data(self.data, None, None, "malum", "America/Chicago", "time.apple.com")
        self.assertEqual(
            self.disabled(),
            {**bni.DISABLED_SERVICES, **dict.fromkeys(bni.IDLE_DAEMONS, True), "com.apple.timed": False},
        )
        netsetup = plistlib.loads((self.data / "Library/LaunchDaemons/local.malum.netsetup.plist").read_bytes())
        self.assertEqual(
            netsetup["ProgramArguments"],
            [
                "/bin/sh",
                "-c",
                "/usr/sbin/networksetup -detectnewhardware; /usr/sbin/scutil --set ComputerName malum; "
                "/usr/sbin/scutil --set LocalHostName malum; /usr/sbin/scutil --set HostName malum; "
                "/usr/sbin/systemsetup -settimezone America/Chicago; "
                "/usr/sbin/systemsetup -setnetworktimeserver time.apple.com; "
                "/usr/sbin/systemsetup -setusingnetworktime on",
            ],
        )

    def test_no_ntp_omits_timed_override_and_ntp_commands(self) -> None:
        with mock.patch("os.chown"):
            bni.provision_data(self.data, None, None, ntp_server=None)
        self.assertNotIn("com.apple.timed", self.disabled())
        netsetup = plistlib.loads((self.data / "Library/LaunchDaemons/local.malum.netsetup.plist").read_bytes())
        self.assertEqual(netsetup["ProgramArguments"], ["/bin/sh", "-c", "/usr/sbin/networksetup -detectnewhardware"])

    def test_graphics_keeps_window_server_and_sshd_without_root_key(self) -> None:
        with mock.patch("os.chown"):
            bni.provision_data(self.data, None, None, ntp_server=None, enable_sshd=True, graphics=True)
        disabled = self.disabled()
        self.assertNotIn("com.apple.WindowServer", disabled)
        self.assertNotIn("com.apple.DumpPanic", disabled)
        self.assertFalse(disabled["com.openssh.sshd"])
        self.assertTrue(disabled["com.apple.mobileactivationd"])
        self.assertFalse((self.data / "private/var/root/.ssh").exists())
        self.assertEqual((self.data / "private/etc/ssh/sshd_config.d/000-malum.conf").read_text(), "UsePAM no\n")


class TestBootCommand(unittest.TestCase):
    GUID = "1b4e28ba-2fa1-11d2-883f-0016d3cca427"

    def test_renders_the_repository_template(self) -> None:
        line = bni.boot_command(bni.CMDLINE_TEMPLATE.read_text(), self.GUID)
        self.assertEqual(line, f"root=PARTUUID={self.GUID.upper()}\n")

    def test_rejects_bad_templates_and_guids(self) -> None:
        for template in ("root=/dev/disk0s2", "a root=PARTUUID={root_uuid}\nb", "root=PARTUUID={root_uuid} root=x",
                         "root=PARTUUID={root_uuid} {root_uuid}"):
            with self.assertRaises(ValueError, msg=template):
                bni.boot_command(template, self.GUID)
        with self.assertRaises(ValueError):
            bni.boot_command("root=PARTUUID={root_uuid}", "not-a-guid")

    def test_parser_defaults_keep_the_old_cli(self) -> None:
        args = bni.build_parser().parse_args([])
        self.assertEqual((args.size, args.out, args.boot_dir, args.account), ("48g", Path("build/work/malum-nvme.img"),
                                                                              None, None))
        self.assertFalse(args.no_xart_role)
        self.assertFalse(args.require_group)


@unittest.skipUnless(os.geteuid() == 0, "chowns to root")
class TestProvisionData(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.data = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def disabled(self, name: str = "disabled.plist") -> dict:
        return plistlib.loads((self.data / "private/var/db/com.apple.xpc.launchd" / name).read_bytes())

    def test_ssh_and_static_ip(self) -> None:
        bni.provision_data(self.data, KEY, ipaddress.IPv4Interface("10.0.2.250/24"), "malum", "America/Chicago")
        self.assertEqual(self.disabled(), {"com.apple.WindowServer": True, "com.apple.DumpPanic": True,
                                           **dict.fromkeys(bni.IDLE_DAEMONS, True), "com.openssh.sshd": False})
        self.assertEqual(self.disabled("disabled.501.plist"), dict.fromkeys(bni.IDLE_AGENTS, True))
        # No SEP, so these can't work on the Pi: mobileactivationd aborts on launch, intelligenceplatformd is jetsammed
        self.assertTrue(self.disabled()["com.apple.mobileactivationd"])
        self.assertTrue(self.disabled("disabled.501.plist")["com.apple.intelligenceplatformd"])
        keys = self.data / "private/var/root/.ssh/authorized_keys"
        self.assertEqual(keys.read_text(), KEY + "\n")
        self.assertEqual(keys.stat().st_mode & 0o777, 0o600)
        self.assertEqual(keys.parent.stat().st_mode & 0o777, 0o700)
        self.assertEqual((self.data / "private/etc/ssh/sshd_config.d/000-malum.conf").read_text(), "UsePAM no\n")
        daemon = plistlib.loads((self.data / "Library/LaunchDaemons/local.malum.en0.plist").read_bytes())
        self.assertEqual(daemon["ProgramArguments"],
                         ["/sbin/ifconfig", "en0", "inet", "10.0.2.250", "netmask", "255.255.255.0", "alias"])
        self.assertTrue(daemon["RunAtLoad"])
        netsetup = plistlib.loads((self.data / "Library/LaunchDaemons/local.malum.netsetup.plist").read_bytes())
        self.assertEqual(netsetup["ProgramArguments"], ["/bin/sh", "-c",
                         "/usr/sbin/networksetup -detectnewhardware; /usr/sbin/scutil --set ComputerName malum; "
                         "/usr/sbin/scutil --set LocalHostName malum; /usr/sbin/scutil --set HostName malum; "
                         "/usr/sbin/systemsetup -settimezone America/Chicago"])

    def test_keeps_existing_overrides_and_skips_optional_parts(self) -> None:
        path = self.data / "private/var/db/com.apple.xpc.launchd/disabled.plist"
        path.parent.mkdir(parents=True)
        path.write_bytes(plistlib.dumps({"com.apple.ftpd": True}))
        bni.provision_data(self.data, None, None)
        self.assertEqual(self.disabled(), {"com.apple.ftpd": True, "com.apple.WindowServer": True,
                                           "com.apple.DumpPanic": True, **dict.fromkeys(bni.IDLE_DAEMONS, True)})
        self.assertFalse((self.data / "private/var/root/.ssh").exists())
        self.assertEqual([f.name for f in (self.data / "Library/LaunchDaemons").iterdir()],
                         ["local.malum.netsetup.plist"])


if __name__ == "__main__":
    unittest.main()
