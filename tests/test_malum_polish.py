#!/usr/bin/env python3
"""Host-side tests for scripts/malum-polish.sh and malum-polish-check.sh (macOS tools are stubbed)."""
from __future__ import annotations

import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
APPLY = REPO_ROOT / "scripts/malum-polish.sh"
CHECK = REPO_ROOT / "scripts/malum-polish-check.sh"
sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402,F401
import build_nvme_image as bni  # noqa: E402
import macos_account as acct  # noqa: E402

UUID = "11111111-2222-3333-4444-555555555555"
STUBS = {
    "id": 'if [ "$1" = -u ]; then echo 0; fi',
    "osascript": 'log; cat > /dev/null; echo hidden > "$MALUM_POLISH_SIDEBAR"; echo "Removed x"',
    "killall": "log",
    "sudo": 'shift 2; exec "$@"',
    "launchctl": 'if [ "$1" = print-disabled ]; then echo \'"com.apple.iomfb_fdr_loader" => disabled\'; elif [ "$1" = asuser ]; then shift 2; exec "$@"; else log; fi',
    "defaults": 'case "$1" in read) echo "v-$3" ;; export) if [ "$3" = - ]; then echo old; else echo old > "$3"; fi ;; '
                'import) log; if [ "$3" = - ]; then cat > /dev/null; fi ;; *) log ;; esac',
    "scutil": 'if [ "$1" = --get ]; then [ "$2" != HostName ] && echo "old-$2"; else log; fi',
    "dscl": 'if [ "$2" = -read ]; then printf "RealName:\\n Old Name\\n"; else log; fi',
    "diskutil": "echo plist",
    # Reads its input like the real one: diskutil would otherwise die of SIGPIPE now and then, which pipefail reports.
    "plutil": f'if [ "$1" != -extract ]; then log; echo new > "${{@: -1}}"; else cat > /dev/null; echo {UUID}; fi',
}


def words(name: str, script: Path = APPLY) -> tuple[str, ...]:
    match = re.search(rf'^{name}="([^"]*)"', script.read_text(), re.M)
    assert match, name
    return tuple(match.group(1).split())


