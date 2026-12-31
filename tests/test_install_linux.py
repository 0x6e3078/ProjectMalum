#!/usr/bin/env python3
"""malum-install on Linux without a base image: the whole run with small images made here, and what guards a drive."""
from __future__ import annotations

import io
import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import installer_fixtures as fx  # noqa: E402
import test_install_cli as cli  # noqa: E402
import test_linux_build as small  # noqa: E402
import gpt  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive as drv  # noqa: E402
import install_events as events  # noqa: E402
import install_linux  # noqa: E402
import install_media as media  # noqa: E402
import linux_build as lb  # noqa: E402
import malum_install as mi  # noqa: E402

PASSWORD = "correct horse battery"


class TestDirect(cli.Contract):
    """main() up to linux_build.py, which runs in this process; only the kernel build and the downloads are made up."""

    @classmethod
    def setUpClass(cls) -> None:
        small.make_images(cls)

    def setUp(self) -> None:
        super().setUp()
        small.fake_apple(self)
        (self.dir / "pw").write_text(PASSWORD + "\n")
        bundle = self.dir / "Test.bundle/Contents"
        bundle.mkdir(parents=True)
        (bundle / "Info.plist").write_bytes(b"info")
        self.calls, self.ends = [], []

        def relay(cmd, rep, step, stopped=None) -> int:
            spec = json.loads(Path(cmd[cmd.index("--result") - 1]).read_text())
            self.calls.append((cmd, spec))
            if self.ends:
                return self.ends.pop(0)
            result = lb.run(spec) if "out" in spec else {**spec["receipt"], "layout": {"root_partuuid": "X"}}
            Path(cmd[cmd.index("--result") + 1]).write_text(json.dumps(result))
            return 0

        def kernel(args, rep, p, ipsw, out) -> None:
            self.assertEqual(os.environ["MALUM_TOOLS"], "clang")
            p.kernel = {"sha256": "k" * 64, "boot_args": args.boot_args}

        def stage(boot, args) -> list:
            boot.mkdir(parents=True, exist_ok=True)
            for name, data in fx.BOOT_FILES.items():
                (boot / name).write_bytes(data)
            return sorted(fx.BOOT_FILES)

        for p in (mock.patch.dict(os.environ), mock.patch.object(mi, "relay", relay),
                  mock.patch.object(mi, "make_kernel", kernel), mock.patch.object(mi, "stage_boot", stage),
                  mock.patch.object(mi, "stage_radio", lambda kernel, args: "pinned"),
                  mock.patch.object(media, "fetch_plugin", lambda folder: self.dir / "Test.bundle"),
                  mock.patch.object(install_linux.platform, "system", lambda: "Linux"),
                  mock.patch.object(install_linux, "missing_tools", lambda drive=True: []),
                  mock.patch.object(install_linux, "probe_clang", lambda compiler="clang": None),
                  mock.patch.object(install_linux, "SPACE_IMAGE", 1), mock.patch.object(install_linux, "SPACE_CACHE", 1)):
            p.start()
            self.addCleanup(p.stop)

    def direct(self, *extra: str) -> tuple:
        code, ev, err = cli.run_cli(["--cache", str(self.cache), "--ipsw", str(self.dir / "ipsw"), "--account", "cam",
                                     "--password-file", str(self.dir / "pw"), "--json", *extra])
        return code, self.check_stream(ev, code), ev, err

    def nothing_secret_is_left(self) -> None:
        self.assertEqual(list((self.cache / "work").glob("private.*")), [])
        for path in self.cache.rglob("*"):
            if path.is_file():
                self.assertNotIn(PASSWORD.encode(), path.read_bytes(), path)

    def test_an_image_file(self) -> None:
        out = self.dir / "macos.img"
        argv = ["--out", str(out), "--size", "4700m"]
        code, result, ev, err = self.direct(*argv)
        self.assertEqual(code, 0, err)
        with out.open("rb") as file:
            self.assertEqual(result["data"]["root_partuuid"], gpt.partitions(file)[1]["guid"])
        steps = [e["step"] for e in ev if e["status"] == "start"]
        self.assertEqual(steps, ["parts", "metal", "boot", "macos", "volumes", "hash"])
        manifest = compose.load_manifest(compose.manifest_path(out))
        self.assertEqual(manifest["receipt"]["mode"], "direct")
        self.assertRegex(manifest["image"]["sha256"], "^sha256:[0-9a-f]{64}$")
        self.assertEqual(self.calls[0][0][0], sys.executable)  # an image file needs no sudo
        self.assertFalse(out.with_name(out.name + ".malum-partial").exists())
        self.assertEqual(list((self.cache / "work").glob("*.resume")), [])
        self.nothing_secret_is_left()
        code, result, _, _ = self.direct(*argv)
        self.assertEqual(code, 0, result)
        self.assertEqual((code, result["data"]["reused"], len(self.calls)), (0, True, 1))
        code, _, _, _ = self.direct(*argv, "--hostname", "other")  # not the same image, so it isn't replaced
        self.assertEqual(code, events.REFUSED)

    def test_a_run_that_ended_early_goes_on(self) -> None:
        out = self.dir / "macos.img"
        for code in (events.INTERRUPTED, events.MEDIA, events.WRITE):
            self.ends = [code]
            got, _, _, _ = self.direct("--out", str(out), "--size", "4700m")
            self.assertEqual(got, code)
            self.assertFalse(out.exists())
            self.nothing_secret_is_left()
        self.ends = [77]  # nothing that linux_build.py says by itself
        got, result, _, _ = self.direct("--out", str(out), "--size", "4700m")
        self.assertEqual(got, events.WRITE)
        self.assertIn("goes on where it stopped", result["message"])
        self.assertEqual(self.direct("--out", str(out), "--size", "4700m")[0], 0)
        targets = {(spec["out"], spec["resume"]) for _, spec in self.calls}
        self.assertEqual(len(targets), 1)  # each run went on with the same file and the same note

    def test_a_drive(self) -> None:
        with mock.patch.object(mi, "write_drive", side_effect=AssertionError("no image is written here")):
            code, result, ev, err = self.direct("--disk", "sdb", "--confirm-erase", "sdb")
        self.assertEqual(code, 0, err)
        (cmd, spec), = self.calls
        self.assertEqual(cmd[:3], mi.sudo_prefix(mock.Mock(interactive=False)))
        drive = next(d for d in drv.drives([])[0] if d.name == "sdb")
        self.assertEqual(spec["drive"], {"name": "sdb", "size": drive.size, "fingerprint": drive.fingerprint})
        self.assertNotIn("out", spec)
        self.assertIn(str(self.cache.resolve()), spec["protect"])  # a Mac's temporary folder is behind a link
        self.assertIn(str(self.dir / "ipsw"), spec["protect"])
        self.assertEqual(result["data"]["target"], "sdb")
        self.assertFalse(list((self.cache / "work").glob("*.img")))
        self.nothing_secret_is_left()

    def test_a_drive_is_confirmed_before_anything_happens(self) -> None:
        for extra, want in (((), events.USAGE), (("--yes",), events.USAGE),
                            (("--confirm-erase", "sdc"), events.REFUSED)):
            code, _, _, _ = self.direct("--disk", "sdb", *extra)
            self.assertEqual((code, self.calls, self.cache.exists()), (want, [], False))

    def test_the_plan(self) -> None:
        code, result, _, err = self.direct("--disk", "sdb", "--dry-run")
        self.assertEqual(code, 0, err)
        self.assertEqual([p["step"] for p in result["data"]["plan"]],
                         ["parts", "kernel", "metal", "boot", "account", "macos", "volumes", "receipt"])
        self.assertIn("erase ", result["data"]["plan"][5]["message"])
        self.assertEqual((result["data"]["touches"], self.calls, self.cache.exists()), (["sdb"], [], False))

    def test_missing_tools_are_named_first(self) -> None:
        with mock.patch.object(install_linux, "missing_tools", lambda drive=True: ["clang", "lzfse"]), \
                mock.patch.object(install_linux.shutil, "which", lambda name: "/usr/bin/" + name):
            code, result, _, _ = self.direct("--disk", "sdb", "--confirm-erase", "sdb")
        self.assertEqual((code, self.calls), (events.PREFLIGHT, []))
        self.assertEqual(result["hint"], "sudo apt install clang liblzfse1")


