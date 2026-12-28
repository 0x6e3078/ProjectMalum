#!/usr/bin/env python3
"""Host-side tests for scripts/malum-quiet.sh (daemon diet driven by build_nvme_image.py)."""

from __future__ import annotations

import os
import plistlib
import re
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "malum-quiet.sh"
DOC = REPO_ROOT / "docs" / "DAEMON-DIET.md"
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import build_nvme_image as bni  # noqa: E402

EXPECTED = [f"system/{label}" for label in bni.IDLE_DAEMONS] + [f"gui/501/{label}" for label in bni.IDLE_AGENTS]


def _tool(bin_dir: Path, name: str, body: str) -> None:
    bin_dir.mkdir(parents=True, exist_ok=True)
    tool = bin_dir / name
    tool.write_text("#!/usr/bin/env bash\n" + body, encoding="utf-8")
    tool.chmod(0o755)


class TestMalumQuiet(unittest.TestCase):
    def setUp(self) -> None:
        self._td = tempfile.TemporaryDirectory()
        self.tmp = Path(self._td.name)
        self.log = self.tmp / "launchctl.log"
        self.bin = self.tmp / "bin"
        _tool(self.bin, "launchctl", f'printf "%s\\n" "$*" >> "{self.log}"\n')

    def tearDown(self) -> None:
        self._td.cleanup()

    def run_script(self, *args: str, root: bool = False) -> subprocess.CompletedProcess[str]:
        if root:
            _tool(self.bin, "id", 'if [ "${1:-}" = "-u" ]; then echo 0; else exec /usr/bin/id "$@"; fi\n')
        env = dict(os.environ, PATH=f"{self.bin}{os.pathsep}{os.environ['PATH']}",
                   MALUM_QUIET_PLISTBUDDY=str(self.tmp / "no-plistbuddy"))
        env.pop("SUDO_UID", None)
        return subprocess.run([str(SCRIPT), "--uid", "501", *args], capture_output=True, text=True,
                              env=env, check=False)

    def launchctl_calls(self) -> list[str]:
        return self.log.read_text().splitlines() if self.log.exists() else []

    def test_script_is_executable_bash32_and_keeps_no_list_of_its_own(self) -> None:
        self.assertTrue(SCRIPT.stat().st_mode & stat.S_IXUSR, "scripts/malum-quiet.sh must be executable")
        proc = subprocess.run(["bash", "-n", str(SCRIPT)], capture_output=True, text=True, check=False)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        text = SCRIPT.read_text(encoding="utf-8")
        for forbidden in ("declare -A", "mapfile", "readarray"):
            self.assertNotIn(forbidden, text, f"Bash 4+ construct '{forbidden}' breaks stock macOS Bash 3.2")
        self.assertIsNone(re.search(r"com\.apple\.", text), "the label list belongs in build_nvme_image.py")
        self.assertFalse((REPO_ROOT / "scripts" / "daemon-list.txt").exists())

    def test_dry_run_targets_exactly_the_build_nvme_image_lists(self) -> None:
        proc = self.run_script("--dry-run")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        targets = re.findall(r"^\[dry-run\] launchctl disable (\S+)$", proc.stdout, re.M)
        self.assertEqual(targets, EXPECTED)
        self.assertEqual(self.launchctl_calls(), [])

    def test_apply_and_undo_as_root(self) -> None:
        proc = self.run_script(root=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.launchctl_calls(), [f"disable {t}" for t in EXPECTED])
        self.log.unlink()
        proc = self.run_script("--undo", root=True)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.launchctl_calls(), [f"enable {t}" for t in EXPECTED])

    def test_apply_requires_root(self) -> None:
        if os.geteuid() == 0:
            self.skipTest("running as root")
        proc = self.run_script()
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("must be run as root", proc.stderr)
        self.assertEqual(self.launchctl_calls(), [])

    def test_only_filters_to_listed_labels(self) -> None:
        label = bni.IDLE_AGENTS[1]
        proc = self.run_script("--dry-run", "--only", f" {label} ")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(re.findall(r"launchctl disable (\S+)", proc.stdout), [f"gui/501/{label}"])
        proc = self.run_script("--dry-run", "--only", "com.example.notlisted")
        self.assertEqual(proc.returncode, 2)
        self.assertIn("not in IDLE_DAEMONS or IDLE_AGENTS", proc.stderr)
        proc = self.run_script("--dry-run", "--only", "com.apple.WindowServer")
        self.assertEqual(proc.returncode, 1)
        self.assertIn("protected", proc.stderr)

    def test_lskdd_alone_can_be_disabled_and_undone(self) -> None:
        for extra, action in (((), "disable"), (("--undo",), "enable")):
            proc = self.run_script("--dry-run", "--only", "com.apple.lskdd", *extra)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertEqual([line for line in proc.stdout.splitlines() if line.startswith("[dry-run]")],
                             [f"[dry-run] launchctl {action} system/com.apple.lskdd"])

    def test_reads_the_given_source_and_refuses_protected_or_missing_lists(self) -> None:
        src = self.tmp / "build_nvme_image.py"
        src.write_text('IDLE_DAEMONS = ("org.example.a",\n                "org.example.b")\n'
                       'IDLE_AGENTS = ("org.example.c",)\n')
        proc = self.run_script("--dry-run", "--source", str(src))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(re.findall(r"launchctl disable (\S+)", proc.stdout),
                         ["system/org.example.a", "system/org.example.b", "gui/501/org.example.c"])
        for bad, why in (('IDLE_DAEMONS = ("com.apple.mDNSResponder",)\nIDLE_AGENTS = ("org.example.c",)\n',
                          "protected"),
                         ('IDLE_DAEMONS = ("com.apple.securityd",)\nIDLE_AGENTS = ("org.example.c",)\n',
                          "protected"),
                         ('IDLE_AGENTS = ("org.example.c",)\n', "could not read IDLE_DAEMONS"),
                         ('IDLE_DAEMONS = ("bad label",)\nIDLE_AGENTS = ("org.example.c",)\n', "invalid")):
            src.write_text(bad)
            proc = self.run_script("--source", str(src), root=True)
            self.assertEqual(proc.returncode, 1, bad)
            self.assertIn(why, proc.stderr)
            self.assertEqual(self.launchctl_calls(), [])
        proc = self.run_script("--dry-run", "--source", str(self.tmp / "missing.py"))
        self.assertEqual(proc.returncode, 1)
        self.assertIn("not found", proc.stderr)

    def test_list_reports_which_labels_have_a_plist(self) -> None:
        root = self.tmp / "sysroot"
        present = bni.IDLE_DAEMONS[0]
        daemons = root / "System/Library/LaunchDaemons"
        daemons.mkdir(parents=True)
        (daemons / "renamed.plist").write_bytes(plistlib.dumps({"Label": present, "Program": "/usr/libexec/x"},
                                                               fmt=plistlib.FMT_BINARY))
        (daemons / "corrupt.plist").write_bytes(b"not a plist")
        proc = self.run_script("--list", "--system-root", str(root))
        self.assertEqual(proc.returncode, 0, proc.stderr)
        rows = dict(re.findall(r"^(\S+)\s+(.+)$", proc.stdout, re.M))
        self.assertEqual(rows[f"system/{present}"], str(daemons / "renamed.plist"))
        self.assertEqual(rows[f"gui/501/{bni.IDLE_AGENTS[0]}"], "(no plist with this Label)")
        self.assertEqual(len([k for k in rows if "/" in k]), len(EXPECTED))
        self.assertEqual(self.launchctl_calls(), [])

    def test_docs_point_at_the_single_list(self) -> None:
        text = DOC.read_text(encoding="utf-8")
        for needle in ("IDLE_DAEMONS", "IDLE_AGENTS", "build_nvme_image.py", "--undo", "sysctl vm.loadavg"):
            self.assertIn(needle, text)


if __name__ == "__main__":
    unittest.main()
