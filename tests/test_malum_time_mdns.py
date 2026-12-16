#!/usr/bin/env python3
"""Host-side unit tests for scripts/malum-time-mdns.sh (Phase 17: Time & Names)."""

from __future__ import annotations

import os
import plistlib
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "malum-time-mdns.sh"
DOC = REPO_ROOT / "docs" / "TIME-AND-MDNS.md"


def _write_plist(path: Path, data: dict, fmt: plistlib.PlistFormat = plistlib.FMT_XML) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as fh:
        plistlib.dump(data, fh, fmt=fmt)


def _make_executable(path: Path, body: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(body, encoding="utf-8", newline="\n")
    path.chmod(0o755)
    return path


def _make_mock_id_root(bin_dir: Path) -> Path:
    return _make_executable(
        bin_dir / "id",
        "#!/usr/bin/env bash\n"
        'if [ "${1:-}" = "-u" ]; then echo 0; else exec /usr/bin/id "$@"; fi\n',
    )


def _make_mock_id_nonroot(bin_dir: Path) -> Path:
    return _make_executable(
        bin_dir / "id",
        "#!/usr/bin/env bash\n"
        'if [ "${1:-}" = "-u" ]; then echo 501; else exec /usr/bin/id "$@"; fi\n',
    )


def _make_recorder(bin_dir: Path, name: str, log_file: Path, stdout_text: str = "", rc: int = 0) -> Path:
    body = (
        "#!/usr/bin/env bash\n"
        f'printf "%s %s\\n" "{name}" "$*" >> "{log_file}"\n'
    )
    if stdout_text:
        body += f"cat <<'__MOCK_OUT__'\n{stdout_text}\n__MOCK_OUT__\n"
    body += f"exit {rc}\n"
    return _make_executable(bin_dir / name, body)


def _make_mock_plistbuddy(bin_dir: Path) -> Path:
    return _make_executable(
        bin_dir / "PlistBuddy",
        """#!/usr/bin/env python3
import plistlib
import sys
from pathlib import Path

args = sys.argv[1:]
if len(args) < 3 or args[0] != "-c":
    sys.exit(2)
cmd = args[1]
path = Path(args[2])
with path.open("rb") as fh:
    data = plistlib.load(fh)

if cmd.startswith("Print :"):
    key = cmd[len("Print :"):]
    cur = data
    for part in key.split(":"):
        if not part:
            continue
        if isinstance(cur, list):
            cur = cur[int(part)]
        elif isinstance(cur, dict) and part in cur:
            cur = cur[part]
        else:
            sys.exit(1)
    if isinstance(cur, bool):
        print("true" if cur else "false")
    else:
        print(cur)
elif cmd.startswith("Set :"):
    rest = cmd[len("Set :"):]
    key, val = rest.split(" ", 1)
    if val.lower() == "false":
        parsed = False
    elif val.lower() == "true":
        parsed = True
    else:
        parsed = val
    data[key] = parsed
    with path.open("wb") as fh:
        plistlib.dump(data, fh, fmt=plistlib.FMT_XML)
else:
    sys.exit(2)
""",
    )


class TestMalumTimeMdns(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.sys_root = self.root / "sysroot"
        self.data_root = self.root / "dataroot"
        self.bin_dir = self.root / "bin"
        self.log_file = self.root / "cmd.log"
        self.sys_root.mkdir()
        self.data_root.mkdir()
        self.bin_dir.mkdir()
        _make_mock_plistbuddy(self.bin_dir)

        # Populate synthetic macOS LaunchDaemon plists with distinct labels so
        # tests prove dynamic discovery (never hardcoded labels).
        ld = self.sys_root / "System" / "Library" / "LaunchDaemons"
        _write_plist(
            ld / "com.apple.timed.plist",
            {
                "Label": "com.apple.timed.custom",
                "ProgramArguments": ["/usr/libexec/timed"],
            },
            fmt=plistlib.FMT_XML,
        )
        _write_plist(
            ld / "com.apple.mDNSResponder.plist",
            {
                "Label": "com.apple.mDNSResponder.discovered",
                "ProgramArguments": ["/usr/sbin/mDNSResponder"],
            },
            fmt=plistlib.FMT_BINARY,
        )
        _write_plist(
            ld / "com.apple.mDNSResponderHelper.plist",
            {
                "Label": "com.apple.mDNSResponderHelper.discovered",
                "Program": "/usr/sbin/mDNSResponderHelper",
            },
            fmt=plistlib.FMT_XML,
        )

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _env(self) -> dict[str, str]:
        env = os.environ.copy()
        env["PATH"] = f"{self.bin_dir}:{env.get('PATH', '/usr/bin:/bin')}"
        return env

    def _run(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            ["bash", str(SCRIPT), "--system-root", str(self.sys_root), "--data-root", str(self.data_root), *args],
            env=self._env(),
            capture_output=True,
            text=True,
        )

    def _log_lines(self) -> list[str]:
        if not self.log_file.exists():
            return []
        return self.log_file.read_text(encoding="utf-8").splitlines()

    def test_script_executable_and_valid_bash_syntax(self) -> None:
        self.assertTrue(SCRIPT.is_file())
        self.assertTrue(bool(SCRIPT.stat().st_mode & stat.S_IXUSR))
        self.assertTrue(DOC.is_file())
        res = subprocess.run(["bash", "-n", str(SCRIPT)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)

    def test_help_succeeds(self) -> None:
        res = self._run("--help")
        self.assertEqual(res.returncode, 0)
        self.assertIn("--apply", res.stdout)
        self.assertIn("--status", res.stdout)
        self.assertIn("--install-daemon", res.stdout)

    def test_argument_validation_rejects_bad_inputs(self) -> None:
        for bad_args in (
            ("--ntp-server", "time.apple.com;rm -rf /"),
            ("--ntp-server", "-bad.host"),
            ("--ntp-server", "bad..host"),
            ("--hostname", "-leading"),
            ("--hostname", "trailing-"),
            ("--hostname", "bad_name"),
            ("--iface", "en0;id"),
            ("--wait-timeout", "-5"),
            ("--poll-interval", "0"),
            ("--ntp-only", "--mdns-only"),
        ):
            res = self._run("--dry-run", *bad_args)
            self.assertNotEqual(res.returncode, 0, f"expected failure for {bad_args}")

    def test_apply_requires_root_without_dry_run(self) -> None:
        _make_mock_id_nonroot(self.bin_dir)
        res = self._run("--apply")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("must be run as root", res.stderr)

    def test_status_reports_rtc_en0_ntp_and_mdns(self) -> None:
        _make_mock_id_nonroot(self.bin_dir)
        _make_recorder(
            self.bin_dir,
            "ioreg",
            self.log_file,
            '  "RTCEpochSeconds" = 1796083200\n  "RTCPlausible" = 0\n  "RTCBatteryLow" = 1',
        )
        _make_recorder(
            self.bin_dir,
            "ifconfig",
            self.log_file,
            "en0: flags=8863<UP,BROADCAST,SMART,RUNNING,SIMPLEX,MULTICAST> mtu 1500\n"
            "\tinet 192.168.1.42 netmask 0xffffff00 broadcast 192.168.1.255\n"
            "\tstatus: active",
        )
        _make_recorder(
            self.bin_dir,
            "netstat",
            self.log_file,
            "224.0.0.251\t01:00:5e:00:00:fb\ten0\nff02::fb%en0\t33:33:00:00:00:fb\ten0",
        )
        _make_recorder(
            self.bin_dir,
            "systemsetup",
            self.log_file,
            "Network Time: On",
        )
        _make_recorder(
            self.bin_dir,
            "scutil",
            self.log_file,
            "malum-pi5",
        )
        _write_plist(
            self.data_root / "Library/Preferences/com.apple.mDNSResponder.plist",
            {"NoMulticastAdvertisements": False},
        )

        res = self._run("--status")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("RTCPlausible", res.stdout)
        self.assertIn("Online: yes", res.stdout)
        self.assertIn("224.0.0.251", res.stdout)
        self.assertIn("com.apple.timed.custom", res.stdout)
        self.assertIn("com.apple.mDNSResponder.discovered", res.stdout)
        self.assertIn("com.apple.mDNSResponderHelper.discovered", res.stdout)
        self.assertIn("NoMulticastAdvertisements: false", res.stdout)
        self.assertIn("malum-pi5.local", res.stdout)

    def test_dry_run_makes_zero_mutations_and_works_nonroot(self) -> None:
        _make_mock_id_nonroot(self.bin_dir)
        for tool in ("launchctl", "systemsetup", "networksetup", "scutil", "sntp"):
            _make_recorder(self.bin_dir, tool, self.log_file)
        _write_plist(
            self.data_root / "Library/Preferences/com.apple.mDNSResponder.plist",
            {"NoMulticastAdvertisements": True},
        )

        res = self._run("--apply", "--dry-run", "--hostname", "pi5-lab", "--ntp-server", "pool.ntp.org")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(self._log_lines(), [])
        self.assertIn("[dry-run] networksetup -detectnewhardware", res.stdout)
        self.assertIn("[dry-run] launchctl enable system/com.apple.timed.custom", res.stdout)
        self.assertIn("[dry-run] systemsetup -setnetworktimeserver pool.ntp.org", res.stdout)
        self.assertIn("[dry-run] sntp -sS pool.ntp.org", res.stdout)
        self.assertIn("[dry-run] launchctl enable system/com.apple.mDNSResponder.discovered", res.stdout)
        self.assertIn("[dry-run] scutil --set LocalHostName pi5-lab", res.stdout)

        # Preference file must remain untouched
        pref = plistlib.loads((self.data_root / "Library/Preferences/com.apple.mDNSResponder.plist").read_bytes())
        self.assertTrue(pref["NoMulticastAdvertisements"])

    def test_apply_waits_for_en0_steps_clock_and_configures_mdns(self) -> None:
        _make_mock_id_root(self.bin_dir)
        for tool in ("launchctl", "systemsetup", "networksetup", "sntp"):
            _make_recorder(self.bin_dir, tool, self.log_file)

        # Mock scutil returning empty on --get so script sets default fallback hostname
        _make_executable(
            self.bin_dir / "scutil",
            "#!/usr/bin/env bash\n"
            f'printf "scutil %s\\n" "$*" >> "{self.log_file}"\n'
            'if [ "${1:-}" = "--get" ]; then exit 1; fi\n'
            "exit 0\n",
        )

        # Mock ifconfig: first call down, second call UP+RUNNING+IPv4
        counter = self.root / "if_count"
        counter.write_text("0", encoding="utf-8")
        _make_executable(
            self.bin_dir / "ifconfig",
            "#!/usr/bin/env bash\n"
            f'n=$(cat "{counter}")\n'
            'n=$((n + 1))\n'
            f'printf "%s" "$n" > "{counter}"\n'
            'if [ "$n" -lt 2 ]; then\n'
            '  echo "en0: flags=8863<UP,BROADCAST,RUNNING,SIMPLEX,MULTICAST> mtu 1500"\n'
            '  echo "  status: inactive"\n'
            'else\n'
            '  echo "en0: flags=8863<UP,BROADCAST,RUNNING,SIMPLEX,MULTICAST> mtu 1500"\n'
            '  echo "  inet 10.0.2.55 netmask 0xffffff00 broadcast 10.0.2.255"\n'
            '  echo "  status: active"\n'
            'fi\n',
        )

        # Set NoMulticastAdvertisements=true to verify script clears it
        pref_path = self.data_root / "Library/Preferences/com.apple.mDNSResponder.plist"
        _write_plist(pref_path, {"NoMulticastAdvertisements": True})

        res = self._run("--apply", "--wait-timeout", "5", "--poll-interval", "1", "--ntp-server", "time.cloudflare.com")
        self.assertEqual(res.returncode, 0, res.stderr)

        logs = self._log_lines()
        self.assertIn("networksetup -detectnewhardware", logs)
        self.assertIn("launchctl enable system/com.apple.timed.custom", logs)
        self.assertIn("systemsetup -setnetworktimeserver time.cloudflare.com", logs)
        self.assertIn("systemsetup -setusingnetworktime on", logs)
        self.assertIn("sntp -sS time.cloudflare.com", logs)
        self.assertIn("launchctl kickstart -k system/com.apple.timed.custom", logs)
        self.assertIn("launchctl enable system/com.apple.mDNSResponder.discovered", logs)
        self.assertIn("launchctl enable system/com.apple.mDNSResponderHelper.discovered", logs)
        self.assertIn("scutil --set LocalHostName malum-pi5", logs)
        self.assertIn("launchctl kickstart -k system/com.apple.mDNSResponder.discovered", logs)

        pref = plistlib.loads(pref_path.read_bytes())
        self.assertFalse(pref["NoMulticastAdvertisements"])

    def test_apply_skips_sntp_when_en0_times_out(self) -> None:
        _make_mock_id_root(self.bin_dir)
        for tool in ("launchctl", "systemsetup", "networksetup", "sntp", "scutil"):
            _make_recorder(self.bin_dir, tool, self.log_file)
        _make_recorder(
            self.bin_dir,
            "ifconfig",
            self.log_file,
            "en0: flags=8822<BROADCAST,SMART,SIMPLEX,MULTICAST> mtu 1500\n\tstatus: inactive",
        )

        res = self._run("--apply", "--ntp-only", "--wait-timeout", "0")
        self.assertEqual(res.returncode, 0, res.stderr)
        logs = self._log_lines()
        self.assertIn("systemsetup -setusingnetworktime on", logs)
        self.assertFalse(any(line.startswith("sntp ") for line in logs))
        self.assertFalse(any("mDNSResponder" in line for line in logs))

    def test_install_and_uninstall_daemon(self) -> None:
        _make_mock_id_root(self.bin_dir)
        _make_recorder(self.bin_dir, "launchctl", self.log_file)

        res = self._run(
            "--install-daemon",
            "--hostname",
            "malum",
            "--ntp-server",
            "time.apple.com",
            "--wait-timeout",
            "45",
        )
        self.assertEqual(res.returncode, 0, res.stderr)

        installed_script = self.data_root / "usr/local/libexec/malum-time-mdns.sh"
        plist_path = self.data_root / "Library/LaunchDaemons/local.malum.time-mdns.plist"
        self.assertTrue(installed_script.is_file())
        self.assertTrue(bool(installed_script.stat().st_mode & stat.S_IXUSR))
        self.assertTrue(plist_path.is_file())

        plist_data = plistlib.loads(plist_path.read_bytes())
        self.assertEqual(plist_data["Label"], "local.malum.time-mdns")
        self.assertTrue(plist_data["RunAtLoad"])
        self.assertEqual(
            plist_data["ProgramArguments"],
            [
                "/usr/local/libexec/malum-time-mdns.sh",
                "--apply",
                "--iface",
                "en0",
                "--ntp-server",
                "time.apple.com",
                "--wait-timeout",
                "45",
                "--hostname",
                "malum",
            ],
        )
        self.assertIn("launchctl enable system/local.malum.time-mdns", self._log_lines())

        res_un = self._run("--uninstall-daemon")
        self.assertEqual(res_un.returncode, 0, res_un.stderr)
        self.assertFalse(installed_script.exists())
        self.assertFalse(plist_path.exists())
        self.assertIn("launchctl bootout system/local.malum.time-mdns", self._log_lines())
        self.assertIn("launchctl disable system/local.malum.time-mdns", self._log_lines())


    def test_apply_kickstart_sip_rc150_is_non_fatal_and_continues_to_mdns(self) -> None:
        _make_mock_id_root(self.bin_dir)
        for tool in ("systemsetup", "networksetup", "sntp", "scutil", "dscacheutil", "killall"):
            _make_recorder(self.bin_dir, tool, self.log_file)
        _make_recorder(
            self.bin_dir,
            "ifconfig",
            self.log_file,
            "en0: flags=8863<UP,BROADCAST,RUNNING,SIMPLEX,MULTICAST> mtu 1500\n"
            "\tinet 10.0.2.55 netmask 0xffffff00 broadcast 0x0.0.0.0\n"
            "\tstatus: active",
        )
        # Mock launchctl so kickstart -k fails with rc=150 (SIP), while enable succeeds.
        lctl = self.bin_dir / "launchctl"
        lctl.write_text(
            "#!/usr/bin/env bash\n"
            f'printf "launchctl %s\n" "$*" >> "{self.log_file}"\n'
            'if [ "${1:-}" = "kickstart" ]; then\n'
            '  echo "Could not kickstart service: 150: Operation not permitted while SIP is engaged" >&2\n'
            "  exit 150\n"
            "fi\n",
            encoding="utf-8",
        )
        lctl.chmod(0o755)

        res = self._run("--apply", "--wait-timeout", "0", "--hostname", "Raspberry-Pi-5")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("rc=150", res.stderr)

        logs = self._log_lines()
        self.assertIn("launchctl kickstart -k system/com.apple.timed.custom", logs)
        self.assertIn("killall -HUP timed", logs)
        self.assertIn("scutil --set LocalHostName Raspberry-Pi-5", logs)
        self.assertIn("launchctl kickstart -k system/com.apple.mDNSResponder.discovered", logs)
        self.assertIn("dscacheutil -flushcache", logs)
        self.assertIn("killall -HUP mDNSResponder", logs)


if __name__ == "__main__":
    unittest.main()