class TestTools(unittest.TestCase):
    def missing(self, *absent: str, lzfse=True, crypto=True, drive=True) -> list:
        with mock.patch.object(install_linux.shutil, "which", lambda name: None if name in absent else name), \
                mock.patch.object(install_linux.lzfse_decoder, "LzfseDecoder",
                                  side_effect=None if lzfse else RuntimeError("not found")), \
                mock.patch.object(install_linux.aea, "available", lambda: crypto):
            return install_linux.missing_tools(drive)

    def test_missing_tools(self) -> None:
        self.assertEqual(self.missing(), [])
        self.assertEqual(self.missing("clang++"), ["clang"])
        self.assertEqual(self.missing("clang", "clang++", "openssl", "lsblk", lzfse=False),
                         ["clang", "lzfse", "openssl", "lsblk"])
        self.assertEqual(self.missing(crypto=False), ["openssl"])
        self.assertEqual(self.missing("lsblk", drive=False), [])

    def test_without_apt(self) -> None:
        with mock.patch.object(install_linux.shutil, "which", lambda name: None):
            self.assertIn("your package manager", install_linux.install_hint(["clang"]))

    def test_not_as_root(self) -> None:
        with mock.patch.object(install_linux.platform, "system", lambda: "Linux"), \
                mock.patch.object(install_linux.os, "geteuid", lambda: 0), self.assertRaises(events.InstallError):
            install_linux.check_host()

    @unittest.skipIf(os.name == "nt", "POSIX shell fake clang")
    def test_the_probe_uses_the_flags_of_the_build(self) -> None:
        commands = []

        def run(command, **_):
            commands.append(command)
            if "-o" in command:
                Path(command[-1]).write_bytes(b"")
            return subprocess.CompletedProcess(command, 0, "", "")

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(subprocess, "run", run):
            self.assertIsNone(install_linux.probe_clang())
            source = install_linux.malum_paths.find("fcma_fp.S")
            install_linux.clang_tools.compile_objects(Path(tmp), [source], install_linux.inject_el1_shim.SHIM_CFLAGS)
        probe, build = (command[:command.index("-o")] for command in commands)
        self.assertEqual(probe, build)

    def test_doctor_fails_when_clang_probe_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_bin = Path(tmp) / "bin"
            fake_bin.mkdir()
            clang = fake_bin / "clang"
            clang.write_text(
                "#!/bin/sh\n"
                'if [ "$1" = "--version" ]; then\n'
                '  echo "Debian clang version 14.0.6"\n'
                "  exit 0\n"
                "fi\n"
                'echo "fcma_fp.S:58:5: error: instruction requires: fullfp16 neon" >&2\n'
                "exit 1\n"
            )
            clang.chmod(0o755)
            cache = Path(tmp) / "cache"
            env_path = f"{fake_bin}{os.pathsep}{os.environ.get('PATH', '')}"
            with mock.patch.dict(os.environ, {"PATH": env_path}), \
                    mock.patch.object(install_linux, "missing_tools", lambda drive=True: []), \
                    mock.patch.object(install_linux.platform, "system", lambda: "Linux"), \
                    mock.patch.object(install_linux.os, "geteuid", lambda: 1000, create=True), \
                    mock.patch.object(drv, "host", lambda: "linux"), \
                    mock.patch.object(drv, "drives", lambda protect: ([], [])):
                status, msg = install_linux.tools_check()
                self.assertEqual(status, "fail")
                self.assertIn("Debian clang version 14.0.6", msg)
                self.assertIn("fcma_fp.S", msg)
                self.assertIn("instruction requires: fullfp16 neon", msg)
                with self.assertRaises(events.InstallError) as caught:
                    install_linux.check_host()
                self.assertEqual(caught.exception.code, events.PREFLIGHT)
                code, ev, _ = cli.run_cli(["doctor", "--json", "--offline", "--cache", str(cache)])
                self.assertEqual(code, events.PREFLIGHT)
                checks = {c["name"]: c for c in ev[-1]["data"]["checks"]}
                self.assertEqual(checks["tools"]["status"], "fail")
                self.assertIn("fcma_fp.S", checks["tools"]["message"])


