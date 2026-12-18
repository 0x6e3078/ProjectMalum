#!/usr/bin/env python3
"""The malum-install contract: flags, --json events, exit codes, drive safety, resume and clean.

Runs the real main() in-process on a small synthetic base image, with a fake lsblk and the
32 GB minimum lowered so the images stay a few MiB. No real disk is listed or opened.
"""
from __future__ import annotations

import contextlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import installer_fixtures as fx  # noqa: E402
import fat32  # noqa: E402
import gpt  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive as drv  # noqa: E402
import install_events as events  # noqa: E402
import malum_install as mi  # noqa: E402

MIB = 1 << 20
EVENT_KEYS = {"v", "t", "step", "status", "pct", "message"}


def run_cli(argv: list) -> tuple:
    """(exit code, stdout events or text, stderr)."""
    out, err = io.StringIO(), io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err), \
            mock.patch("sys.stdin", io.StringIO("")):
        code = mi.main(argv)
    if "--json" not in argv:
        return code, out.getvalue(), err.getvalue()
    lines = [json.loads(line) for line in out.getvalue().splitlines()]
    return code, lines, err.getvalue()


class Contract(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)
        self.base = self.dir / "base.img"
        self.info = fx.make_base(self.base)
        events.set_reporter(events.Reporter(True, out=io.StringIO(), err=io.StringIO()))
        compose.write_manifest(self.base, {"system_data_grouped": True, "created": "2026-12-17T00:00:00Z",
                                           "malum_commit": "f" * 40}, {"mode": "build"})
        self.cache = self.dir / "cache"
        self.tree = fx.mixed_tree()
        self.tree["blockdevices"][3]["size"] = 128 * MIB  # sdb, big enough for the 64 MiB base
        patches = [mock.patch.object(drv, "host", return_value="linux"),
                   mock.patch.object(drv, "lsblk", lambda: self.tree),
                   mock.patch.object(drv, "disks_behind", lambda path: set()),
                   mock.patch.object(drv, "sysfs", fx.fake_sysfs()),
                   mock.patch.object(drv, "MIN_BYTES", 32 * MIB),
                   mock.patch.object(mi, "check_sudo", lambda args: None),
                   mock.patch.object(mi.os, "geteuid", lambda: 1000)]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)
        os.environ.pop(drv.TEST_IMAGES_ENV, None)

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def base_args(self, *extra: str) -> list:
        return ["--base-image", str(self.base), "--boot-from-base", "--cache", str(self.cache), "--json", *extra]

    def check_stream(self, events_: list, code: int) -> dict:
        """Every line follows the schema; exactly one result, last, carrying the exit code."""
        self.assertTrue(events_)
        for e in events_:
            self.assertTrue(EVENT_KEYS <= set(e), e)
            self.assertEqual(e["v"], events.SCHEMA)
            self.assertIn(e["status"], events.STATUSES)
            self.assertTrue(e["pct"] is None or 0 <= e["pct"] <= 100)
            self.assertIsInstance(e["message"], str)
        results = [e for e in events_ if e["step"] == "result"]
        self.assertEqual(len(results), 1)
        self.assertIs(results[0], events_[-1])
        self.assertEqual(results[0]["exit_code"], code)
        self.assertEqual(results[0]["kind"], events.KINDS[code])
        self.assertEqual(results[0]["status"], "ok" if code == 0 else "failed")
        return results[0]


