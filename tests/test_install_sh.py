#!/usr/bin/env python3
"""install.sh, the one line for a Mac or for Linux: with made-up system commands, so it runs anywhere and changes nothing."""
from __future__ import annotations

import hashlib
import io
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import textwrap
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "scripts")]

import release_source  # noqa: E402
import test_installer_ui as terminal  # noqa: E402

SCRIPT = HERE.parent / "install.sh"
VERSION = "v9.8.7"
# What the real commands answer; each call is written down first.
FAKES = {
    "uname": 'case "$1" in -s) echo ${FAKE_OS:-Darwin};; -m) echo ${FAKE_CPU:-arm64};; esac',
    "sysctl": "echo ${FAKE_ARM:-1}",
    "arch": 'shift; exec "$@"',
    "id": "echo ${FAKE_UID:-501}",
    "df": 'echo "Filesystem 1024-blocks Used Available Capacity Mounted"; echo "/dev/disk3s5 1 1 ${FAKE_FREE:-200000000}"',
    "xcode-select": 'if [ "$1" = -p ]; then [ -d "$FAKE_TOOLS/usr" ] && echo "$FAKE_TOOLS"; else exit 0; fi',
    "xcrun": "exit ${FAKE_XCRUN:-0}",
    "sleep": 'n=$(grep -c "^sleep" "$FAKE_LOG"); [ "$n" -lt 3 ] || cp -R "$FAKE_TOOLS.later/usr" "$FAKE_TOOLS/"',
    "curl": 'while [ $# -gt 1 ]; do [ "$1" = -o ] && out=$2; shift; done; head -c ${FAKE_CUT:-100000000} "$FAKE_ARCHIVE" > "$out"; '
            "exit ${FAKE_CURL:-0}",
    "sudo": '[ -n "${FAKE_SUDO:-}" ] || exit 1; exec "$@"',
    "apt-get": "exit ${FAKE_APT:-0}",
}
# Stands for install_linux.py, which prints the packages that are missing.
CHECK = "import os, sys\nprint(os.environ.get('FAKE_MISSING', ''))\nsys.exit(int(os.environ.get('FAKE_CHECK', 0)))\n"
PROGRAM = """\
#!/bin/sh
echo "malum-install [$*]"
[ -t 0 ] && { printf 'Your name? '; read name; echo "hello $name"; } || echo "no keyboard"
exit ${FAKE_EXIT:-0}
"""


