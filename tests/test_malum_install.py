#!/usr/bin/env python3
"""Tests for boards/raspberry-pi-5/installer/malum_install.py checks that run without a Mac."""
from __future__ import annotations

import errno
import gzip
import hashlib
import io
import os
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401

import malum_install as mi  # noqa: E402
import metal_plugin  # noqa: E402


def kernel(args: bytes = b"debug=0x14a serial=3 -v keepsyms=1 malum_pi5=1 malum_sdhci_rw=1", extra: bytes = b"") -> bytes:
    data = bytearray(0x10000)
    data[0x38:0x3C] = b"ARM\x64"
    data[0x4000:0x4000 + len(args) + 1] = args + b"\0"
    data[0x6000:0x6000 + len(extra)] = extra
    return bytes(data)


class TestCard(unittest.TestCase):
    """A kernel without malum_sdhci_rw=1 opens the microSD card read-only."""

    def check(self, bus: str, words: str, **options) -> None:
        args = mock.Mock(boot_from_base=False, build_kernel=False, **options)
        mi.check_card(args, mock.Mock(drive=mock.Mock(bus=bus), kernel={"boot_args": words}, manifest=None))

    def test_card(self):
        for bus in ("Secure Digital", "SD"):
            self.check(bus, "malum_pi5=1 malum_sdhci_rw=1")
            with self.assertRaisesRegex(mi.InstallError, "is an SD card.*malum_sdhci_rw=1"):
                self.check(bus, "malum_pi5=1 malum_sdhci_rw=0")
        self.check("USB", "malum_pi5=1")

    def test_kernel_warning(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "kernel"
            path.write_bytes(kernel(b"debug=0x14a serial=3 malum_pi5=1"))
            self.assertIn("read-only", mi.check_kernel(path)["warnings"][0])


class TestMetalPlugin(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)
        self.bundle = self.dir / "in" / metal_plugin.NAME
        for name in metal_plugin.FILES:
            (self.bundle / name).parent.mkdir(parents=True, exist_ok=True)
            (self.bundle / name).write_text(name)

    def test_fetch(self):
        release = self.dir / "release.tar.gz"
        release.write_bytes(metal_plugin.pack(self.bundle))
        self.assertEqual(release.read_bytes(), metal_plugin.pack(self.bundle))
        digest = hashlib.sha256(release.read_bytes()).hexdigest()
        cache = self.dir / "cache"
        with mock.patch.multiple(metal_plugin, URL=release.as_uri(), SHA256=digest, BYTES=release.stat().st_size):
            for _ in range(2):
                got = mi.media.fetch_plugin(cache)
                for name, mode in metal_plugin.FILES.items():
                    self.assertEqual((got / name).read_text(), name)
                    self.assertEqual((got / name).stat().st_mode & 0o777, mode)
        with mock.patch.multiple(metal_plugin, URL=release.as_uri(), SHA256="0" * 64, BYTES=release.stat().st_size):
            with self.assertRaisesRegex(mi.media.MediaError, "pinned SHA-256"):
                mi.media.fetch_plugin(cache)

    def test_only_these_files(self):
        (self.bundle / "Contents/more").write_text("")
        with self.assertRaises(ValueError):
            metal_plugin.pack(self.bundle)


class TestBootArgs(unittest.TestCase):
    def test_words_are_added_or_replaced(self):
        merged = mi.build_kernel.merged_boot_args
        default = mi.build_kernel.DEFAULT_BOOT_ARGS
        self.assertIn("malum_sdhci_rw=1", default.split())  # a microSD card is read-only without it
        self.assertEqual(merged(None), default)
        self.assertEqual(merged("pi5_pcie_gen=3"), default + " pi5_pcie_gen=3")
        self.assertEqual(merged("fips_mode=0"), default.replace(" fips_mode=4", "") + " fips_mode=0")


class TestKernelCheck(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name) / "kernel_2712_macos27.img"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_reads_boot_args_and_hash(self) -> None:
        self.path.write_bytes(kernel())
        info = mi.check_kernel(self.path)
        self.assertEqual(info["boot_args"], "debug=0x14a serial=3 -v keepsyms=1 malum_pi5=1 malum_sdhci_rw=1")
        self.assertEqual(info["warnings"], [])
        self.assertEqual(len(info["sha256"]), 64)

    def test_reads_boot_args_of_older_releases(self) -> None:
        self.path.write_bytes(kernel(b"debug=0x14e serial=3 malum_pi5=1 malum_sdhci_rw=1"))
        self.assertEqual(mi.check_kernel(self.path)["boot_args"], "debug=0x14e serial=3 malum_pi5=1 malum_sdhci_rw=1")

    def test_refuses_single_user_and_non_kernels(self) -> None:
        self.path.write_bytes(kernel(b"debug=0x14a serial=3 malum_pi5=1 -s"))
        with self.assertRaisesRegex(mi.InstallError, "single-user"):
            mi.check_kernel(self.path)
        self.path.write_bytes(bytes(0x10000))
        with self.assertRaisesRegex(mi.InstallError, "not a kernel_2712"):
            mi.check_kernel(self.path)
        with self.assertRaisesRegex(mi.InstallError, "malum_pack.py"):
            mi.check_kernel(Path(self.tmp.name) / "missing.img")

    def test_warns_when_root_is_matched_by_role(self) -> None:
        self.path.write_bytes(kernel(extra=b"<dict>" + mi.ROOT_MATCH_SYSTEM + b"</dict>"))
        self.assertIn("--root-dev system", mi.check_kernel(self.path)["warnings"][0])

    def test_compresses_with_and_without_pigz(self) -> None:
        raw = kernel() * 50
        self.assertEqual(gzip.decompress(mi.compress(raw)), raw)
        with mock.patch.object(mi.shutil, "which", lambda name: None):
            self.assertEqual(mi.compress(raw), gzip.compress(raw, mtime=0))
        with mock.patch.object(mi.shutil, "which", lambda name: "false"):  # a pigz that fails
            self.assertEqual(mi.compress(raw), gzip.compress(raw, mtime=0))

    def test_accepts_gzip_kernel_and_hashes_the_file(self) -> None:
        packed = gzip.compress(kernel(extra=b"<dict>" + mi.ROOT_MATCH_SYSTEM + b"</dict>"))
        self.path.write_bytes(packed)
        info = mi.check_kernel(self.path)
        self.assertEqual(info["boot_args"], "debug=0x14a serial=3 -v keepsyms=1 malum_pi5=1 malum_sdhci_rw=1")
        self.assertEqual(info["sha256"], hashlib.sha256(packed).hexdigest())
        self.assertEqual(len(info["warnings"]), 1)


class TestOptions(unittest.TestCase):
    def test_sizes(self) -> None:
        self.assertEqual(mi.parse_size("64g"), 64 << 30)
        # The size for a base image that fits any drive must be the smallest drive the installer takes.
        self.assertEqual(mi.parse_size("28g"), mi.install_drive.MIN_BYTES)
        self.assertLessEqual(mi.MIN_OUT, mi.install_drive.MIN_BYTES)
        self.assertEqual(mi.parse_size("1t"), 1 << 40)
        self.assertEqual(mi.parse_size("4096"), 4096)
        for bad in ("64 GB", "-1g", "g"):
            with self.assertRaises(mi.InstallError):
                mi.parse_size(bad)

    def test_build_command_passes_only_what_was_asked(self) -> None:
        args = mi.build_parser().parse_args(["--out", "x.img", "--account", "cam", "--auto-login",
                                             "--ssh-key", "k.pub", "--hostname", "malum", "--no-ntp"])
        args.cache = Path("/cache")
        work = Path("/cache/work")
        cmd = mi.build_command(args, Path("/out/x.img"), "68719476736", work / "boot", work, work / "private.1")
        self.assertEqual(cmd[:2], ["/usr/bin/sudo", "--"])
        joined = " ".join(cmd)
        for part in ("--out /out/x.img", "--size 68719476736", "--boot-dir /cache/work/boot",
                     "--account /cache/work/private.1/account.plist", "--kcpassword /cache/work/private.1/kcpassword",
                     "--user-ssh-key k.pub", "--hostname malum", "--no-ntp", "--require-group",
                     "--rootfs-dir /cache/images", "--receipt /cache/work/receipt.json"):
            self.assertIn(part, joined)
        for absent in ("--root-ssh-key", "--timezone", "--metal-bundle", "--ip "):
            self.assertNotIn(absent, joined)

    def test_password_file_first_line(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            pw = Path(tmp) / "pw"
            pw.write_text("secret one\nignored\n")
            args = mi.build_parser().parse_args(["--account", "cam", "--password-file", str(pw)])
            self.assertEqual(mi.read_password(args), "secret one")
            pw.write_text("")
            with self.assertRaises(mi.InstallError) as caught:
                mi.read_password(args)
            self.assertEqual(caught.exception.code, 2)
            self.assertNotIn("secret", str(caught.exception))

    def test_option_conflicts_stop_before_anything_runs(self) -> None:
        p = mi.build_parser()
        with mock.patch.object(mi, "check_host", side_effect=AssertionError("ran too far")):
            for argv, msg in ((["--out", "a", "--disk", "disk4"], "pick one target"),
                              (["--out", "a", "--auto-login"], "need --account"),
                              (["--out", "a", "--account", "Root"], "invalid account name")):
                with self.assertRaisesRegex((mi.InstallError, ValueError), msg):
                    mi.run(p.parse_args(argv))

    def test_refuses_non_mac_hosts(self) -> None:
        with mock.patch("platform.system", return_value="Linux"), self.assertRaisesRegex(mi.InstallError, "needs a Mac"):
            mi.check_host()

    def test_both_kinds_of_mac_can_build(self) -> None:
        for machine in ("arm64", "x86_64"):
            with mock.patch("platform.system", return_value="Darwin"), \
                    mock.patch("platform.machine", return_value=machine), \
                    mock.patch("platform.mac_ver", return_value=("26.6.2", ("", "", ""), machine)), \
                    mock.patch.object(mi, "HOST_TOOLS", ()), mock.patch.object(mi.os, "geteuid", return_value=501), \
                    mock.patch.object(mi.subprocess, "run", return_value=mock.Mock(returncode=0)):
                self.assertEqual(mi.check_host(), "26.6.2")

    def test_password_from_stdin(self) -> None:
        args = mi.build_parser().parse_args(["--account", "cam", "--password-file", "-"])
        with mock.patch("sys.stdin", io.StringIO("from stdin\nrest\n")):
            self.assertEqual(mi.read_password(args), "from stdin")

    def test_non_interactive_build_command_uses_sudo_n(self) -> None:
        args = mi.build_parser().parse_args(["--out", "x.img"])
        args.cache, args.interactive = Path("/cache"), False
        cmd = mi.build_command(args, Path("/x.img"), "1", Path("/b"), Path("/w"), None)
        self.assertEqual(cmd[:3], ["/usr/bin/sudo", "-n", "--"])


class TestRemovableVolumeQuestion(unittest.TestCase):
    def test_note_then_drives_then_stop_before_any_password(self) -> None:
        order = []
        args = mi.build_parser().parse_args(["--disk", "disk4", "--account", "cam"])
        args.build_kernel, args.interactive = True, True
        args.kernel, args.armstub = Path("kernel.img"), Path("armstub.bin")
        rep = mock.Mock(before_question=lambda note: order.append(note))
        drive = mock.Mock(bus="USB", size=32 * 10**9)
        drive.name = "disk4"
        refused = mock.Mock(side_effect=lambda name: order.append("open " + name) or "Operation not permitted")
        with mock.patch.object(mi, "check_host", return_value="26.6.2"), \
                mock.patch.object(mi.install_drive, "host", return_value="darwin"), \
                mock.patch.object(mi.install_drive, "drives", side_effect=lambda p: order.append("diskutil") or ([drive], [])), \
                mock.patch.object(mi.install_drive, "refusal", refused), \
                mock.patch.object(mi.build_kernel, "identity", return_value={}), \
                mock.patch.object(mi.os, "geteuid", return_value=501), \
                mock.patch.object(mi, "ask_account") as account, mock.patch.object(mi, "require_sudo") as sudo, \
                self.assertRaises(mi.InstallError) as caught:
            mi.prepare(args, rep, "build")
        self.assertIn("click Allow", order[0])
        self.assertEqual(order[1:], ["diskutil", "open disk4"])
        self.assertTrue(str(caught.exception).startswith(mi.install_drive.NOT_LET))
        self.assertEqual(caught.exception.code, mi.events.PREFLIGHT)
        account.assert_not_called()
        sudo.assert_not_called()


class TestAccountQuestion(unittest.TestCase):
    def ask(self, argv, answers=(), interactive=True):
        """The account after ask_account(), and what it said."""
        args = mi.build_parser().parse_args(argv)
        args.interactive = interactive
        out = io.StringIO()
        with mock.patch("builtins.input", side_effect=list(answers)) as question:
            mi.ask_account(args, mi.events.Reporter(False, out, out))
        self.assertEqual(question.call_count, len(answers))
        return args.account, out.getvalue()

    def test_a_person_is_asked(self) -> None:
        self.assertEqual(self.ask(["--plain"], ["cam"])[0], "cam")
        self.assertEqual(self.ask(["--disk", "disk4"], [""])[0], "malum")
        account, said = self.ask(["--plain"], ["Cam P", "root", "cam"])
        self.assertEqual((account, said.count("doesn't work")), ("cam", 2))

    def test_nobody_is_asked_twice(self) -> None:
        self.assertEqual(self.ask(["--account", "cam"]), ("cam", ""))
        self.assertEqual(self.ask(["--root-ssh-key", "key.pub"]), (None, ""))

    def test_scripts_get_a_warning(self) -> None:
        for argv, interactive in ((["--dry-run"], True), (["--yes"], True), (["--non-interactive"], False)):
            account, said = self.ask(argv, interactive=interactive)
            self.assertIsNone(account)
            self.assertIn("nobody will be able to sign in", said)

    def test_it_comes_before_the_image_is_chosen(self) -> None:
        """An image with another account isn't the same image."""
        source = Path(mi.__file__).read_text(encoding="utf-8")
        body = source[source.index("def prepare("):]
        self.assertLess(body.index("ask_account(args, rep)"), body.index("p.inputs = inputs_for("))


class TestLeftPrivateFolders(unittest.TestCase):
    """What a killed run or a power cut left of the account goes when the next run starts, and nothing else."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.cache, self.work = self.dir / "cache", self.dir / "cache/work"
        self.work.mkdir(parents=True)
        self.rep = mock.Mock()

    def folder(self, path: Path) -> Path:
        path.mkdir()
        for name in ("account.plist", "kcpassword"):
            (path / name).write_text("made up")
        return path

    def starts(self) -> None:
        """A run without an account, up to the first thing it needs from Apple."""
        args = SimpleNamespace(cache=self.cache, account=None, ipsw="x.ipsw", rebuild=False)
        plan = SimpleNamespace(reuse=None, image=self.dir / "x.img", drive=None)
        with mock.patch.object(mi.media, "check_ipsw", side_effect=mi.media.MediaError("far enough")), \
                self.assertRaisesRegex(mi.media.MediaError, "far enough"):
            mi.build_flow(args, self.rep, plan)

    def told(self) -> str:
        return " ".join(call.args[1] for call in self.rep.warning.call_args_list)

    def test_they_go_and_everything_else_stays(self) -> None:
        old = [self.folder(self.work / name) for name in ("private.jt__z2kq", "private.0a1b2c3d")]
        (self.work / "private.half_one").mkdir()  # killed before the second file, or the first
        others = [self.folder(self.work / name) for name in ("private", "private.short", "private.longer_name",
                                                             "private.UPPERCAS", "kernel")]
        others += [self.folder(self.cache / "private.abcdefgh"), self.work / "x.resume", self.work / "private.a_file__"]
        for file in others[-2:]:
            file.write_text("{}")
        self.starts()
        for path in (*old, self.work / "private.half_one"):
            self.assertFalse(path.exists(), path)
        for path in others:
            self.assertTrue(path.exists(), path)
        self.assertEqual((others[0] / "kcpassword").read_text(), "made up")
        self.assertEqual(self.told(), "")

    def test_also_when_it_writes_straight_to_the_target(self) -> None:
        old = self.folder(self.work / "private.jt__z2kq")
        args = SimpleNamespace(cache=self.cache, account=None, rebuild=False)
        plan = SimpleNamespace(reuse=None, image=self.dir / "x.img", drive=None)
        with mock.patch.object(mi.install_linux, "fetch_parts", side_effect=mi.media.MediaError("far enough")), \
                self.assertRaisesRegex(mi.media.MediaError, "far enough"):
            mi.direct_flow(args, self.rep, plan)
        self.assertFalse(old.exists())

    def test_the_folder_of_a_run_that_is_still_going_stays(self) -> None:
        running = self.folder(self.work / "private.abcdefgh")
        with mi.media.Lock(self.cache):
            args = SimpleNamespace(cache=self.cache, account=None, ipsw="x.ipsw", rebuild=False)
            plan = SimpleNamespace(reuse=None, image=self.dir / "x.img", drive=None)
            with self.assertRaisesRegex(mi.media.MediaError, "another malum-install"):
                mi.build_flow(args, self.rep, plan)
            self.assertEqual(len(list(running.iterdir())), 2)
        self.starts()
        self.assertFalse(running.exists())

    def test_links_are_not_followed(self) -> None:
        target = self.folder(self.dir / "elsewhere")
        (self.work / "private.abcdefgh").symlink_to(target)
        left = self.work / "private.bcdefghi"
        left.mkdir()
        (left / "account.plist").symlink_to(target / "account.plist")
        self.starts()
        self.assertTrue((self.work / "private.abcdefgh").is_symlink())
        self.assertFalse(left.exists())
        self.assertEqual(sorted(p.name for p in target.iterdir()), ["account.plist", "kcpassword"])
        self.assertEqual(self.told(), "")

    def test_what_cant_be_removed_is_named_and_the_run_goes_on(self) -> None:
        with_more, mounted = (self.folder(self.work / name) for name in ("private.abcdefgh", "private.bcdefghi"))
        (with_more / "not ours").write_text("keep")
        last = self.folder(self.work / "private.zzzzzzzz")
        real = Path.rmdir

        def rmdir(path: Path) -> None:  # what the system says to a mount point, whatever is in there
            if path == mounted:
                raise OSError(errno.EBUSY, "Resource busy")
            real(path)

        with mock.patch.object(Path, "rmdir", rmdir):
            self.starts()
        self.assertEqual([p.name for p in with_more.iterdir()], ["not ours"])
        self.assertEqual(len(list(mounted.iterdir())), 2)
        for path in (with_more, mounted):
            self.assertIn(str(path), self.told())
        self.assertFalse(last.exists())
        self.assertNotIn("made up", self.told())

    @unittest.skipIf(os.geteuid() == 0, "root can delete everything")
    def test_files_without_permission(self) -> None:
        locked = self.folder(self.work / "private.abcdefgh")
        locked.chmod(0o500)
        self.addCleanup(lambda: locked.chmod(0o700))
        self.starts()
        self.assertEqual(len(list(locked.iterdir())), 2)
        self.assertIn(f"Couldn't remove {locked}", self.told())


if __name__ == "__main__":
    unittest.main()