class TestUsage(Contract):
    def test_usage_errors_exit_2_and_name_the_flag(self) -> None:
        cases = [
            (["--bogus", "--json"], "unrecognized"),
            (["--out", "a.img", "--json"], "--base-image"),
            (["--out", "a", "--disk", "sdb", "--json"], "pick one target"),
            (self.base_args("--out", "x.img", "--account", "cam"), "--account"),
            (self.base_args("--out", "x.img", "--size", "10m"), "--size must be at least"),
            (self.base_args("--size", "96m"), "--out FILE or --disk DISK"),
            (["--keep-guids", "--out", "x", "--json"], "go with --base-image"),
        ]
        for argv, needle in cases:
            with self.subTest(argv=argv):
                code, ev, _ = run_cli(argv)
                self.assertEqual(code, events.USAGE)
                result = self.check_stream(ev, code)
                self.assertIn(needle, result["message"] + (result.get("hint") or ""))

    def test_help_lists_the_exit_codes(self) -> None:
        text = mi.build_parser().format_help()
        for line in ("0    done", "2    usage", "3    preflight", "4    download", "5    building",
                     "6    writing", "10   refused", "--json", "--confirm-erase", "--non-interactive"):
            self.assertIn(line, text)

    def test_human_mode_keeps_stdout_free_of_json(self) -> None:
        code, out, err = run_cli(["--out", "a", "--disk", "sdb"])
        self.assertEqual(code, 2)
        self.assertNotIn("{", out)
        self.assertIn("malum-install: pick one target", err)

    def test_interrupt_and_unexpected_errors_still_end_with_a_result(self) -> None:
        with mock.patch.object(mi, "install", side_effect=KeyboardInterrupt):
            code, ev, _ = run_cli(self.base_args("--out", str(self.dir / "o.img")))
        self.assertEqual(code, 130)
        self.check_stream(ev, 130)
        with mock.patch.object(mi, "install", side_effect=ZeroDivisionError("boom")):
            code, ev, err = run_cli(self.base_args("--out", str(self.dir / "o.img")))
        self.assertEqual(code, 1)
        self.assertIn("ZeroDivisionError", self.check_stream(ev, 1)["message"])
        self.assertIn("Traceback", err)