class TestInstallSh(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name).resolve()
        self.home, bin_, tools = self.dir / "home", self.dir / "bin", self.dir / "tools"
        self.log = self.dir / "calls"
        self.log.write_text("")
        for folder in (self.home, bin_, tools / "usr/bin"):
            folder.mkdir(parents=True)
        for name in ("python3", "git"):
            (tools / "usr/bin" / name).write_text("")
            (tools / "usr/bin" / name).chmod(0o755)
        for name, body in FAKES.items():
            (bin_ / name).write_text(f'#!/bin/bash\necho "{name} $*" >> "$FAKE_LOG"\n{body}\n')
            (bin_ / name).chmod(0o755)
        if not shutil.which("shasum"):
            (bin_ / "shasum").write_text('#!/bin/bash\nshift 2\nexec sha256sum "$@"\n')
            (bin_ / "shasum").chmod(0o755)
        self.archive = self.dir / release_source.name(VERSION)
        self.script = self.dir / "install.sh"
        self.make_release("boards/raspberry-pi-5/installer/install_linux.py")
        self.env = {"PATH": f"{bin_}:{os.environ['PATH']}", "HOME": str(self.home), "FAKE_LOG": str(self.log),
                    "FAKE_TOOLS": str(tools), "FAKE_ARCHIVE": str(self.archive)}
        self.malum = self.home / "Malum"

    def make_release(self, check: str) -> None:
        with tarfile.open(self.archive, "w:gz") as tar:
            for name, text in (("malum-install", PROGRAM), (check, CHECK)):
                entry = tarfile.TarInfo(f"malum-{VERSION}/{name}")
                entry.size, entry.mode = len(text), 0o755
                tar.addfile(entry, io.BytesIO(text.encode()))
        shutil.copy(SCRIPT, self.script)
        self.sha = release_source.pin(VERSION, self.archive, self.script)

    def run_it(self, *options: str, script: bytes | None = None, **env: str) -> tuple:
        """As curl | bash, without a terminal."""
        r = subprocess.run(["bash", "-s", "--", *options], input=script or self.script.read_bytes(), capture_output=True,
                           env={**self.env, **env}, start_new_session=True, timeout=60)
        return r.returncode, r.stdout.decode() + r.stderr.decode()

    def nothing_happened(self) -> None:
        self.assertEqual(list(self.home.iterdir()), [])
        self.assertNotRegex(self.log.read_text(), "(?m)^(curl|sudo|xcode-select --install)")

    def test_installs_and_passes_options_on(self) -> None:
        code, text = self.run_it("--dry-run", "--out", "a b.img")
        self.assertEqual(code, 0, text)
        self.assertIn("malum-install [--dry-run --out a b.img]", text)
        self.assertIn("no keyboard", text)
        self.assertIn(f"Downloading Malum {VERSION} into ~/Malum", text)
        self.assertIn(f"/releases/download/{VERSION}/malum-{VERSION}.tar.gz", self.log.read_text())
        self.assertEqual(sorted(p.name for p in self.malum.iterdir()), [".malum", "cache", VERSION])
        self.assertEqual((self.malum / VERSION / "build/install").resolve(), self.malum / "cache")
        self.assertNotIn("sudo", self.log.read_text())

    def test_the_second_run_downloads_nothing(self) -> None:
        self.run_it()
        (self.malum / "cache/ipsw").mkdir()
        self.log.write_text("")
        code, text = self.run_it(FAKE_CURL="6", FAKE_FREE="20000000")  # 20 GB: enough to go on
        self.assertEqual(code, 0, text)
        self.assertNotIn("curl", self.log.read_text())
        self.assertNotIn("Downloading", text)

    def test_a_new_release_keeps_the_downloads(self) -> None:
        self.run_it()
        (self.malum / "cache/big").write_text("26 GB")
        code, text = self.run_it(MALUM_VERSION="v9.9.0", MALUM_SHA256=self.sha)
        self.assertEqual(code, 0, text)
        self.assertEqual((self.malum / "v9.9.0/build/install/big").read_text(), "26 GB")

    def test_the_keyboard_works_and_the_exit_code_comes_back(self) -> None:
        def run() -> int:
            os.environ.update(self.env)
            return subprocess.run(f"cat '{self.script}' | bash -s -- --plain", shell=True).returncode

        for code in (0, 7):
            self.env["FAKE_EXIT"] = str(code)
            got, text, left = terminal.in_terminal(run, [("Your name?", "Ada\n")])
            self.assertEqual((got, left), (code, []), text)
            self.assertIn("malum-install [--plain]", text)
            self.assertIn("hello Ada", text)

    def test_half_a_script_does_nothing(self) -> None:
        whole = self.script.read_bytes()
        end = len(whole.rstrip())
        for cut in [*range(0, end - 60, 211), *range(end - 60, end)]:
            self.run_it(script=whole[:cut] or b"\n")
            self.assertEqual(self.log.read_text(), "", cut)
            self.nothing_happened()

    def test_refuses_with_a_plain_sentence(self) -> None:
        for env, words in (({"FAKE_OS": "FreeBSD"}, "runs FreeBSD"), ({"FAKE_OS": "Linux", "FAKE_UID": "0"}, "without sudo"),
                           ({"FAKE_UID": "0"}, "without sudo"), ({"FAKE_FREE": "50000000"}, "this Mac has 51 GB"),
                           ({"FAKE_XCRUN": "69"}, "accept its licence"), ({"MALUM_DIR": "here"}, "full path"),
                           ({"MALUM_VERSION": "v1.0.0"}, "needs its checksum")):
            code, text = self.run_it(**env)
            self.assertEqual(code, 3, text)
            self.assertIn(words, text)
            self.assertNotIn("line ", text)
            self.nothing_happened()

    def test_linux(self) -> None:
        for cpu in ("aarch64", "x86_64"):
            self.log.write_text("")
            code, text = self.run_it("--dry-run", FAKE_OS="Linux", FAKE_CPU=cpu, FAKE_FREE="3000000")  # 3 GB will do
            self.assertEqual(code, 0, text)
            self.assertIn("malum-install [--dry-run]", text)
            self.assertNotRegex(self.log.read_text(), "(?m)^(sudo|apt-get|xcode-select|xcrun|sysctl)")

    def test_linux_gets_the_missing_packages(self) -> None:
        env = {"FAKE_OS": "Linux", "FAKE_MISSING": "clang liblzfse1", "FAKE_SUDO": "1"}
        code, text = self.run_it(**env)
        self.assertEqual(code, 0, text)
        self.assertIn("needs these packages from your Linux: clang liblzfse1", text)
        self.assertIn("malum-install []", text)
        self.assertIn("\napt-get install -y -q clang liblzfse1\n", self.log.read_text())
        for more, words in (({"FAKE_APT": "100"}, "Raspberry Pi OS from October 2025"), ({"FAKE_SUDO": ""}, "The line that failed"),
                            ({"FAKE_CHECK": "1"}, "check of this computer failed")):
            code, text = self.run_it(**{**env, **more})
            self.assertEqual(code, 3, text)
            self.assertIn(words, text)
            self.assertNotIn("malum-install [", text)

    @unittest.skipUnless(sys.platform.startswith("linux"), "the check is for Linux")
    def test_the_real_check_runs(self) -> None:
        """All other tests have a made-up install_linux.py."""
        r = subprocess.run([sys.executable, str(HERE.parent / "boards/raspberry-pi-5/installer/install_linux.py")],
                           capture_output=True, text=True, cwd="/", timeout=60)
        self.assertEqual((r.returncode, r.stderr), (0, ""))
        self.assertLessEqual(set(r.stdout.split()), {"clang", "liblzfse1", "openssl", "util-linux"})

    def test_linux_and_a_release_with_the_old_folders(self) -> None:
        """main's install.sh installs a pinned release, and v0.3.5 is from before the code moved."""
        self.make_release("malum-xlate/install_linux.py")
        code, text = self.run_it("--help", FAKE_OS="Linux", FAKE_SUDO="1", FAKE_MISSING="clang")
        self.assertEqual(code, 0, text)
        self.assertIn("malum-install [--help]", text)
        self.assertIn("sudo apt-get install -y -q clang", self.log.read_text())

    @unittest.skipIf(shutil.which("apt-get"), "there is an apt-get here")
    def test_linux_without_apt(self) -> None:
        (self.dir / "bin/apt-get").unlink()
        code, text = self.run_it(FAKE_OS="Linux", FAKE_MISSING="clang")
        self.assertEqual(code, 3, text)
        self.assertIn("Debian calls them: clang", text)
        self.assertNotIn("sudo", self.log.read_text())

    def test_the_kinds_of_mac(self) -> None:
        # arm64 is what sysctl says about the processor (an Intel Mac says nothing), cpu what this shell runs as.
        for arm64, cpu, intel, native in (("1", "arm64", False, False), ("1", "x86_64", False, True),
                                          (" ", "x86_64", True, False)):
            self.log.write_text("")
            code, text = self.run_it("--dry-run", FAKE_ARM=arm64, FAKE_CPU=cpu)
            self.assertEqual(code, 0, text)
            self.assertIn("malum-install [--dry-run]", text)
            self.assertEqual("Intel processor" in text, intel, text)
            self.assertEqual("arch -arm64 " in self.log.read_text(), native, cpu)

    def test_before_the_release(self) -> None:
        text = release_source.PINS.sub(lambda m: f"{m.group(1)}{VERSION}\n{m.group(3)}", self.script.read_text())
        code, said = self.run_it(script=text.encode())
        self.assertEqual(code, 3)
        self.assertIn("isn't released yet", said)
        self.nothing_happened()

    def test_leaves_a_folder_of_someone_else_alone(self) -> None:
        self.malum.mkdir()
        (self.malum / "photos").write_text("mine")
        code, text = self.run_it()
        self.assertEqual(code, 3)
        self.assertIn("isn't from this installer", text)
        self.assertEqual([p.name for p in self.malum.iterdir()], ["photos"])

    def test_a_bad_download_leaves_nothing_behind(self) -> None:
        for env, words in (({"FAKE_CURL": "18", "FAKE_CUT": "50"}, "didn't work"), ({"FAKE_CUT": "50"}, "isn't the file"),
                           ({"MALUM_VERSION": VERSION, "MALUM_SHA256": "0" * 64}, "isn't the file")):
            code, text = self.run_it(**env)
            self.assertEqual(code, 3, text)
            self.assertIn(words, text)
            self.assertNotIn("malum-install [", text)
            self.assertEqual(sorted(p.name for p in self.malum.iterdir()), [".malum", "cache"])
        self.assertEqual(self.run_it()[0], 0)

    def test_waits_for_the_command_line_tools(self) -> None:
        tools = Path(self.env["FAKE_TOOLS"])
        tools.rename(f"{tools}.later")
        tools.mkdir()
        code, text = self.run_it()
        self.assertEqual(code, 0, text)
        self.assertIn("click Install", text)
        self.assertIn("hidden behind this one", text)
        self.assertIn("are ready", text)
        self.assertEqual(self.log.read_text().count("xcode-select --install"), 1)
        self.assertIn("malum-install []", text)