class TestRelay(unittest.TestCase):
    HELPER = textwrap.dedent("""\
        import json
        def tell(**event):
            print(json.dumps(dict(v=1, t=0, pct=None, **event)), flush=True)
        tell(step="macos", status="start", message="Getting macOS")
        tell(step="result", status="failed", message="no space", exit_code=6)
        raise SystemExit(6)
        """)

    def test_events_become_ours_and_the_result_doesnt(self) -> None:
        out = io.StringIO()
        rep = events.Reporter(True, out=out, err=io.StringIO())
        self.assertEqual(mi.relay([sys.executable, "-c", self.HELPER], rep, "macos"), 6)
        got = [json.loads(line) for line in out.getvalue().splitlines()]
        self.assertEqual([(e["step"], e["status"], e["message"]) for e in got],
                         [("macos", "start", "Getting macOS"), ("macos", "failed", "no space")])

    def test_ctrl_c_waits_for_the_helper(self) -> None:
        for json_ in (True, False):
            waits = []

            class Proc:
                stdout = None

                def wait(self):
                    raise KeyboardInterrupt

                def communicate(self, timeout, waits=waits):
                    waits.append(timeout)
                    raise subprocess.TimeoutExpired("helper", timeout)

            with mock.patch.object(mi.subprocess, "Popen", lambda *a, **k: Proc()), self.assertRaises(KeyboardInterrupt):
                mi.relay(["x"], mock.Mock(json=json_, pretty=False), "macos")
            self.assertEqual(waits, [30])