class TestComposeRuns(Contract):
    def test_out_file_then_resume_then_refuse_a_different_one(self) -> None:
        out = self.dir / "drive.img"
        code, ev, err = run_cli(self.base_args("--out", str(out), "--size", "96m"))
        result = self.check_stream(ev, code)
        self.assertEqual(code, 0, err)
        steps = {(e["step"], e["status"]) for e in ev}
        for want in (("base", "done"), ("boot", "done"), ("compose", "done"), ("hash", "done")):
            self.assertIn(want, steps)
        self.assertTrue(any(e["status"] == "progress" for e in ev))
        with out.open("rb") as f:
            parts = gpt.partitions(f)
            boot = fat32.read_files(f, parts[0]["first_lba"] * 512)
        self.assertEqual(result["data"]["root_partuuid"], parts[1]["guid"])
        self.assertEqual(boot["kernel_2712.img"], fx.BOOT_FILES["kernel_2712.img"])
        self.assertTrue(compose.manifest_path(out).is_file())
        self.assertTrue(Path(result["data"]["receipt"]).is_file())
        # Same command again: nothing rebuilt.
        code, ev, _ = run_cli(self.base_args("--out", str(out), "--size", "96m"))
        self.assertEqual(code, 0)
        self.assertTrue(self.check_stream(ev, 0)["data"]["reused"])
        self.assertIn(("compose", "skipped"), {(e["step"], e["status"]) for e in ev})
        # A different size would overwrite it: refused.
        code, ev, _ = run_cli(self.base_args("--out", str(out), "--size", "100m"))
        self.assertEqual(code, events.REFUSED)
        self.assertIn("exists", self.check_stream(ev, code)["message"])
        # --rebuild never deletes a finished file the user named either.
        code, ev, _ = run_cli(self.base_args("--out", str(out), "--size", "96m", "--rebuild"))
        self.assertEqual(code, events.REFUSED)

    def test_stale_partial_is_replaced(self) -> None:
        out = self.dir / "p.img"
        partial = out.with_name(out.name + ".malum-partial")
        partial.write_bytes(b"left over from a crash")
        code, ev, err = run_cli(self.base_args("--out", str(out), "--size", "96m"))
        self.assertEqual(code, 0, err)
        self.assertFalse(partial.exists())
        self.assertTrue(any("unfinished" in e["message"] for e in ev))

    def test_dry_run_changes_nothing(self) -> None:
        out = self.dir / "dry.img"
        code, ev, _ = run_cli(self.base_args("--out", str(out), "--size", "96m", "--dry-run"))
        result = self.check_stream(ev, code)
        self.assertEqual(code, 0)
        self.assertTrue(result["data"]["dry_run"])
        self.assertEqual(result["data"]["touches"], [])
        self.assertEqual([p["step"] for p in result["data"]["plan"]], ["base", "boot", "compose", "receipt"])
        self.assertFalse(out.exists())
        self.assertFalse(self.cache.exists())

    def test_supplied_boot_files_are_staged_with_the_device_trees(self) -> None:
        files = self.dir / "built"
        files.mkdir()
        for name in ("kernel_2712.img", mi.build_armstub.STUB, mi.build_armstub.NOTICES):
            (files / name).write_bytes(b"own " + name.encode())
        dtbs = {"bcm2712-rpi-5-b.dtb": "0" * 64, "bcm2712d0-rpi-5-b.dtb": "1" * 64}
        fetched = []

        def fetch_dtbs(directory: Path) -> list:
            directory.mkdir(parents=True, exist_ok=True)
            for name in dtbs:
                (directory / name).write_bytes(b"dtb " + name.encode())
            fetched.append(directory)
            return sorted(dtbs)

        argv = ["--base-image", str(self.base), "--cache", str(self.cache), "--json", "--size", "96m",
                "--kernel", str(files / "kernel_2712.img"), "--armstub", str(files / mi.build_armstub.STUB)]
        with mock.patch.object(mi, "check_kernel", lambda p: {"path": str(p), "sha256": "k", "boot_args": "",
                                                             "warnings": []}), \
                mock.patch.object(mi, "check_armstub", lambda p: None), \
                mock.patch.object(mi.build_armstub, "verify_boot_files", lambda boot, src: None), \
                mock.patch.object(mi.media, "DTBS", dtbs), \
                mock.patch.object(mi.media, "fetch_dtbs", fetch_dtbs), \
                mock.patch.object(mi.media, "dtbs_cached", lambda d: bool(fetched)):
            out = self.dir / "own.img"
            code, ev, err = run_cli(argv + ["--out", str(out)])
            self.assertEqual(code, 0, err)
            self.check_stream(ev, code)
            self.assertIn(("dtbs", "start"), {(e["step"], e["status"]) for e in ev})
            self.assertIn(("dtbs", "done"), {(e["step"], e["status"]) for e in ev})
            with out.open("rb") as f:
                boot = fat32.read_files(f, gpt.partitions(f)[0]["first_lba"] * 512)
            self.assertEqual(boot["kernel_2712.img"], b"own kernel_2712.img")
            self.assertEqual(boot[mi.build_armstub.STUB], b"own " + mi.build_armstub.STUB.encode())
            self.assertEqual(boot["bcm2712d0-rpi-5-b.dtb"], b"dtb bcm2712d0-rpi-5-b.dtb")
            self.assertIn("config.txt", boot)
            self.assertIn("root=PARTUUID=", boot["cmdline.txt"].decode())
            # A second image: the device trees come from the cache.
            code, ev, err = run_cli(argv + ["--out", str(self.dir / "own2.img")])
            self.assertEqual(code, 0, err)
            self.assertIn(("dtbs", "skipped"), {(e["step"], e["status"]) for e in ev})

    def test_missing_kernel_is_a_preflight_failure(self) -> None:
        argv = ["--base-image", str(self.base), "--cache", str(self.cache), "--json", "--out",
                str(self.dir / "k.img"), "--size", "96m", "--kernel", str(self.dir / "nope.img")]
        code, ev, _ = run_cli(argv)
        self.assertEqual(code, events.PREFLIGHT)
        self.assertEqual(self.check_stream(ev, code)["hint"], "--kernel PATH")

    def test_changed_base_is_a_media_failure(self) -> None:
        with self.base.open("r+b") as f:
            f.seek(self.info["payload_at"])
            f.write(b"bitrot")
        code, ev, _ = run_cli(self.base_args("--out", str(self.dir / "m.img"), "--size", "96m"))
        self.assertEqual(code, events.MEDIA)
        self.assertIn("SHA-256", self.check_stream(ev, code)["message"])
        self.assertFalse((self.dir / "m.img").exists())


