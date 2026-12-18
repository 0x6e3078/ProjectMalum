#!/usr/bin/env python3
"""Tests for malum-xlate/malum_install.py checks that run without a Mac."""
from __future__ import annotations

import gzip
import hashlib
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "malum-xlate"))

import malum_install as mi  # noqa: E402


def kernel(args: bytes = b"debug=0x14e serial=3 -v keepsyms=1 ravyn_pi5=1", extra: bytes = b"") -> bytes:
    data = bytearray(0x10000)
    data[0x38:0x3C] = b"ARM\x64"
    data[0x4000:0x4000 + len(args) + 1] = args + b"\0"
    data[0x6000:0x6000 + len(extra)] = extra
    return bytes(data)


class TestKernelCheck(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.path = Path(self.tmp.name) / "kernel_2712_macos27.img"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def test_reads_boot_args_and_hash(self) -> None:
        self.path.write_bytes(kernel())
        info = mi.check_kernel(self.path)
        self.assertEqual(info["boot_args"], "debug=0x14e serial=3 -v keepsyms=1 ravyn_pi5=1")
        self.assertEqual(info["warnings"], [])
        self.assertEqual(len(info["sha256"]), 64)

    def test_refuses_single_user_and_non_kernels(self) -> None:
        self.path.write_bytes(kernel(b"debug=0x14e serial=3 ravyn_pi5=1 -s"))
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

    def test_accepts_gzip_kernel_and_hashes_the_file(self) -> None:
        packed = gzip.compress(kernel(extra=b"<dict>" + mi.ROOT_MATCH_SYSTEM + b"</dict>"))
        self.path.write_bytes(packed)
        info = mi.check_kernel(self.path)
        self.assertEqual(info["boot_args"], "debug=0x14e serial=3 -v keepsyms=1 ravyn_pi5=1")
        self.assertEqual(info["sha256"], hashlib.sha256(packed).hexdigest())
        self.assertEqual(len(info["warnings"]), 1)


class TestOptions(unittest.TestCase):
    def test_sizes(self) -> None:
        self.assertEqual(mi.parse_size("64g"), 64 << 30)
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
        with mock.patch("platform.system", return_value="Linux"), self.assertRaisesRegex(mi.InstallError, "Apple"):
            mi.check_host()

    def test_password_from_stdin(self) -> None:
        args = mi.build_parser().parse_args(["--account", "cam", "--password-file", "-"])
        with mock.patch("sys.stdin", io.StringIO("from stdin\nrest\n")):
            self.assertEqual(mi.read_password(args), "from stdin")

    def test_non_interactive_build_command_uses_sudo_n(self) -> None:
        args = mi.build_parser().parse_args(["--out", "x.img"])
        args.cache, args.interactive = Path("/cache"), False
        cmd = mi.build_command(args, Path("/x.img"), "1", Path("/b"), Path("/w"), None)
        self.assertEqual(cmd[:3], ["/usr/bin/sudo", "-n", "--"])


if __name__ == "__main__":
    unittest.main()
