#!/usr/bin/env python3
"""Tests for build_nvme_image.provision_data (the headless Data-volume setup)."""
from __future__ import annotations

import contextlib
import errno
import io
import ipaddress
import os
import plistlib
import re
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import build_nvme_image as bni  # noqa: E402
import macos_account  # noqa: E402

KEY = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAITestKey jeff@macmini"


class TestValidateNtpServer(unittest.TestCase):
    def test_valid_servers(self) -> None:
        for host in ("time.apple.com", "pool.ntp.org", "0.us.pool.ntp.org", "192.168.1.1"):
            self.assertTrue(bni.validate_ntp_server(host), host)

    def test_invalid_servers(self) -> None:
        for host in ("", "-bad.host", "bad.host-", ".leading", "trailing.", "a..b", "time.apple.com;id", "a b"):
            self.assertFalse(bni.validate_ntp_server(host), host)


class TestApfsGrow(unittest.TestCase):
    """The image always gets the arm64 program. The Mac runs one that its own processor can run."""

    def build(self, machine: str) -> tuple:
        ran = []
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(bni, "run", lambda *cmd: ran.append(cmd)), \
                mock.patch.object(bni.platform, "machine", return_value=machine):
            host = bni.build_apfs_grow(Path(tmp, "apfs_grow"), Path(tmp, "apfs_grow_xart"))
            return host.name, [" ".join(cmd).replace(f"{tmp}/", "") for cmd in ran]

    def test_apple_silicon_runs_the_one_from_the_image(self) -> None:
        self.assertEqual(self.build("arm64"), ("apfs_grow", [
            f"clang -arch arm64 -O2 -o apfs_grow {bni.APFS_GROW_SRC}",
            "codesign -s - -f apfs_grow",
            "cp apfs_grow apfs_grow_xart",
            "codesign -s - -f --entitlements apfs_grow.entitlements apfs_grow_xart"]))

    def test_intel_gets_one_more(self) -> None:
        host, ran = self.build("x86_64")
        self.assertEqual((host, ran[:-1]), ("apfs_grow_host", self.build("arm64")[1]))
        self.assertEqual(ran[-1], f"clang -arch x86_64 -O2 -o apfs_grow_host {bni.APFS_GROW_SRC}")

    def test_groups_with_the_program_it_is_given(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            program = Path(tmp, "apfs_grow_host")
            program.write_text('#!/bin/sh\necho "$@" >> "$0.log"\n[ "$1" = vgadd ] || '
                               'case $3 in 0) echo old_role=1;; 1) echo old_role=64;; esac\n')
            program.chmod(0o755)
            self.assertTrue(bni.group_system_data(program, "disk9s1"))
            self.assertEqual(Path(f"{program}.log").read_text().splitlines()[-1], "vgadd disk9s1 0 1")


class TestProvisionDataHost(unittest.TestCase):
    """Non-root unit tests for provision_data (mocking os.chown so they run in Linux CI)."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.data = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def disabled(self) -> dict:
        return plistlib.loads((self.data / "private/var/db/com.apple.xpc.launchd/disabled.plist").read_bytes())

    def test_lskdd_is_merged_into_launchds_overrides(self) -> None:
        path = self.data / "private/var/db/com.apple.xpc.launchd/disabled.plist"
        base = {**bni.DISABLED_SERVICES, **dict.fromkeys(bni.IDLE_DAEMONS, True)}
        self.assertTrue(base["com.apple.lskdd"])
        other = {"com.apple.ftpd": True, "org.example.kept": False}
        for before in (None, {}, other, {**other, "com.apple.lskdd": True}, {**other, "com.apple.lskdd": False}):
            with self.subTest(before=before), mock.patch("os.lchown"):
                path.unlink(missing_ok=True)
                if before is not None:
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(plistlib.dumps(before, fmt=plistlib.FMT_BINARY))
                for _ in range(2):  # a second run changes nothing
                    bni.provision_data(self.data, None, None)
                    self.assertEqual(self.disabled(), {**(before or {}), **base})

    def test_ntp_server_configures_timed_and_netsetup(self) -> None:
        with mock.patch("os.lchown"):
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

    def test_software_update_only_installs_security_data(self) -> None:
        with mock.patch("os.lchown"):
            bni.provision_data(self.data, None, None)
        path = self.data / "Library/Preferences/com.apple.SoftwareUpdate.plist"
        prefs = plistlib.loads(path.read_bytes())
        self.assertEqual({k for k, on in prefs.items() if on},
                         {"ConfigDataInstall", "DisableSoftwareUpdateBadging"})
        self.assertIs(prefs["SplatEnabled"], False)
        self.assertNotIn("AutomaticCheckEnabled", prefs)  # turning the check off would stop the data updates

    def test_no_ntp_omits_timed_override_and_ntp_commands(self) -> None:
        with mock.patch("os.lchown"):
            bni.provision_data(self.data, None, None, ntp_server=None)
        self.assertNotIn("com.apple.timed", self.disabled())
        netsetup = plistlib.loads((self.data / "Library/LaunchDaemons/local.malum.netsetup.plist").read_bytes())
        self.assertEqual(netsetup["ProgramArguments"], ["/bin/sh", "-c", "/usr/sbin/networksetup -detectnewhardware"])

    def test_display_keep_job_is_installed(self) -> None:
        with mock.patch("os.lchown"):
            built = self.data / "built"
            built.write_bytes(b"program")
            bni.provision_data(self.data, None, None, "malum", "America/Chicago", None, display_keep=built)
        job = self.data / "Library/LaunchDaemons/local.malum.display-keep.plist"
        self.assertEqual(job.read_bytes(), (bni.SCRIPTS / job.name).read_bytes())
        program = self.data / plistlib.loads(job.read_bytes())["ProgramArguments"][0].lstrip("/")
        self.assertEqual((program.read_bytes(), program.stat().st_mode & 0o777), (b"program", 0o755))

    def test_graphics_keeps_window_server_and_sshd_without_root_key(self) -> None:
        with mock.patch("os.lchown"):
            bni.provision_data(self.data, None, None, ntp_server=None, enable_sshd=True, graphics=True)
        disabled = self.disabled()
        self.assertNotIn("com.apple.WindowServer", disabled)
        self.assertNotIn("com.apple.DumpPanic", disabled)
        self.assertFalse(disabled["com.openssh.sshd"])
        for label in ("peakpowermanagerd", "iomfb_fdr_loader"):
            self.assertTrue(disabled["com.apple." + label])
        self.assertFalse((self.data / "private/var/root/.ssh").exists())
        self.assertEqual((self.data / "private/etc/ssh/sshd_config.d/000-malum.conf").read_text(), "UsePAM no\n")

    def test_the_desktop_picture_stays_on(self) -> None:
        # Without WallpaperAgent the desktop is black and no picture can be set (issue #109).
        with mock.patch("os.lchown"):
            bni.provision_data(self.data, None, None, ntp_server=None)
        user = self.data / "private/var/db/com.apple.xpc.launchd/disabled.501.plist"
        self.assertNotIn("com.apple.wallpaper.agent", plistlib.loads(user.read_bytes()))

    def test_coreauth_is_opt_in(self) -> None:
        user = self.data / "private/var/db/com.apple.xpc.launchd/disabled.501.plist"
        with mock.patch("os.lchown"):
            bni.provision_data(self.data, None, None, ntp_server=None)
        self.assertTrue(set(bni.COREAUTH_DAEMONS).isdisjoint(self.disabled()))
        self.assertTrue(set(bni.COREAUTH_AGENTS).isdisjoint(plistlib.loads(user.read_bytes())))
        self.assertFalse(bni.build_parser().parse_args([]).disable_coreauth)
        with mock.patch("os.lchown"):
            bni.provision_data(self.data, None, None, ntp_server=None, disable_coreauth=True)
        self.assertEqual({k: self.disabled()[k] for k in bni.COREAUTH_DAEMONS},
                         {"com.apple.CoreAuthentication.daemon": True})
        self.assertEqual({k: plistlib.loads(user.read_bytes())[k] for k in bni.COREAUTH_AGENTS},
                         {"com.apple.CoreAuthentication.agent": True})
        # The measured labels from PR #33 that launchd can disable are in the lists.
        self.assertLessEqual({"com.apple.imagent", "com.apple.accessibility.axassetsd", "com.apple.rapportd"},
                             set(bni.IDLE_AGENTS))
        self.assertTrue(set(bni.COREAUTH_DAEMONS + bni.COREAUTH_AGENTS).isdisjoint(bni.IDLE_DAEMONS + bni.IDLE_AGENTS))


WEBKIT_GPU_PROFILE = Path("/System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework/Versions/A/Resources/"
                          "com.apple.WebKit.GPUProcess.sb")


def map_exec_subpaths(profile: str) -> list[str]:
    """The subpaths of a sandbox profile's top-level (allow file-map-executable ...) rules."""
    paths = []
    for start in (m.start() for m in re.finditer(r"^\(allow file-map-executable\b", profile, re.M)):
        depth = 0
        for end in range(start, len(profile)):
            depth += {"(": 1, ")": -1}.get(profile[end], 0)
            if not depth:
                break
        for group in re.findall(r"\(subpath([^()]*)\)", profile[start:end + 1]):
            paths += re.findall(r'"([^"]+)"', group)
    return paths


class TestInstallBundle(unittest.TestCase):
    """Safari's GPU process must be able to load the plug-in, not only WindowServer."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        root = Path(self.tmp.name)
        self.system, self.data = root / "system", root / "data"
        self.bundle = root / "MalumV3DMetal.bundle"
        (self.bundle / "Contents/MacOS").mkdir(parents=True)
        (self.system / "System/Library/Extensions").mkdir(parents=True)
        (self.data / "Library/GPUBundles").mkdir(parents=True)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def install(self) -> list[tuple]:
        with mock.patch.object(bni, "run") as run:
            bni.install_bundle(self.bundle, self.system, self.data)
        return [c.args for c in run.call_args_list]

    def test_goes_to_the_system_volume_only(self) -> None:
        dest = str(self.system / "System/Library/Extensions/MalumV3DMetal.bundle")
        calls = self.install()
        self.assertEqual(calls[0], ("ditto", str(self.bundle), dest))
        self.assertTrue(all(c[-1] == dest for c in calls))

    def test_refuses_a_copy_that_would_hide_it(self) -> None:
        for path in (self.data / "Library/GPUBundles", self.system / "System/Library/Extensions"):
            old = path / self.bundle.name
            old.symlink_to("/nonexistent")
            with self.assertRaises(SystemExit):
                self.install()
            old.unlink()

    def test_the_try_script_covers_the_same_places(self) -> None:
        script = (Path(__file__).resolve().parents[1] / "scripts/malum-plugin-try.sh").read_text()
        self.assertIn("${MALUM_TRY_SYSTEM:-/" + bni.METAL_BUNDLE_DIR + "}", script)
        self.assertIn("${MALUM_TRY_LIBRARY:-/" + bni.METAL_OVERRIDE_DIR + "}", script)

    def test_profile_parser(self) -> None:
        text = ('(allow file-map-executable\n (subpath "/a/b")\n (subpath "/c"))\n(allow file-read* (subpath "/d"))\n'
                '(allow file-map-executable (subpath\n "/e"\n "/f"))\n')
        self.assertEqual(map_exec_subpaths(text), ["/a/b", "/c", "/e", "/f"])

    @unittest.skipUnless(WEBKIT_GPU_PROFILE.is_file(), "needs macOS's WebKit sandbox profile")
    def test_webkit_gpu_process_may_map_the_installed_bundle(self) -> None:
        allowed = map_exec_subpaths(WEBKIT_GPU_PROFILE.read_text())
        self.assertIn("/" + bni.METAL_BUNDLE_DIR, allowed)
        self.assertNotIn("/" + bni.METAL_OVERRIDE_DIR, allowed)  # if this changes, the simpler place works again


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
        self.assertEqual(args.hostname, "malum")
        self.assertFalse(args.no_xart_role)
        self.assertFalse(args.require_group)


# The attach and partition cases are from Sven Guenther's PR #33 (github.com/Cam396/ProjectMalum/pull/33,
# 1860236), where they tested his parse_hdiutil_attach_disk and validate_partition_for_container.
class TestAttachedImage(unittest.TestCase):
    @staticmethod
    def disk_list(*contents: str) -> dict:
        parts = [{"DeviceIdentifier": f"disk6s{i}", "Content": c} for i, c in enumerate(contents, 1)]
        return {"AllDisksAndPartitions": [{"DeviceIdentifier": "disk6", "Partitions": parts}]}

    def test_whole_disk_skips_the_synthesized_apfs_container(self) -> None:
        # hdiutil can list the container disk macOS synthesizes before the image's own GPT disk.
        entities = [
            {"dev-entry": "/dev/disk10", "content-hint": bni.APFS_CONTAINER_HINT},
            {"dev-entry": "/dev/disk10s1", "content-hint": "41504653-0000-11AA-AA11-00306543ECAC"},
            {"dev-entry": "/dev/disk6", "content-hint": "GUID_partition_scheme"},
            {"dev-entry": "/dev/disk6s1", "content-hint": "Microsoft Basic Data"},
        ]
        self.assertEqual(bni.whole_disk(entities), "/dev/disk6")
        self.assertEqual(bni.whole_disk([{"dev-entry": "/dev/disk8", "content-hint": ""}]), "/dev/disk8")

    def test_apfs_partition_must_be_the_only_apfs_partition(self) -> None:
        with mock.patch.object(bni, "plist", return_value=self.disk_list("EFI", "Apple_APFS")):
            self.assertEqual(bni.apfs_partition("/dev/disk6"), "/dev/disk6s2")
        for contents in (("EFI", "Microsoft Basic Data"), ("Apple_APFS", "Apple_APFS")):
            with mock.patch.object(bni, "plist", return_value=self.disk_list(*contents)):
                with self.assertRaises(SystemExit, msg=str(contents)):
                    bni.apfs_partition("/dev/disk6")

    def test_isc_partition_by_name_or_type(self) -> None:
        for isc in ("Apple_APFS_ISC", bni.ISC_TYPE):
            with mock.patch.object(bni, "plist", return_value=self.disk_list("EFI", "Apple_APFS", isc)):
                self.assertEqual(bni.isc_partition("/dev/disk6"), "/dev/disk6s3")
        with mock.patch.object(bni, "plist", return_value=self.disk_list("EFI", "Apple_APFS", "Microsoft Basic Data")):
            with self.assertRaises(SystemExit):
                bni.isc_partition("/dev/disk6")


class TestStoppedBuild(unittest.TestCase):
    def test_the_tools_folder_is_handed_back_before_the_first_tool(self) -> None:
        """Otherwise rm -rf ~/Malum fails after a build that was stopped."""
        class Stop(Exception):
            pass

        with tempfile.TemporaryDirectory() as tmp:
            top = Path(tmp)
            for name in (bni.OS_DMG, bni.SYSTEMOS_DMG, bni.APPOS_DMG):
                (top / name).touch()
            argv = ["x", "--rootfs-dir", tmp, "--out", str(top / "o.img"), "--size", "30g", "--tools-dir", str(top / "tools")]
            with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "platform", "darwin"), \
                    mock.patch.object(os, "geteuid", return_value=0), mock.patch.object(bni.signal, "signal"), \
                    mock.patch.dict(os.environ, {"SUDO_UID": "501", "SUDO_GID": "20"}), \
                    mock.patch.object(bni, "build_apfs_grow", side_effect=Stop), \
                    mock.patch.object(os, "chown") as chown, self.assertRaises(Stop):
                bni.main()
            chown.assert_called_once_with(top / "tools", 501, 20)


class TestUmask(unittest.TestCase):
    """The caller's umask must not decide who can read the volumes."""

    def modes(self, umask: int) -> dict:
        """Runs main() under umask, with the steps that fill the volumes on folders; returns {path: mode}."""
        with tempfile.TemporaryDirectory() as tmp:
            top = Path(tmp)
            data, system, preboot = top / "Data", top / "System", top / "Preboot"
            db = data / "private/var/db/dslocal/nodes/Default"
            template = system / "System/Library/User Template/Non_localized"
            version = system / "System/Library/CoreServices/SystemVersion.plist"
            for folder in (db / "users", db / "groups", template, version.parent, preboot):
                folder.mkdir(parents=True)
            (db / "users").chmod(0o700)  # as in Apple's template
            for group in ("admin", "staff"):
                (db / "groups" / f"{group}.plist").write_bytes(plistlib.dumps({"users": ["root"]}))
            version.write_bytes(plistlib.dumps({"ProductVersion": "27.2.1", "ProductBuildVersion": "26B131"}))
            account, login = top / "account.plist", top / "kcpassword"
            macos_account.write_private(account, plistlib.dumps(macos_account.record("cam", "secret")))
            macos_account.write_private(login, macos_account.kcpassword("secret"))
            before = set(top.rglob("*"))

            def build(made: list) -> None:
                bni.provision_data(data, KEY, None)
                macos_account.install(data, system, account, login, KEY)
                for name in ("OS", "App"):
                    bni.copy_cryptex(Path("/images/x.dmg"), preboot / "Cryptexes" / name)

            old = os.umask(umask)
            try:
                with mock.patch.object(bni, "build", build), mock.patch("os.lchown"), \
                        mock.patch.object(bni, "attach"), mock.patch.object(bni, "detach"), \
                        mock.patch.object(bni, "whole_disk"), mock.patch.object(bni, "apfs_partition"), \
                        mock.patch.object(bni, "container_for_store",
                                          return_value={"Volumes": [{"DeviceIdentifier": "disk11s1"}]}), \
                        mock.patch.object(bni, "plist", return_value={"MountPoint": "/Volumes/x"}), \
                        mock.patch.object(bni, "run"):
                    bni.main()
            finally:
                os.umask(old)
            return {str(p.relative_to(top)): p.stat().st_mode & 0o777 for p in set(top.rglob("*")) - before}

    def test_a_strict_umask_changes_nothing(self) -> None:
        strict = self.modes(0o077)
        self.assertEqual(strict, self.modes(0o022))
        for folder in ("Preboot/Cryptexes", "Preboot/Cryptexes/OS", "Preboot/Cryptexes/App",
                       "Data/Library/Application Support/com.apple.wallpaper", "Data/Library/LaunchDaemons"):
            self.assertEqual(strict[folder], 0o755, folder)

    def test_secrets_stay_with_their_owner(self) -> None:
        modes = self.modes(0o077)
        for path, mode in (("Data/private/var/db/dslocal/nodes/Default/users/cam.plist", 0o600),
                           ("Data/private/etc/kcpassword", 0o600),
                           ("Data/private/var/root/.ssh", 0o700),
                           ("Data/private/var/root/.ssh/authorized_keys", 0o600),
                           ("Data/Users/cam/.ssh", 0o700),
                           ("Data/Users/cam/.ssh/authorized_keys", 0o600)):
            self.assertEqual(modes[path], mode, path)


@unittest.skipUnless(os.geteuid() == 0, "chowns to root")
class TestProvisionData(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.data = Path(self.tmp.name)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def disabled(self, name: str = "disabled.plist") -> dict:
        return plistlib.loads((self.data / "private/var/db/com.apple.xpc.launchd" / name).read_bytes())

    def test_the_comment_of_a_key_stays_at_home(self) -> None:
        path = self.data / "key.pub"
        for comment in ("", " firstname@Firstnames-MacBook-Air.local", " My work key"):
            path.write_text(f"ssh-ed25519 AAAAC3Nz{comment}\n")
            self.assertEqual(bni.read_public_key(path), "ssh-ed25519 AAAAC3Nz")

    def test_ssh_and_static_ip(self) -> None:
        bni.provision_data(self.data, KEY, ipaddress.IPv4Interface("10.0.2.250/24"), "malum", "America/Chicago")
        self.assertEqual(self.disabled(), {"com.apple.WindowServer": True, "com.apple.DumpPanic": True,
                                           **dict.fromkeys(bni.IDLE_DAEMONS, True), "com.openssh.sshd": False})
        self.assertEqual(self.disabled("disabled.501.plist"), dict.fromkeys(bni.IDLE_AGENTS, True))
        self.assertNotIn("com.apple.mobileactivationd", self.disabled())  # launchd would ignore it
        self.assertIs(self.disabled()["com.apple.fairplayd"], True)  # Music waits for it forever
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


class TestBusyPartition(unittest.TestCase):
    """macOS can hold a partition for a moment after an unmount that it has reported as done."""

    def opened(self, *results, ours: bool = True, stop: BaseException | None = None) -> tuple:
        """(what open_partition returned or raised, how often it opened, how long it slept). results: one per try, and
        the last one again and again."""
        opens, clock = [], [0.0]

        def opening(path: str, flags: int) -> int:
            opens.append((path, flags))
            result = results[min(len(opens), len(results)) - 1]
            if isinstance(result, int):
                return result
            raise result

        def sleep(seconds: float) -> None:
            clock[0] += seconds

        images = [{"image-path": "/other.img", "system-entities": [{"dev-entry": "/dev/disk4"}]},
                  {"image-path": "/new.img" if ours else "/else.img",
                   "system-entities": [{"dev-entry": "/dev/disk14"}, {"dev-entry": "/dev/disk14s2"}]}]
        with mock.patch.object(bni.os, "open", opening), mock.patch.object(bni.os, "close") as closed, \
                mock.patch.object(bni.time, "sleep", sleep), \
                mock.patch.object(bni.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(bni, "plist", return_value={"images": images}, side_effect=stop) as info, \
                mock.patch.object(bni.os.path, "samefile", lambda a, b: str(a) == str(b)), \
                contextlib.redirect_stdout(io.StringIO()) as said:
            try:
                got = bni.open_partition("/dev/disk14s2", Path("/new.img"), "/dev/disk14")
            except (OSError, SystemExit) as error:
                got = error
        self.assertEqual(set(opens), {("/dev/rdisk14s2", os.O_RDWR)})
        self.info, self.closed = info.call_count, [c.args for c in closed.call_args_list]
        self.told = said.getvalue().count("[NVME-IMG]")  # what the installer shows; the rest is only in its log
        return got, len(opens), round(clock[0], 1)

    BUSY = OSError(errno.EBUSY, "Resource busy")

    def test_free_at_once(self) -> None:
        self.assertEqual(self.opened(7), (7, 1, 0))
        self.assertEqual(self.info, 0)  # nothing more than before

    def test_busy_twice(self) -> None:
        self.assertEqual(self.opened(self.BUSY, self.BUSY, 7), (7, 3, 0.2))
        self.assertEqual((self.info, self.closed, self.told), (1, [], 0))

    def test_busy_for_good(self) -> None:
        got, _, slept = self.opened(self.BUSY)
        self.assertIsInstance(got, SystemExit)
        self.assertRegex(got.code, "disk14s2 busy for 20 seconds. Nothing was written")
        self.assertAlmostEqual(slept, bni.BUSY_SECONDS, delta=0.11)
        self.assertEqual(self.told, 1)

    def test_another_error_stops_at_once(self) -> None:
        denied = PermissionError(errno.EPERM, "Operation not permitted")
        self.assertEqual(self.opened(denied), (denied, 1, 0))
        self.assertEqual(self.opened(self.BUSY, denied), (denied, 2, 0.1))

    def test_another_image_got_the_number(self) -> None:
        got, _, _ = self.opened(self.BUSY, 7, ours=False)
        self.assertIsInstance(got, SystemExit)
        self.assertIn("no longer the new image", got.code)
        self.assertEqual(self.closed, [(7,)])

    def test_a_stop_during_the_check_closes_the_partition(self) -> None:
        """Or the image couldn't be detached on the way out."""
        stop = SystemExit(143)
        self.assertEqual(self.opened(self.BUSY, 7, stop=stop)[0], stop)
        self.assertEqual(self.closed, [(7,)])

    def test_a_check_that_fails_writes_nothing(self) -> None:
        got, _, _ = self.opened(self.BUSY, 7, stop=FileNotFoundError(errno.ENOENT, "gone"))
        self.assertIsInstance(got, SystemExit)
        self.assertRegex(got.code, "couldn't check that /dev/disk14 is still the new image .*Nothing was written")
        self.assertEqual(self.closed, [(7,)])

    def test_the_image_is_compared_as_a_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            new, other = Path(tmp, "private", "new.img"), Path(tmp, "private", "other.img")
            new.parent.mkdir()
            new.touch()
            other.touch()
            Path(tmp, "tmp").symlink_to(new.parent)  # /tmp and /private/tmp
            Path(tmp, "link.img").symlink_to(new)
            os.link(new, Path(tmp, "second.img"))  # like /System/Volumes/Data: no link that realpath could follow
            for reported, wanted in ((new, True), (Path(tmp, "tmp/new.img"), True), (Path(tmp, "link.img"), True),
                                     (Path(tmp, "second.img"), True), (other, False)):
                images = [{"image-path": "ram://1"}, {"image-path": str(Path(tmp, "gone")),
                                                      "system-entities": [{"dev-entry": "/dev/disk3"}]},
                          {"image-path": str(reported), "system-entities": [{"dev-entry": "/dev/disk4"}]}]
                with mock.patch.object(bni, "plist", return_value={"images": images}):
                    self.assertIs(bni.attached(new, "/dev/disk4"), wanted, reported)
                    self.assertIs(bni.attached(new, "/dev/disk5"), False)
                    with self.assertRaises(FileNotFoundError):
                        bni.attached(new, "/dev/disk3")


class TestInstallTypesBundle(unittest.TestCase):
    """About This Mac Raspberry Pi 5 icon bundle: contents and all install routes."""

    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.data = self.root / "data"
        self.data.mkdir()

    def types_parent(self) -> Path:
        return self.data / bni.TYPES_DIR

    def check_installed(self, dest: Path) -> None:
        self.assertTrue(dest.is_dir())
        for dirpath, _dirnames, filenames in os.walk(dest):
            dp = Path(dirpath)
            self.assertEqual(dp.stat().st_mode & 0o777, 0o755, dp)
            for name in filenames:
                fp = dp / name
                self.assertEqual(fp.stat().st_mode & 0o777, 0o644, fp)
        self.assertEqual(
            (dest / "Contents/Info.plist").read_bytes(),
            (bni.TYPES_BUNDLE / "Contents/Info.plist").read_bytes(),
        )
        self.assertEqual(
            (dest / "Contents/Resources/RaspberryPi5.icns").read_bytes(),
            (bni.TYPES_BUNDLE / "Contents/Resources/RaspberryPi5.icns").read_bytes(),
        )

    def test_bundle_plist_and_icns(self) -> None:
        plist_data = plistlib.loads((bni.TYPES_BUNDLE / "Contents/Info.plist").read_bytes())
        decls = plist_data["UTExportedTypeDeclarations"]
        codes = [c for d in decls for c in d["UTTypeTagSpecification"]["com.apple.device-model-code"]]
        self.assertIn("VirtualMac2,1", codes)
        icon = (bni.TYPES_BUNDLE / "Contents/Resources/RaspberryPi5.icns").read_bytes()
        self.assertTrue(icon.startswith(b"icns"))

    def test_install_modes_owner_idempotent_and_leaves_others_alone(self) -> None:
        parent = self.types_parent()
        other = parent / "OtherTypes.bundle/Contents"
        other.mkdir(parents=True)
        (other / "Info.plist").write_text("keep")

        with mock.patch.object(os, "geteuid", return_value=0), mock.patch.object(os, "chown") as chown:
            self.assertTrue(bni.install_types_bundle(self.data, create_dir=True))
        dest = parent / bni.TYPES_NAME
        self.check_installed(dest)
        chowned = {c.args for c in chown.call_args_list}
        self.assertTrue(all(uid == 0 and gid == 0 for _, uid, gid in chowned))
        self.assertGreaterEqual(len(chowned), 5)

        # Second run changes nothing and leaves other bundles untouched.
        before = {p.relative_to(dest): (p.stat().st_mode & 0o777, p.read_bytes() if p.is_file() else None)
                  for p in sorted(dest.rglob("*"))}
        self.assertTrue(bni.install_types_bundle(self.data, create_dir=True))
        after = {p.relative_to(dest): (p.stat().st_mode & 0o777, p.read_bytes() if p.is_file() else None)
                 for p in sorted(dest.rglob("*"))}
        self.assertEqual(before, after)
        self.assertEqual(sorted(p.name for p in parent.iterdir()), [bni.TYPES_NAME, "OtherTypes.bundle"])
        self.assertEqual((other / "Info.plist").read_text(), "keep")

    def test_missing_folder_does_not_fail_when_not_creating(self) -> None:
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            ok = bni.install_types_bundle(self.data, create_dir=False)
        self.assertFalse(ok)
        self.assertFalse(self.types_parent().exists())
        self.assertEqual(len(buf.getvalue().strip().splitlines()), 1)

    def test_creates_missing_folder_when_allowed(self) -> None:
        self.assertTrue(bni.install_types_bundle(self.data, create_dir=True))
        self.check_installed(self.types_parent() / bni.TYPES_NAME)

    def test_plugin_install_script_copies_types_bundle(self) -> None:
        import shutil
        import subprocess

        script = Path(__file__).resolve().parents[1] / "scripts/malum-plugin-install.sh"
        bin_dir = self.root / "bin"
        bin_dir.mkdir()
        for name, body in (
            ("id", "echo 0"),
            ("codesign", "echo 'CDHash=0000000000000000000000000000000000000000' >&2; exit 0"),
            ("chown", "exit 0"),
            ("perl", "exit 0"),
            ("sync", "exit 0"),
            ("sudo", f'echo "$@" >> "{self.root}/sudo.log"; exit 1'),
        ):
            tool = bin_dir / name
            tool.write_text(f"#!/bin/sh\n{body}\n")
            tool.chmod(0o755)

        bundle = self.root / "MalumV3DMetal.bundle"
        (bundle / "Contents/MacOS").mkdir(parents=True)
        exe = bundle / "Contents/MacOS/MalumV3DMetal"
        exe.write_bytes(b"fake")
        exe.chmod(0o755)
        (self.data / "Library/LaunchDaemons").mkdir(parents=True)
        env = {**os.environ, "MALUM_TEST_ROOT": str(self.data), "PATH": f"{bin_dir}:{os.environ['PATH']}"}

        # Missing folder on Data does not fail the install.
        r = subprocess.run(["sh", str(script), str(bundle)], env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("keeps its usual picture", r.stdout)
        self.assertFalse(self.types_parent().exists())

        # Existing folder: installs bundle, leaves other bundles untouched, second run changes nothing.
        other = self.types_parent() / "OtherTypes.bundle/Contents"
        other.mkdir(parents=True)
        (other / "Info.plist").write_text("keep")
        for _ in range(2):
            r = subprocess.run(["sh", str(script), str(bundle)], env=env, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.check_installed(self.types_parent() / bni.TYPES_NAME)
            self.assertEqual(sorted(p.name for p in self.types_parent().iterdir()),
                             [bni.TYPES_NAME, "OtherTypes.bundle"])
            self.assertEqual((other / "Info.plist").read_text(), "keep")
        self.assertFalse((self.root / "sudo.log").exists())

        # Run with sudo: the user's list of types is renewed. An error there doesn't stop the install.
        core_types = self.types_parent().parents[1]
        support = "System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support"
        lsregister = self.data / support / "lsregister"
        lsregister.parent.mkdir(parents=True)
        lsregister.write_text("#!/bin/sh\n")
        lsregister.chmod(0o755)
        env["SUDO_USER"] = "someone"
        r = subprocess.run(["sh", str(script), str(bundle)], env=env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual((self.root / "sudo.log").read_text(), f"-u someone {lsregister} -f {core_types}\n")
        self.assertIn("may keep its usual picture", r.stdout)
        shutil.rmtree(self.types_parent() / bni.TYPES_NAME)


class TestCopyCryptex(unittest.TestCase):
    """Apple's two extra system images are opened without mounting them, then mounted, copied and closed."""

    def copied(self, volumes: int = 1, fails: str = "") -> tuple[list[str], str | int | None]:
        said: list[str] = []

        def plist(*cmd: str) -> dict:
            said.append(" ".join(cmd))
            return {
                "hdiutil attach": {"system-entities": [
                    {"dev-entry": "/dev/disk11", "content-hint": bni.APFS_CONTAINER_HINT},
                    {"dev-entry": "/dev/disk11s1"}, {"dev-entry": "/dev/disk10"}]},
                "diskutil list": {"AllDisksAndPartitions": [{"DeviceIdentifier": "disk10"}]},
                "diskutil apfs": {"Containers": [
                    {"PhysicalStores": [{"DeviceIdentifier": "disk0s4"}], "Volumes": [{"DeviceIdentifier": "disk1s1"}]},
                    {"PhysicalStores": [{"DeviceIdentifier": "disk10"}],
                     "Volumes": [{"DeviceIdentifier": f"disk11s{i + 1}"} for i in range(volumes)]}]},
                "diskutil info": {"MountPoint": "/Volumes/System 2"},
            }[" ".join(cmd[:2])]

        def run(*cmd: str) -> str:
            said.append(" ".join(cmd))
            if fails and fails in said[-1]:
                sys.exit(f"{fails} failed")
            return ""

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(bni, "plist", plist), \
                mock.patch.object(bni, "run", run):
            self.dest = Path(tmp) / "Cryptexes/OS"
            try:
                bni.copy_cryptex(Path("/images/os.dmg"), self.dest)
            except SystemExit as error:
                return said, error.code
        return said, None

    def test_mounts_in_a_step_of_its_own(self) -> None:
        said, error = self.copied()
        self.assertIsNone(error)
        self.assertEqual(said[0], "hdiutil attach -plist -nobrowse -readonly -nomount /images/os.dmg")
        self.assertEqual([c for c in said if c.split()[1] in ("mount", "/Volumes/System", "detach")],
                         ["diskutil mount readOnly /dev/disk11s1", f"ditto /Volumes/System 2 {self.dest}",
                          "hdiutil detach /dev/disk10"])

    def test_always_closes_the_image(self) -> None:
        for kw, why in (({"fails": "diskutil mount"}, "diskutil mount failed"), ({"fails": "ditto"}, "ditto failed"),
                        ({"volumes": 0}, "expected one volume"), ({"volumes": 2}, "expected one volume")):
            with self.subTest(kw):
                said, error = self.copied(**kw)
                self.assertIn(why, str(error))
                self.assertEqual(said[-1], "hdiutil detach /dev/disk10")

    def test_failed_question_says_why(self) -> None:
        with self.assertRaises(SystemExit) as failed:
            bni.plist("sh", "-c", "echo no mountable file systems >&2; exit 3")
        self.assertRegex(str(failed.exception.code), r"failed \(3\):\nno mountable file systems")


if __name__ == "__main__":
    unittest.main()