class TestOpened(unittest.TestCase):
    """The drive is looked at again as root, right before and after it is opened; then root is given up."""

    def setUp(self) -> None:
        self.did = []
        noted = lambda name: lambda *a: self.did.append(name)  # noqa: E731
        drive = drv.Drive("sdb", 1, "m", "USB", (), "f")

        def find(*a):
            self.did.append("find")
            return drive

        def open_(path, flags):
            self.did.append(("open", path, bool(flags & os.O_EXCL)))
            return os.dup(0)

        for p in (mock.patch.dict(os.environ, {"SUDO_UID": "1000", "SUDO_GID": "1001"}),
                  mock.patch.object(drv, "host", lambda: "linux"), mock.patch.object(drv, "find", find),
                  mock.patch.object(drv, "_check_node", noted("node")), mock.patch.object(drv, "release", noted("release")),
                  mock.patch.object(drv, "drop_privileges", lambda uid, gid: self.did.append(("drop", uid, gid))),
                  mock.patch.object(drv.os, "geteuid", lambda: 0), mock.patch.object(drv.os, "open", open_)):
            p.start()
            self.addCleanup(p.stop)

    def test_order(self) -> None:
        with drv.opened("sdb", 1, "f", []) as fd:
            os.fstat(fd)
            self.assertEqual(self.did, ["find", "node", "release", ("open", "/dev/sdb", True), "find",
                                        ("drop", 1000, 1001)])
        with self.assertRaises(OSError):
            os.fstat(fd)

    def test_only_through_sudo_from_an_account(self) -> None:
        for env in ({"SUDO_UID": "0"}, {"SUDO_UID": ""}):
            with mock.patch.dict(os.environ, env), self.assertRaises(drv.DriveError), drv.opened("sdb", 1, "f", []):
                self.fail("opened")
        with mock.patch.object(drv.os, "geteuid", lambda: 1000), self.assertRaises(drv.DriveError), \
                drv.opened("sdb", 1, "f", []):
            self.fail("opened")
        self.assertEqual(self.did, [])

    def test_another_drive_in_its_place_is_closed_untouched(self) -> None:
        finds = iter((drv.Drive("sdb", 1, "m", "USB", (), "f"), drv.DriveError("a different disk", events.REFUSED)))

        def find(*_):
            found = next(finds)
            if isinstance(found, Exception):
                raise found
            return found

        with mock.patch.object(drv, "find", find), self.assertRaisesRegex(drv.DriveError, "different"), \
                drv.opened("sdb", 1, "f", []):
            self.fail("opened")
        self.assertNotIn(("drop", 1000, 1001), self.did)


class TestRelease(unittest.TestCase):
    def test_only_what_the_desktop_mounted(self) -> None:
        dev = fx.lsblk_dev("sdc", children=[fx.part("sdc1", ["/media/cam/A B"]), fx.part("sdc2", ["/run/media/cam/C"]),
                                            fx.part("sdc3", ["/srv/x"])])
        ran = []

        def run(cmd, **_):
            ran.append(cmd)
            return mock.Mock(returncode=0)

        with mock.patch.object(drv, "lsblk_device", lambda name: dev), mock.patch.object(drv.subprocess, "run", run):
            drv.release("sdc")
        self.assertEqual(ran, [["umount", "/media/cam/A B"], ["umount", "/run/media/cam/C"]])

    def test_in_use(self) -> None:
        dev = fx.lsblk_dev("sdc", children=[fx.part("sdc1", ["/media/cam/A"])])
        busy = mock.Mock(returncode=32, stderr="target is busy.\n")
        with mock.patch.object(drv, "lsblk_device", lambda name: dev), \
                mock.patch.object(drv.subprocess, "run", return_value=busy), \
                self.assertRaisesRegex(drv.DriveError, "Close what uses it") as caught:
            drv.release("sdc")
        self.assertEqual(caught.exception.code, events.REFUSED)


if __name__ == "__main__":
    unittest.main()