class TestReleaseSource(unittest.TestCase):
    def test_pins(self) -> None:
        version, sha = release_source.pinned(SCRIPT.read_text())
        self.assertRegex(version, r"^v\d+\.\d+\.\d+$")
        self.assertRegex(sha, r"^([0-9a-f]{64})?$")
        with tempfile.TemporaryDirectory() as tmp:
            archive, script = Path(tmp) / "malum-v1.2.3.tar.gz", Path(tmp) / "install.sh"
            archive.write_bytes(b"x")
            script.write_text(SCRIPT.read_text())
            release_source.pin("v1.2.3", archive, script)
            self.assertEqual(release_source.pinned(script.read_text()), ("v1.2.3", hashlib.sha256(b"x").hexdigest()))
            self.assertEqual(len(script.read_text().splitlines()), len(SCRIPT.read_text().splitlines()))
            with self.assertRaises(SystemExit):
                release_source.pin("v1.2.4", archive, script)

    def test_the_archive_is_repeatable_and_knows_its_commit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            for name in release_source.NEEDED:
                (repo / name).parent.mkdir(parents=True, exist_ok=True)
                (repo / name).write_text("$Format:%H$\n")
            (repo / ".gitattributes").write_text("boards/raspberry-pi-5/installer/COMMIT export-subst\n")
            git = ["git", "-C", str(repo), "-c", "user.name=a", "-c", "user.email=a@b"]
            subprocess.run(textwrap.dedent("""\
                git init -q .; git add -A; git -c user.name=a -c user.email=a@b commit -q -m x; git tag v1.0.0
                """), shell=True, cwd=repo, check=True)
            commit = subprocess.run([*git, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
            old, release_source.ROOT = release_source.ROOT, repo
            self.addCleanup(setattr, release_source, "ROOT", old)
            one = release_source.make("v1.0.0", Path(tmp) / "one").read_bytes()
            two = release_source.make("v1.0.0", Path(tmp) / "two").read_bytes()
            self.assertEqual(one, two)
            with tarfile.open(fileobj=io.BytesIO(one)) as tar:
                self.assertEqual(tar.extractfile("malum-v1.0.0/boards/raspberry-pi-5/installer/COMMIT").read().decode().strip(), commit)


if __name__ == "__main__":
    unittest.main()