class TestDriveSafety(Contract):
    def test_refused_drives_exit_10_with_the_reason(self) -> None:
        for disk, reason in (("sda", "not on a USB or SD bus"), ("sdc", "mounted at"), ("nvme1n1", "internal NVMe"),
                             ("sdz", "not connected"), ("nvme0n1", "mounted at /")):
            with self.subTest(disk=disk):
                code, ev, _ = run_cli(self.base_args("--disk", disk, "--dry-run"))
                self.assertEqual(code, events.REFUSED)
                result = self.check_stream(ev, code)
                self.assertIn(reason, result["message"])
                self.assertEqual(result["hint"], "malum-install list-drives")

    def test_dry_run_reports_the_drive_and_the_missing_confirmation(self) -> None:
        code, ev, _ = run_cli(self.base_args("--disk", "/dev/sdb", "--dry-run"))
        result = self.check_stream(ev, code)
        self.assertEqual(code, 0)
        self.assertEqual(result["data"]["touches"], ["sdb"])
        self.assertEqual(result["data"]["requires"], ["--confirm-erase sdb"])
        self.assertEqual(result["data"]["drive"]["device"], "/dev/sdb")

    def test_no_erase_without_the_matching_confirmation(self) -> None:
        with mock.patch.object(mi, "compose_flow", side_effect=AssertionError("went too far")), \
                mock.patch.object(mi, "write_drive", side_effect=AssertionError("went too far")):
            code, ev, _ = run_cli(self.base_args("--disk", "sdb"))
            self.assertEqual(code, events.USAGE)
            self.assertEqual(self.check_stream(ev, code)["hint"], "--confirm-erase sdb")
            code, ev, _ = run_cli(self.base_args("--disk", "sdb", "--confirm-erase", "mmcblk0"))
            self.assertEqual(code, events.REFUSED)
            code, ev, _ = run_cli(self.base_args("--disk", "sdb", "--confirm", "ERASE sdc"))
            self.assertEqual(code, events.REFUSED)
            code, ev, _ = run_cli(self.base_args("--disk", "sdb", "--yes"))
            self.assertEqual(code, events.USAGE)  # --yes alone never erases

    def test_drive_run_hands_the_checked_drive_to_the_writer(self) -> None:
        seen = {}

        def fake_write(args, rep, drive, image, ipsw):
            seen.update(drive=drive, image=image, size=image.stat().st_size)
            return {"disk": drive.name, "bytes_written": 1, "verified": True}

        with mock.patch.object(mi, "write_drive", fake_write):
            code, ev, err = run_cli(self.base_args("--disk", "sdb", "--confirm-erase", "/dev/sdb"))
        self.assertEqual(code, 0, err)
        self.assertEqual(seen["drive"].name, "sdb")
        self.assertEqual(seen["size"], 128 * MIB)
        self.assertFalse(seen["image"].exists())  # the work image is removed after a write
        self.assertEqual(self.check_stream(ev, 0)["data"]["target"], "sdb")

    def test_list_drives_json(self) -> None:
        code, ev, _ = run_cli(["list-drives", "--json", "--cache", str(self.cache)])
        result = self.check_stream(ev, code)
        self.assertEqual([d["name"] for d in result["data"]["drives"]], ["sdb", "sdd", "mmcblk0"])  # sdd (16 GB) passes the lowered minimum
        reasons = {r["name"]: r["reason"] for r in result["data"]["refused"]}
        self.assertIn("internal NVMe", reasons["nvme1n1"])
        code, ev, _ = run_cli(["--list-drives", "--json", "--cache", str(self.cache)])  # the older flag
        self.assertEqual(code, 0)