class TestMalumPolish(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.log, self.state, self.fstab = self.tmp / "log", self.tmp / "state", self.tmp / "fstab"
        self.perf, self.sidebar = self.tmp / "perf.plist", self.tmp / "sidebar.sfl4"
        self.sidebar.write_text("old list\n")
        (self.tmp / "bin").mkdir()
        for name, body in STUBS.items():
            tool = self.tmp / "bin" / name
            tool.write_text(f'#!/usr/bin/env bash\nlog() {{ echo "$TOOL $ARGS" >> "{self.log}"; }}\n'
                            f'TOOL={name} ARGS="$*"\n{body}\n')
            tool.chmod(0o755)

    def run_script(self, *args: str) -> subprocess.CompletedProcess[str]:
        env = dict(os.environ, PATH=f"{self.tmp / 'bin'}{os.pathsep}{os.environ['PATH']}",
                   MALUM_POLISH_STATE=str(self.state), MALUM_POLISH_FSTAB=str(self.fstab),
                   MALUM_POLISH_PERF_PLIST=str(self.perf),
                   MALUM_POLISH_SIDEBAR=str(self.sidebar))
        return subprocess.run([str(APPLY), *args], capture_output=True, text=True, env=env, check=False)

    def calls(self) -> list[str]:
        lines = self.log.read_text().splitlines() if self.log.exists() else []
        self.log.unlink(missing_ok=True)
        return lines

    def test_values_match_the_image_builder(self) -> None:
        self.assertLessEqual(set(words("LABELS")), set(bni.IDLE_DAEMONS))
        self.assertEqual(words("LABELS"), words("LABELS", CHECK))
        self.assertEqual({**dict.fromkeys(words("UPDATE_OFF"), False), **dict.fromkeys(words("UPDATE_ON"), True)},
                         bni.SOFTWARE_UPDATE)
        for name in ("SETUP_SEEN", "SETUP_SEEN_VERSION", "SETUP_SEEN_BUILD", "SETUP_NOT_PENDING"):
            self.assertEqual(words(name), getattr(acct, name), name)

    def test_scripts_parse_and_avoid_bash4(self) -> None:
        for script in (APPLY, CHECK):
            self.assertTrue(os.access(script, os.X_OK), script)
            subprocess.run(["bash", "-n", str(script)], check=True)
            self.assertIsNone(re.search(r"declare -A|mapfile|readarray", script.read_text()))

    def test_apply_then_undo(self) -> None:
        self.fstab.write_text("UUID=keep none apfs ro\n")
        proc = self.run_script("--user", "cam", "--hostname", "malum", "--full-name", "Pi User",
                               "--hide-volume", "macOS Base System")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        calls = self.calls()
        for want in ("launchctl disable system/com.apple.peakpowermanagerd",
                     "launchctl disable system/com.apple.lskdd", "scutil --set LocalHostName malum",
                     "dscl . -create /Users/cam RealName Pi User",
                     "defaults write com.apple.SetupAssistant DidSeePrivacy -bool true",
                     "defaults write com.apple.SetupAssistant LastSeenSiriProductVersion -string v-ProductVersion"):
            self.assertIn(want, calls)
        self.assertEqual(self.fstab.read_text(),
                         f"UUID=keep none apfs ro\nUUID={UUID} none apfs rw,nobrowse\n")
        self.assertIn(f"osascript -l JavaScript - {UUID}", calls)
        self.assertEqual(self.sidebar.read_text(), "hidden\n")
        self.assertIn("already applied", self.run_script("--user", "cam").stderr)
        self.assertEqual(self.calls(), [])

        proc = self.run_script("--undo")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        calls = self.calls()
        self.assertIn("launchctl enable system/com.apple.peakpowermanagerd", calls)
        self.assertIn("launchctl enable system/com.apple.lskdd", calls)
        self.assertNotIn("launchctl enable system/com.apple.iomfb_fdr_loader", calls)  # it was disabled before
        self.assertIn("scutil --set ComputerName old-ComputerName", calls)
        self.assertIn("scutil --set HostName ", calls)
        self.assertIn("dscl . -create /Users/cam RealName Old Name", calls)
        self.assertEqual(self.fstab.read_text(), "UUID=keep none apfs ro\n")
        self.assertEqual(self.sidebar.read_text(), "old list\n")
        self.assertIn("killall -9 -u cam sharedfilelistd", calls)
        self.assertFalse(self.state.exists())

    def test_an_fstab_without_a_final_newline_keeps_its_last_line(self) -> None:
        self.fstab.write_text("UUID=keep none apfs ro")
        self.assertEqual(self.run_script("--user", "cam", "--hide-volume", "X").returncode, 0)
        self.assertEqual(self.fstab.read_text(),
                         f"UUID=keep none apfs ro\nUUID={UUID} none apfs rw,nobrowse\n")

    def test_names_and_volumes_are_optional(self) -> None:
        self.assertEqual(self.run_script("--user", "cam").returncode, 0)
        self.assertFalse([c for c in self.calls() if c.startswith(("scutil", "dscl", "osascript"))])
        self.assertFalse(self.fstab.exists())
        self.assertEqual(self.run_script("--undo").returncode, 0)
        self.assertFalse([c for c in self.calls() if c.startswith(("scutil", "dscl", "killall"))])

    def test_perf_job_is_guarded_only_if_installed(self) -> None:
        self.assertEqual(self.run_script("--user", "cam").returncode, 0)
        self.assertFalse(self.perf.exists() or [c for c in self.calls() if c.startswith("plutil")])
        self.run_script("--undo")
        self.perf.write_text("old")
        self.assertEqual(self.run_script("--user", "cam").returncode, 0)
        self.assertEqual(self.perf.read_text(), "new\n")
        self.run_script("--undo")
        self.assertEqual(self.perf.read_text(), "old")

    def test_perf_command_gives_up_only_without_a_governor(self) -> None:
        command = re.search(r"^PERF_COMMAND='(.*?)'$", APPLY.read_text(), re.M | re.S)
        assert command
        record, tool = self.tmp / "ceilings", self.tmp / "malum-perf"
        text = command.group(1).replace("/var/db/malum/perf-ceilings", str(record))
        text = text.replace("/usr/local/bin/malum-perf", str(tool))
        run = lambda: subprocess.run(["/bin/sh", "-c", text], capture_output=True, text=True)  # noqa: E731
        self.assertEqual(run().returncode, 0)  # no record
        record.write_text("3300 1400\n# table\n")
        for code, status in (("0xe00002c7", 0), ("0xe00002d8 (governor off)", 1)):
            tool.write_text(f'#!/bin/sh\necho "malum-perf: CEILINGS failed: {code}" >&2\nexit 1\n')
            tool.chmod(0o755)
            self.assertEqual(run().returncode, status, code)
        tool.write_text('#!/bin/sh\necho "set $1 $2 $3"\n')
        self.assertEqual((run().returncode, run().stdout), (0, "set ceilings 3300 1400\n"))

    def test_check_judges_reports_by_boot_session_and_crash(self) -> None:
        text = CHECK.read_text()
        block = text[text.index("files="):text.index("# 3. Setup Assistant")].replace("{/Library,", f"{{{self.tmp}/none,")
        helpers = "".join(line + "\n" for line in text.splitlines() if re.match(r"(pass|fail|known|info)\(\) ", line))
        logs = self.tmp / "Library/Logs/DiagnosticReports"
        (logs / "Retired").mkdir(parents=True)

        def report(name: str, session: str, offset: int) -> None:
            (logs / name).write_text(f'{{"bootSessionUUID" : "{session}", "f":[{{"imageOffset":{offset},"x":1}}]}}')

        # Named before the boot because the clock was behind, but from this session.
        report("mobileactivationd-2026-12-21-155849.ips", "NOW", 369668)
        report("Retired/mobileactivationd-2026-12-21-160900.000.ips", "NOW", 369668)
        report("ManagedClient-2026-12-21-160500.ips", "NOW", 214200)
        report("ManagedClient-2026-12-21-160600.ips", "NOW", 2142001)
        report("Setup Assistant-2026-12-21-160700.ips", "OLD", 1)
        # launchctl print, as seen on a Pi
        job = "\tstate = spawn scheduled\n\truns = 8\n\tsuccessive crashes = 8\n\tlast terminating signal = Trace/BPT trap: 5"
        launchctl = "launchctl() { [ -z \"$JOB\" ] || printf '%s\\n' \"$JOB\"; }\n"

        def check(job: str) -> list[str]:
            proc = subprocess.run(["bash", "-uc", f'FAILS=0 KNOWNS=0 session=NOW HOME_DIR="{self.tmp}"\n{helpers}{launchctl}'
                                   f'{block}echo "$FAILS $KNOWNS"'],
                                  capture_output=True, text=True, check=True, env=dict(os.environ, JOB=job))
            return proc.stdout.splitlines()

        lines = check(job)
        self.assertEqual(lines[-1], "2 1", lines)
        self.assertTrue(lines[0].startswith("FAIL  mobileactivationd crashed 8 time(s) in a row in 8 launches "
                                            "(Trace/BPT trap: 5), 2 report(s) this boot; it can't reach BootPolicy"), lines)
        healthy = "\truns = 1\n\tlast exit code = (never exited)"
        self.assertTrue(check(healthy)[0].startswith("FAIL  mobileactivationd crashed 0 time(s) in a row"))
        self.assertTrue(lines[1].startswith("KNOWN 1 ManagedClient"), lines)
        self.assertTrue(lines[2].startswith("FAIL  1 ManagedClient"), lines)
        self.assertIn("PASS  no Setup Assistant report this boot", lines)

        for path in logs.glob("**/mobileactivationd-*.ips"):  # it crashes without leaving a report, too
            path.unlink()
        self.assertEqual(check(job)[0], "FAIL  mobileactivationd crashed 8 time(s) in a row in 8 launches "
                                        "(Trace/BPT trap: 5), 0 report(s) this boot")
        self.assertEqual(check(healthy)[0],
                         "PASS  mobileactivationd hasn't crashed (1 launches)")
        self.assertTrue(check("")[0].startswith("INFO"))

    def test_bad_arguments_change_nothing(self) -> None:
        for args in (("--user", "cam", "--hostname", "a b"), ("--user",), ("--nope",), ("--undo",)):
            self.assertNotEqual(self.run_script(*args).returncode, 0, args)
        self.assertEqual(self.calls(), [])
        self.assertFalse(self.state.exists())


if __name__ == "__main__":
    unittest.main()