class TestDoctorAndClean(Contract):
    def test_doctor_reports_every_check(self) -> None:
        code, ev, _ = run_cli(["doctor", "--json", "--offline", "--cache", str(self.cache),
                               "--kernel", str(self.dir / "missing.img")])
        result = self.check_stream(ev, code)
        checks = {c["name"]: c for c in result["data"]["checks"]}
        can_build = result["data"]["capabilities"]["build"]
        for name in ("host", "python", "tools", "sudo", "space", "network", "cache", "boot", "drives"):
            self.assertIn(name, checks)
        self.assertEqual("base" in checks, not can_build)  # only a machine that can't build needs a base
        self.assertEqual(checks["boot"]["status"], "fail")
        self.assertEqual(checks["network"]["status"], "skip")
        self.assertEqual(code, events.PREFLIGHT)
        self.assertEqual(result["data"]["capabilities"]["build"], mi.platform.system() == "Darwin" and
                         mi.platform.machine() == "arm64")
        self.assertEqual([d["name"] for d in result["data"]["drives"]], ["sdb", "sdd", "mmcblk0"])  # sdd (16 GB) passes the lowered minimum

    def test_doctor_with_a_base_image(self) -> None:
        code, ev, _ = run_cli(["doctor", "--json", "--offline", "--cache", str(self.cache), "--base-image",
                               str(self.base), "--boot-from-base"])
        checks = {c["name"]: c for c in self.check_stream(ev, code)["data"]["checks"]}
        self.assertEqual(checks["base"]["status"], "ok")
        self.assertEqual(checks["boot"]["status"], "skip")

    def test_clean_keeps_receipts_and_honours_dry_run(self) -> None:
        for rel in ("work/boot/kernel_2712.img", "ipsw/x.ipsw.part", "ipsw/x.ipsw", "receipts/r.json",
                    "logs/b.log"):
            (self.cache / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.cache / rel).write_text("x")
        code, ev, _ = run_cli(["clean", "--dry-run", "--json", "--cache", str(self.cache)])
        removed = self.check_stream(ev, code)["data"]["removed"]
        self.assertEqual(sorted(Path(r).name for r in removed), ["logs", "work", "x.ipsw.part"])
        self.assertTrue((self.cache / "work").exists())
        code, ev, _ = run_cli(["--clean", "--json", "--cache", str(self.cache)])
        self.assertEqual(code, 0)
        self.assertFalse((self.cache / "work").exists())
        self.assertFalse((self.cache / "ipsw/x.ipsw.part").exists())
        self.assertTrue((self.cache / "ipsw/x.ipsw").exists())
        code, ev, _ = run_cli(["--clean", "all", "--json", "--cache", str(self.cache)])
        self.assertFalse((self.cache / "ipsw").exists())
        self.assertTrue((self.cache / "receipts/r.json").exists())


class TestReporter(unittest.TestCase):
    def test_progress_is_throttled_and_well_formed(self) -> None:
        out = io.StringIO()
        rep = events.Reporter(True, out=out, err=io.StringIO())
        for done in range(0, 1001):
            rep.progress("x", done, 1000, "Copying")
        lines = [json.loads(line) for line in out.getvalue().splitlines()]
        self.assertLessEqual(len(lines), 101)
        self.assertEqual(lines[-1]["pct"], 100)
        self.assertTrue(all(e["status"] == "progress" and e["total"] == 1000 for e in lines))

    def test_helper_results_are_not_passed_through_as_results(self) -> None:
        out = io.StringIO()
        rep = events.Reporter(True, out=out)
        rep.raw('{"v": 1, "t": 0, "step": "write", "status": "progress", "pct": 5, "message": "Writing"}\n')
        rep.raw("plain text line\n")
        lines = [json.loads(line) for line in out.getvalue().splitlines()]
        self.assertEqual([(e["step"], e["status"]) for e in lines], [("write", "progress"), ("log", "info")])

    def test_unknown_status_is_a_bug(self) -> None:
        with self.assertRaises(ValueError):
            events.Reporter(True, out=io.StringIO()).emit("x", "maybe")


if __name__ == "__main__":
    unittest.main()
