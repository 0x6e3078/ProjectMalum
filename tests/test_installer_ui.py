#!/usr/bin/env python3
"""The screens of malum-install: what they show, when they're used, and that they change nothing but the output.

MALUM_UPDATE_SCREENS=1 rewrites installer_screens.txt, the expected screens. Look at the diff before committing it.
"""
from __future__ import annotations

import codecs
import contextlib
import hashlib
import io
import json
import os
import pty
import random
import re
import select
import signal
import struct
import sys
import tempfile
import textwrap
import time
import unittest
import uuid
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_install_cli as cli  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive as drv  # noqa: E402
import install_events as events  # noqa: E402
import install_linux  # noqa: E402
import install_media as media  # noqa: E402
import installer_mascot as mascot  # noqa: E402
import installer_ui as ui  # noqa: E402
import malum_install as mi  # noqa: E402

HERE = Path(__file__).resolve().parent
EXPECTED = HERE / "installer_screens.txt"
DRIVE = drv.Drive("disk4", 500_107_862_016, "Samsung T7 Shield", "USB", ("EFI", "Holiday photos"), "f" * 16)
BLOCKS = "\u2580\u2584\u2588"
GB = 10 ** 9


class Run:
    """One Screen with a fake clock, a made-up drive and a cache in a temporary folder."""

    def __init__(self, folder: Path, size=(80, 24), speak=False, options=(), drive=DRIVE, reuse=None) -> None:
        self.time, self.out = 0.0, io.StringIO()
        target = ["--disk", drive.name] if drive else ["--out", str(folder / "malum.img")]
        self.args = mi.build_parser().parse_args(["--account", "cam", "--hostname", "malum", *target, *options])
        self.args.cache, self.args.build_kernel = folder / "cache", True
        self.screen = ui.Screen(self.args, out=self.out, env={"COLORTERM": "truecolor", "SSH_TTY": "x"}, speak=speak,
                                clock=lambda: self.time, size_of=lambda: size)
        self.screen.go_live = lambda log: None  # no thread: the test draws
        self.plan = mi.Plan()
        self.plan.drive, self.plan.fetch_plugin, self.plan.reuse = drive, True, reuse
        self.plan.image = folder / "cache/work/disk4.img" if drive else folder / "malum.img"
        self.plan.size = drive.size if drive else 29 << 30

    def show(self) -> None:
        self.screen.plan(self.args, self.plan, "build")

    def to(self, step: str) -> None:
        """Run up to the middle of this step."""
        s = self.screen
        if not s.steps:
            self.show()
        for key in [x.key for x in s.steps]:
            if key != "verify":
                s.start(key, f"Starting {key}")
            self.time += 60
            if key == "write":
                s.info("write", "Writing 18.1 GB to disk4")
            if key == step:
                total = {"ipsw": media.IPSW_BYTES, "metal": 19747562}.get(key, 18 * GB)
                label = {"ipsw": "Downloading the IPSW", "write": "Writing", "verify": "Verifying"}.get(key)
                if label:
                    s.progress(key, total // 3, total, label, 75e6)
                return
            if key not in ("write", "verify"):
                s.done(key, f"Finished {key}")
            elif key == "write":
                s.progress("write", 18 * GB, 18 * GB, "Writing")

    def take(self) -> str:
        text = self.out.getvalue()
        self.out.seek(0)
        self.out.truncate(0)
        return text


def words(text: str) -> str:
    """Without colours and logo; the log's name holds the time of day."""
    text = re.sub(r"\d{8}T\d{6}Z", "<time>", re.sub(r"\r?\x1b\[[0-9;]*[A-Za-z]", "", text))
    return "\n".join(line.rstrip() for line in text.splitlines()) + "\n"


class Folder(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name).resolve()
        old = os.getcwd()
        os.chdir(self.dir)
        self.addCleanup(os.chdir, old)

    def run_of(self, *args, **kw) -> Run:
        run = Run(self.dir, *args, **kw)
        self.addCleanup(lambda: run.screen.log.out.close())
        return run


class TestMascot(unittest.TestCase):
    def test_is_the_logo_of_the_readme(self) -> None:
        svg = (HERE.parent / "docs/assets/logo/malum-icon.svg").read_text()
        grid = [["."] * 18 for _ in range(24)]
        names = {"#%02X%02X%02X" % rgb: letter for letter, rgb in mascot.INK.items()}
        for x, y, w, h, fill in re.findall(r'<rect x="(\d+)" y="(\d+)" width="(\d+)" height="([\d.]+)" fill="(#\w+)"', svg):
            for row in range(round(float(h) / 10)):
                for col in range(int(w) // 10):
                    grid[int(y) // 10 - 1 + row][int(x) // 10 - 4 + col] = names[fill]
        self.assertEqual(mascot.LOGO, ["".join(row) for row in grid])
        self.assertEqual(["".join(row) for row in mascot.figure()], mascot.LOGO)

    def test_only_the_face_changes(self) -> None:
        """In every pose the body is the logo's: outside the dark screen only leaf and feet may differ."""
        plain = [row.replace("w", "d") for row in mascot.LOGO]
        looks = [(x, y) for x in range(-2, 3) for y in (-1, 0, 1)]
        for look in looks:
            for eyes in mascot.EYES:
                for mouth in mascot.MOUTH:
                    if mouth == "yawn" and look[1] == 1:
                        continue
                    for worried in (False, True) if look[1] == 0 else (False,):
                        grid = ["".join(row) for row in mascot.figure(look, eyes, mouth, worried=worried)]
                        self.assertEqual([row.replace("w", "d") for row in grid], plain, (look, eyes, mouth))
        for grid in (mascot.figure(foot=1), mascot.figure(foot=2)):
            self.assertEqual(["".join(row) for row in grid][:23], mascot.LOGO[:23])
        for grid in (mascot.figure(leaf=1), mascot.figure(leaf=-1)):
            self.assertEqual(["".join(row) for row in grid][2:], mascot.LOGO[2:])

    def test_draws_itself_from_the_feet(self) -> None:
        before = 0
        for part in range(101):
            blocks = {(x, y) for y, row in enumerate(mascot.drawing(part / 100)) for x, c in enumerate(row) if c != "."}
            self.assertGreaterEqual(len(blocks), before)
            before = len(blocks)
            if 20 < part < 50:
                self.assertTrue(all(y > 8 for _, y in blocks))
        self.assertEqual(["".join(row) for row in mascot.drawing(1)], mascot.LOGO)
        self.assertFalse(before != sum(c != "." for row in mascot.LOGO for c in row))

    @staticmethod
    def pile(worker, grid: list) -> set:
        """The places of the pile that are filled."""
        found = set()
        for i in range(mascot.PILE):
            x, y = worker.place(i)
            if all(grid[py][px] != "." for px in (x, x + 1) for py in (y, y + 1)):
                found.add(i)
        return found

    def film(self, kind: str, seconds: float, seed: int = 1, moves: bool = True, start: float = 0.0) -> tuple:
        """A step that takes this long, at eight pictures a second: (worker, [(part, grid)])."""
        worker, seen = mascot.Worker(seed), []
        for i in range(int(seconds * 8) + 1):
            part = None if kind == "kernel" else start + (1 - start) * i / (seconds * 8)
            grid = worker.grid(1000 + i / 8, kind, part, 8, kind, moves)
            self.assertEqual((len(grid), {len(row) for row in grid}), (mascot.HIGH, {mascot.STAGE}))
            self.assertLessEqual({c for row in grid for c in row}, set(".rgdwys"))
            seen.append((part, grid))
        return worker, seen

    def test_the_pile_is_the_progress(self) -> None:
        """Whatever it does with a block: the pile is what is done, apart from the one block on its way."""
        for kind in mascot.ARRIVE:
            for seed in range(4):
                worker, seen = self.film(kind, 300, seed)
                late = 0
                for part, grid in seen:
                    count = min(mascot.PILE, int(mascot.PILE * part + 1e-9))
                    full = self.pile(worker, grid)
                    self.assertLessEqual(len(full - set(range(count))), 1, (kind, part))  # one may fly past
                    late = late + 1 if set(range(count)) - full else 0
                    if not {"steady"} & {f for _, f in worker.played}:
                        self.assertLessEqual(len(set(range(count)) - full), 1, (kind, part))
                    self.assertLess(late, 10 * 8, (kind, part))
                for i in range(80):
                    grid = worker.grid(1301 + i / 8, kind, 1.0, 8, kind)
                self.assertEqual(self.pile(worker, grid), set(range(mascot.PILE)))

    def test_scenes_do_not_repeat(self) -> None:
        worker, _ = self.film("write", 600, 3)
        names = [name for _, name in worker.played]
        arrive = [n for n in names if n in {f.__name__ for f in mascot.ARRIVE["write"]}]
        between = [n for n in names if n in {f.__name__ for f in mascot.BETWEEN["write"]}]
        self.assertEqual(set(arrive), {f.__name__ for f in mascot.ARRIVE["write"]})
        self.assertEqual(set(between), {f.__name__ for f in mascot.BETWEEN["write"]})
        for row in (arrive, between):
            for i in range(len(row) - 3):
                self.assertEqual(len(set(row[i:i + 4])), 4, row)
        self.assertEqual(names.count("cheer"), 3)
        gaps = [b - a for (a, _), (b, _) in zip(worker.played, worker.played[1:])]
        self.assertGreater(sum(gaps) / len(gaps), 5)
        self.assertLess(max(gaps), 15)

    def test_a_step_may_end_in_the_middle_of_a_scene(self) -> None:
        """v0.3.1: a block still on its way when the step ended, and the picture stopped for good."""
        kinds = [*mascot.BETWEEN]
        for seed in range(60):
            chance = random.Random(seed)
            worker, now = mascot.Worker(seed), 1000.0
            for step in range(12):
                kind = chance.choice(kinds)
                start, seconds = now, chance.choice((0.3, 2, 12))
                while now < start + seconds:
                    part = chance.choice(((now - start) / seconds, 1.0)) if now > start + seconds - 1 else 0.9
                    worker.grid(now, f"{kind}{step}", part, chance.randrange(12), kind)
                    now += 0.125
                worker.grid(now, f"{kind}{step}", 1.0, 5, kind)

    def test_the_same_seed_plays_the_same(self) -> None:
        one, two, other = (self.film("download", 120, seed)[0].played for seed in (5, 5, 6))
        self.assertEqual(one, two)
        self.assertNotEqual(one, other)

    def test_yawns_only_after_a_while(self) -> None:
        times = [t for seed in range(3) for t, name in self.film("download", 1500, seed)[0].played if name == "yawn"]
        self.assertTrue(times)
        self.assertGreater(min(times), 1000 + mascot.TIRED)

    def test_every_step_is_calm_without_motion(self) -> None:
        """Reduce Motion: the face stands still, and only the pile grows."""
        for kind in mascot.BETWEEN:
            worker, seen = self.film(kind, 60, moves=False)
            self.assertEqual(worker.played, [])
            self.assertEqual(len({str([row[:18] for row in grid[6:]]) for _, grid in seen[:-1]}), 1, kind)
            self.assertLessEqual(len({str(grid) for _, grid in seen}), mascot.PILE + 1, kind)

    def test_what_was_read_back_is_green(self) -> None:
        worker, seen = self.film("check", 60)
        for part, grid in seen[8:]:
            done = int(mascot.PILE * part)
            for i in range(done - 4):
                x, y = worker.place(i)
                self.assertEqual(grid[y][x], "g", (part, i))

    def test_a_step_that_starts_in_the_middle_or_jumps(self) -> None:
        worker, seen = self.film("write", 60, start=0.7)
        self.assertGreaterEqual(len(self.pile(worker, seen[0][1])), 16)
        worker.grid(2000, "write", 0.1, 8, "write")
        for i, part in enumerate((0.1, 0.9, 0.3, 1.0)):  # a drive that was fast, or a second try
            grid = worker.grid(2010 + i * 20, "write", part, 8, "write")
        self.assertEqual(len(self.pile(worker, grid)), mascot.PILE)

    def test_writes_only_what_differs(self) -> None:
        for truecolor in (True, False):
            paint = ui.Paint(truecolor)
            for old, new in ((mascot.figure(), mascot.figure(eyes="closed")), (mascot.figure(), mascot.figure((2, 1))),
                             (mascot.drawing(0.4), mascot.drawing(0.5))):
                a, b = paint.cells(old), paint.cells(new)
                for x, y in zip(a, b):
                    t = Terminal()
                    t.feed(ui.SGR.sub("", paint.line(x)) + "\r" + ui.SGR.sub("", mascot.changes(paint, x, y)))
                    self.assertEqual(t.lines[0], "".join(char for _, char in y))
                    self.assertEqual(mascot.changes(paint, y, y), "")
            blink = [mascot.changes(paint, x, y) for x, y in zip(paint.cells(mascot.figure()),
                                                                paint.cells(mascot.figure(eyes="closed")))]
            self.assertLess(sum(map(len, blink)), 500)
            self.assertNotIn(";2;" if not truecolor else ";5;", "".join(paint.picture(mascot.figure())))


class TestWhenUsed(unittest.TestCase):
    def test_only_for_a_person_at_a_terminal(self) -> None:
        tty = SimpleNamespace(isatty=lambda: True, encoding="UTF-8")
        env = {"TERM": "xterm-256color"}

        def used(argv=(), env=env, **streams) -> bool:
            with mock.patch.multiple(sys, **{"stdin": tty, "stdout": tty, "stderr": tty, **streams}):
                return ui.wanted(mi.build_parser().parse_args(list(argv)), env)

        self.assertTrue(used())
        self.assertTrue(used(["--disk", "disk4"]))
        for argv in (["--plain"], ["--json"], ["--non-interactive"], ["--dry-run"], ["doctor"], ["list-drives"],
                     ["clean"], ["--clean"], ["--list-drives"]):
            self.assertFalse(used(argv), argv)
        self.assertFalse(used(env={**env, "NO_COLOR": ""}))
        self.assertFalse(used(env={"TERM": "dumb"}))
        self.assertFalse(used(env={}))
        for name in ("stdin", "stdout", "stderr"):
            self.assertFalse(used(**{name: SimpleNamespace(isatty=lambda: False, encoding="UTF-8")}), name)
        self.assertFalse(used(stdout=SimpleNamespace(isatty=lambda: True, encoding="US-ASCII")))


class TestScreens(Folder):
    def all_screens(self) -> dict:
        found = {}

        def keep(name: str, run: Run) -> None:
            found[name] = words(run.take())

        run = self.run_of()
        run.screen.welcome()
        ok = [{"name": n, "status": "ok", "message": "", "data": {"free": 212e9}}
              for n in ("host", "tools", "space", "network")]
        with mock.patch.object(ui.sys, "platform", "darwin"), \
                mock.patch.dict(os.environ, {"__CFBundleIdentifier": "com.apple.Terminal"}, clear=True):
            run.screen.check_computer(lambda quiet: quiet.result(0, "", checks=ok))
        keep("welcome", run)
        with mock.patch.object(drv, "drives", return_value=([DRIVE], [("disk0", "internal disk")])), \
                mock.patch.object(sys, "stdin", io.StringIO("1\n")):
            run.screen.choose_drive([])
        keep("drive", run)
        for name, size, speak in (("plan", (80, 24), False), ("plan narrow", (56, 24), False),
                                  ("plan VoiceOver", (80, 24), True)):
            run = self.run_of(size=size, speak=speak)
            run.show()
            run.screen.erase_box(DRIVE)
            keep(name, run)
        for step in ("ipsw", "build", "write", "verify"):
            run = self.run_of()
            run.to(step)
            run.take()
            run.screen.shown = []  # so that all of it is written
            run.screen.draw()
            keep(f"progress {step}", run)
        run = self.run_of(size=(60, 20))
        run.to("write")
        keep("progress narrow", run)
        run = self.run_of(speak=True)
        run.to("verify")
        run.screen.done("write", "Wrote it", verified=True)
        run.screen.result(0, "Done")
        keep("whole run VoiceOver", run)
        run = self.run_of()
        run.to("verify")
        run.screen.done("write", "Wrote it", verified=True)
        run.take()
        with mock.patch.multiple(ui.Screen, downloads=lambda self: 42.8e9,
                                 cleaner=lambda self: "~/Malum/v0.3.4/malum-install --clean all"):
            run.screen.result(0, "Done")
        keep("finished", run)
        for name, step, env in (("refused by macOS", None, {"__CFBundleIdentifier": "com.apple.Terminal"}),
                                ("refused while writing", "write", {"__CFBundleIdentifier": "com.mitchellh.ghostty"}),
                                ("refused, app not known", None, {})):
            run = self.run_of()
            if step:
                run.to(step)
                run.screen.disk = "untouched"
                run.screen.failed("write", "install_drive: [Errno 1] Operation not permitted: '/dev/rdisk4'")
                run.take()
            with mock.patch.dict(os.environ, env, clear=True), \
                    mock.patch.object(drv, "refusal", return_value="Operation not permitted"):
                try:
                    drv.check_access("disk4")
                except events.InstallError as error:
                    run.screen.result(error.code, str(error), error.hint)
            keep(name, run)
        run = self.run_of()
        with mock.patch.dict(os.environ, {"__CFBundleIdentifier": "com.googlecode.iterm2"}, clear=True):
            note = drv.question_note()
            run.screen.before_question(note)
            run.screen.before_question(note)
        self.assertEqual(run.take().count("whether iTerm may"), 1)
        run = self.run_of(drive=None)
        run.to("hash")
        run.screen.done("hash", "Hashed")
        run.take()
        run.screen.result(0, "Done")
        keep("finished image", run)
        return found

    def test_screens(self) -> None:
        # The reference screens are for a separate computer. The Pi's shutdown advice is tested below.
        with mock.patch.object(ui, "on_pi", return_value=False):
            found = self.all_screens()
        text = "".join(f"===== {name} =====\n{body}" for name, body in found.items()).rstrip("\n") + "\n"
        if os.environ.get("MALUM_UPDATE_SCREENS") == "1":
            EXPECTED.write_text(text, encoding="utf-8")
        self.maxDiff = None
        self.assertEqual(text, EXPECTED.read_text(encoding="utf-8"))
        for name, body in found.items():
            lines = body.splitlines()
            limit = 56 if name == "plan narrow" else 60 if name == "progress narrow" else 80
            self.assertLess(max(map(len, lines)), limit, name)
            if "whole" not in name and "narrow" not in name:
                self.assertLessEqual(len(lines), 24, name)
            if "VoiceOver" in name or "narrow" in name:
                self.assertFalse(set(BLOCKS) & set(body), name)
            allowed = set(BLOCKS + "\u2594\u2713\u203a\u00b7\u250f\u2501\u2513\u2503\u2517\u251b")
            self.assertFalse({c for c in body if ord(c) > 126} - allowed, name)

    def test_no_redraw_without_the_picture(self) -> None:
        run = self.run_of(speak=True)
        run.to("verify")
        self.assertNotRegex(run.take(), r"\x1b\[\d*[AJKH]|\r")

    def test_an_error_in_every_phase(self) -> None:
        for step in ("ipsw", "metal", "kernel", "images", "boot", "build", "write", "verify"):
            with self.subTest(step):
                run = self.run_of()
                run.to(step)
                run.take()
                log = self.dir / "cache/logs/x-build.log"
                run.screen.result(events.BUILD, f"it broke (exit 1). Last lines of {log}:\nsecret detail\nmore", "fix it")
                text = words(run.take())
                self.assertIn(ui.TROUBLE[step][0], text)
                self.assertRegex(text, r"\n +[\u2580\u2584\u2588 ]+    It broke \(exit 1\)\.\n")
                self.assertNotIn("secret detail", text)
                self.assertIn("cache/logs/x-build.log", text)
                self.assertIn("Run the same command again.", text)
                self.assertIn("is erased and not finished" if step in ("write", "verify") else "wasn't touched",
                              " ".join(text.split()))
                self.assertLessEqual(max(map(len, text.splitlines())), 79)

    def test_errors_before_the_work(self) -> None:
        for error, title, detail in (
                (mi.usage("bad size", "--size 64g"), "One thing is missing", "--size 64g"),
                (events.InstallError("5 GB free in /x", events.PREFLIGHT), "isn't ready yet", "5 GB free in /x."),
                (events.InstallError("disk0 can't be used: internal disk", events.REFUSED), "to be safe", "internal"),
                (events.InstallError("cancelled. Nothing was changed", events.REFUSED), "Cancelled", "nothing was")):
            run = self.run_of()
            run.screen.result(error.code, str(error), error.hint)
            text = words(run.take())
            self.assertIn(title, text)
            self.assertIn(detail, text)
            self.assertIn("No drive was touched", text)

    def answers(self, run: Run, text: str):
        """The answers of a person at the questions."""
        return mock.patch.object(sys, "stdin", io.StringIO(text))

    def test_choosing_a_drive(self) -> None:
        run = self.run_of()
        run.args.disk = None
        small = [("disk0", "internal disk"), ("disk5", "smaller than 32 GB"), ("disk6", "read-only")]
        with mock.patch.object(drv, "drives", side_effect=[([], small), ([], small), ([DRIVE], small), ([DRIVE], small)]), \
                self.answers(run, "\n\ndisk5\ndisk4\n"):
            run.screen.choose_drive([])
        self.assertEqual(run.args.disk, "disk4")
        text = " ".join(words(run.take()).split())
        self.assertIn("disk0 (built into this computer); disk5 (too small, it has to be 32 GB or more); disk6 (read-only)",
                      text)
        self.assertEqual((text.count("Connect the SD card for the Pi now"), text.count("Still no drive to write to")), (1, 1))
        self.assertEqual(text.count("That isn't one of the choices."), 1)
        for reason in run.screen.WHY_NOT:  # the reasons are install_drive's
            self.assertIn(f'"{reason}"', Path(drv.__file__).read_text())

    def test_the_questions_suggest_nothing_personal(self) -> None:
        home = self.dir / "home"
        (home / ".ssh").mkdir(parents=True)
        (home / ".ssh/id_ed25519.pub").write_text("ssh-ed25519 AAAA firstname@macbook\n")
        run = self.run_of()
        run.args.account = run.args.hostname = None
        with mock.patch.dict(os.environ, {"HOME": str(home), "USER": "firstname", "LOGNAME": "firstname"}), \
                mock.patch.object(ui.getpass, "getpass", return_value="correct horse"), self.answers(run, "\n\n\ny\n"):
            run.screen.ask_names()
        self.assertEqual((run.args.hostname, run.args.account, run.args.auto_login), ("malum", "malum", False))
        self.assertEqual(run.args.ssh_key, home / ".ssh/id_ed25519.pub")
        self.assertNotIn("firstname", run.take())

    def test_the_plan_says_when_the_password_is_needed(self) -> None:
        run = self.run_of()
        run.show()
        names = [s.key for s in run.screen.steps]
        self.assertIn(f"once, before step {names.index('build') + 1},", " ".join(words(run.take()).split()))
        run = self.run_of(reuse=object())
        run.show()
        names = [s.key for s in run.screen.steps]
        self.assertIn(f"once, before step {names.index('write') + 1},", " ".join(words(run.take()).split()))
        run = self.run_of(drive=None)
        run.screen.plan(run.args, run.plan, "compose")
        self.assertNotIn("password", run.take())

    def test_the_command_to_go_on_is_in_one_piece(self) -> None:
        """With the answers of the guided run."""
        for code, message, step in ((events.MEDIA, "it broke", "ipsw"), (events.INTERRUPTED, "interrupted", "ipsw"),
                                    (events.REFUSED, "cancelled. Nothing was changed", None),
                                    (events.WRITE, drv.NOT_LET + "Terminal open disk4. Most likely. The system says: x", "write")):
            for guided in (True, False):
                run = self.run_of()
                run.screen.guided = guided
                if step:
                    run.to(step)
                run.take()
                with mock.patch.dict(os.environ, {"__CFBundleIdentifier": "com.apple.Terminal"}, clear=True):
                    run.screen.result(code, message)
                text = run.take()
                self.assertEqual(text.count(f"\n  {run.screen.command()}\n"), int(guided), (message, guided))
                self.assertEqual("Run the same command again." in " ".join(words(text).split()), not guided)
        args = mi.build_parser().parse_args(ui.shlex.split(run.screen.command())[1:])
        self.assertEqual((args.disk, args.account, args.hostname), ("disk4", "cam", "malum"))

    def test_a_mistyped_password_is_asked_for_again(self) -> None:
        """Also with the command to go on, which asks for nothing else."""
        run = self.run_of()
        run.args.interactive, run.args.password, run.args.password_file = True, None, None
        typed = ["correct horse", "correct hose", "correct horse", "correct horse"]
        with mock.patch.object(ui.getpass, "getpass", side_effect=typed) as asked, \
                mock.patch.object(events, "CURRENT", run.screen):
            self.assertEqual(mi.read_password(run.args), "correct horse")
        self.assertEqual(asked.call_count, 4)
        self.assertIn("Those two were different. Please try again.", run.take())

    def test_on_the_pi_itself_it_says_to_stop_first(self) -> None:
        model = self.dir / "model"
        self.assertFalse(ui.on_pi(model))
        for name, want in ((b"Raspberry Pi 5 Model B Rev 1.0\0", True), (b"Some other board\0", False)):
            model.write_bytes(name)
            self.assertEqual(ui.on_pi(model), want)
        for here in (True, False):
            run = self.run_of()
            run.to("verify")
            with mock.patch.object(ui, "on_pi", return_value=here):
                run.screen.result(events.OK, "Done.")
            self.assertEqual("shut it down and unplug it before you change the card" in " ".join(run.take().split()), here)

    def test_a_mistyped_confirmation_says_so(self) -> None:
        run = self.run_of()
        run.args.interactive = True
        for typed, want in (("erase disk4", "That wasn't exactly ERASE disk4, with the capital letters. Nothing was changed."),
                            ("", "You didn't confirm, so nothing was changed.")):
            with mock.patch.object(run.screen, "read", return_value=typed), self.assertRaises(events.InstallError) as error:
                mi.confirm_erase(DRIVE, run.args, run.screen)
            self.assertEqual(error.exception.code, events.REFUSED)
            warning, box = words(run.take()).split("\n\n", 1)
            self.assertEqual(" ".join(warning.split()), f"Note: {mi.USB_START}.")
            self.assertTrue(box.startswith("  \u250f"))
            run.screen.result(error.exception.code, str(error.exception))
            text = " ".join(re.sub(f"[{BLOCKS}]", "", words(run.take())).split())
            self.assertIn(want, text)
            self.assertIn("Cancelled", text)

    def test_a_download_that_broke_off_in_words(self) -> None:
        url = "https://updates.cdn-apple.com/2026/x.ipsw"
        for error, want in (
                (f"the download of {url} stopped, and there was no connection for 15 min (curl exit 6). Run the same "
                 "command to resume", "There was no connection to updates.cdn-apple.com for 15 minutes"),
                (f"the download of {url} stopped (curl exit 22, HTTP 403). Run the same command to resume",
                 "The download from updates.cdn-apple.com stopped (curl exit 22, HTTP 403)")):
            self.assertEqual(ui.in_words(error), want)
        run = self.run_of()
        run.to("ipsw")
        run.take()
        run.screen.result(events.MEDIA, f"the download of {url} stopped, and there was no connection for 15 min (curl exit "
                          "6). Run the same command to resume")
        text = " ".join(re.sub(f"[{BLOCKS}]", "", words(run.take())).split())
        for part in ("There was no connection to updates.cdn-apple.com for 15 minutes.", "wasn't touched",
                     "The download continues where it stopped."):
            self.assertIn(part, text)

    def test_the_end_says_how_to_delete_the_downloads(self) -> None:
        for folder in ("ipsw", "images", "work"):
            (self.dir / "cache" / folder).mkdir(parents=True)
            (self.dir / "cache" / folder / "x").write_bytes(b"x" * 100000)
        run = self.run_of()
        run.to("verify")
        blocks = (self.dir / "cache/ipsw/x").stat().st_blocks * 512
        self.assertEqual(run.screen.downloads(), 2 * blocks)
        run.screen.result(0, "Done")
        self.assertNotIn("--clean", run.take())  # next to nothing is there
        run = self.run_of()
        run.to("verify")
        run.take()
        with mock.patch.object(run.screen, "downloads", return_value=43e9):
            run.screen.result(0, "Done")
        line = next(x.strip() for x in run.take().splitlines() if "--clean" in x)
        args = mi.build_parser().parse_args(line.split()[1:])
        self.assertEqual((args.command, args.clean, args.disk, args.out), ("install", "all", None, None))
        self.assertEqual(args.cache.expanduser(), run.args.cache)  # it's ~/... if it's in the home folder

    def test_system_errors_in_words(self) -> None:
        self.assertIn("unplugged", ui.in_words("install_drive: [Errno 6] Device not configured: '/dev/rdisk4'"))
        self.assertIn("no space left", ui.in_words("[Errno 28] No space left on device").lower())
        self.assertEqual(ui.in_words("install_drive: read-back mismatch"), "read-back mismatch")

    def test_ctrl_c_says_what_state_the_drive_is_in(self) -> None:
        for step, state in ((None, "No drive was touched"), ("ipsw", "wasn't touched"), ("build", "wasn't touched"),
                            ("write", "erased and not finished"), ("verify", "wasn't checked to the end")):
            run = self.run_of()
            if step:
                run.to(step)
            run.take()
            run.screen.result(events.INTERRUPTED, "interrupted")
            text = " ".join(words(run.take()).split())
            self.assertIn("Stopped", text)
            self.assertIn(state, text, step)

    def test_progress_follows_the_time_and_only_grows(self) -> None:
        """A run whose steps take other times than expected, with a drive that gets slower in the middle."""
        run = self.run_of()
        run.show()
        s, seen = run.screen, []

        def step(key: str, seconds: int, label: str = "", total: int = 0, slow: bool = False) -> None:
            if key != "verify":
                s.start(key, "")
            for second in range(1, seconds + 1):
                run.time += 1
                if label:
                    part = second / seconds
                    s.progress(key, int(total * (part ** 0.5 if slow else part)), total, label)
                seen.append((run.time, s.overall()))
            if key not in ("ipsw", "write"):
                s.done("write" if key == "verify" else key, "")

        step("ipsw", 600, "Downloading the IPSW", media.IPSW_BYTES)
        step("ipsw", 30, "Checking IPSW", media.IPSW_BYTES)
        s.done("ipsw", "")
        for key, seconds in (("metal", 2), ("kernel", 12), ("images", 90), ("boot", 2), ("build", 80)):
            step(key, seconds)
        step("write", 400, "Writing", 18 * GB, slow=True)
        step("verify", 200, "Verifying", 18 * GB)
        parts = [part for _, part in seen]
        self.assertEqual(parts, sorted(parts))
        self.assertLess(parts[-1], 1)
        self.assertEqual(s.overall(), 1.0)
        end = seen[-1][0]
        for now, part in seen:
            self.assertAlmostEqual(part, now / end, delta=0.2, msg=f"after {now} s of {end}")

    def test_the_time_to_go_does_not_jump_up(self) -> None:
        """The steps go as expected, so it only counts down, also in the first seconds of a step."""
        run = self.run_of()
        run.show()
        s, seen = run.screen, []

        def step(key: str, seconds: int, label: str = "", total: int = 1) -> None:
            if label != "Checking IPSW" and key != "verify":
                s.start(key, "")
            for second in range(seconds + 1):
                if label:  # nothing for two seconds, then a slow start
                    s.progress(key, int(total * max(0, second - 2) / (seconds - 2)), total, label)
                seen.append(s.to_go())
                run.time += 1

        step("ipsw", 900, "Downloading the IPSW", media.IPSW_BYTES)
        step("ipsw", 60, "Checking IPSW", media.IPSW_BYTES)
        for key, seconds in (("metal", 5), ("kernel", 30)):
            step(key, seconds)
            s.done(key, "")
        step("images", 120, "Decrypting", int(ui.IMAGES_DATA))
        s.done("images", "")
        step("boot", 5)
        step("build", 100)
        step("write", 240, "Writing", int(ui.IMAGE_DATA))
        step("verify", 240, "Verifying", int(ui.IMAGE_DATA))
        rises = [b - a for a, b in zip(seen, seen[1:]) if b > a]
        self.assertLess(max(rises, default=0), 45)
        self.assertLess(len(rises), 12)

    def test_a_drive_that_gets_slow_shows_up(self) -> None:
        run = self.run_of()
        run.to("write")
        before = run.screen.to_go()
        for i in range(60):
            run.time += 1
            run.screen.progress("write", 6 * GB + i * 1000, 18 * GB, "Writing")
            now = run.screen.to_go()
        self.assertGreater(now, before + 30)

    def test_a_stalled_download_does_not_move_it(self) -> None:
        run = self.run_of()
        run.to("ipsw")
        before = run.screen.overall()
        for _ in range(100):
            run.time += 60
            run.screen.progress("ipsw", media.IPSW_BYTES // 3, media.IPSW_BYTES, "Downloading the IPSW")
        self.assertLess(run.screen.overall(), before + 0.05)

    def test_no_time_to_go_while_a_download_has_brought_nothing(self) -> None:
        for key, label, total in (("metal", "MalumV3DMetal.bundle.tar.gz", 19_000_000),
                                  ("ipsw", "Downloading the IPSW", media.IPSW_BYTES)):
            run = self.run_of()
            run.to(key)
            for second in range(60):
                run.screen.progress(key, total // 4, total, label)
                text = "\n".join(run.screen.frame(100))
                self.assertEqual(("waiting for the download" in text, "to go" in text), (second > 10, second <= 10), second)
                run.time += 1
            run.screen.progress(key, total // 2, total, label)
            text = "\n".join(run.screen.frame(100))
            self.assertNotIn("waiting", text)
            self.assertIn("to go", text)

    def test_a_mistake_in_the_picture_stops_nothing(self) -> None:
        for broken in ((mascot.Worker, "grid"), (ui.Screen, "frame"), (ui.Screen, "working"), (ui.Screen, "now")):
            run = self.run_of()
            run.to("write")
            run.take()
            log = run.screen.log._out = io.StringIO()
            with mock.patch.object(*broken, side_effect=TypeError("missing 1 required positional argument: 'y'")):
                run.screen.draw(False)  # what the clock does
                run.time += 1
                run.screen.start("write", "Starting")  # what the work itself does
                for done in range(1, 41):
                    run.time += 1
                    run.screen.progress("verify", done * GB, 40 * GB, "Verifying")
                    run.screen.draw(False)
            text = run.take()
            self.assertEqual(text.count("The picture had a problem. The installation goes on without it."), 1, broken)
            self.assertIn("Read it back and compare", text)
            self.assertIn("Checking the drive. Don't remove it yet.", text)
            self.assertEqual(text.count("Reading the drive back: "), 0 if broken[1] == "now" else 4, broken)
            self.assertIn("Traceback", log.getvalue())
            run.screen.done("write", "Wrote it", verified=True)
            run.screen.result(0, "Done")
            self.assertIn("eady", run.take())

    def test_only_the_end_says_done(self) -> None:
        run = self.run_of(speak=True)
        run.to("verify")
        text = " ".join(run.take().split())
        self.assertIn("Written, 2 min. Checking the drive next, don't remove it yet. Step", text)
        self.assertEqual(text.count("don't remove it yet"), 1)
        run.screen.done("write", "Wrote it", verified=True)
        text += run.take()
        self.assertNotIn("Done", text)
        run.screen.result(0, "Done")
        self.assertRegex(" ".join(run.take().split()), "disk4|card|drive")
        run = self.run_of(speak=True, drive=None)
        run.to("hash")
        run.screen.done("hash", "Hashed")
        text = " ".join(run.take().split())
        self.assertIn("Checking the image next. Step", text)
        self.assertNotIn("Done", text)
        self.assertNotIn("remove", text)

    def test_a_terminal_that_is_gone_stops_nothing(self) -> None:
        run = self.run_of()
        run.to("write")
        with mock.patch.object(run.screen.stream, "write", side_effect=OSError(5, "Input/output error"), create=True):
            for done in range(1, 41):
                run.time += 1
                run.screen.progress("verify", done * GB, 40 * GB, "Verifying")
                run.screen.draw()

    def test_a_mistake_with_an_event_does_not_reach_the_writer(self) -> None:
        run = self.run_of()
        run.to("write")
        for broken in ("progress", "warning"):
            with mock.patch.object(run.screen, broken, side_effect=TypeError("a mistake")):
                run.screen.raw(json.dumps({"step": "write", "status": broken, "message": "Writing", "done": 1, "total": 2}))
        run.screen.raw('{"step": "write", "status": "progress", "message": "no numbers"}')
        self.assertTrue(run.screen.plainly)

    def test_password_is_nowhere(self) -> None:
        run = self.run_of()
        run.args.password = "correct horse"
        run.screen.guided = True
        run.to("write")
        run.screen.result(events.WRITE, "writing disk4 failed")
        run.screen.log.out.flush()
        self.assertNotIn("horse", run.take() + run.screen.log_path.read_text() + run.screen.command())


# ---- in a real terminal ------------------------------------------------------------------------

class Terminal:
    """Enough of a terminal to know what is on the screen after redraws."""

    def __init__(self) -> None:
        self.lines, self.row, self.col = [""], 0, 0

    def feed(self, text: str) -> None:
        for piece in re.findall(r"\x1b\[[0-9;?]*[A-Za-z]|\r|\n|[^\x1b\r\n]+|\x1b", text):
            if piece == "\r":
                self.col = 0
            elif piece == "\n":
                self.row += 1
                if self.row == len(self.lines):
                    self.lines.append("")
            elif piece.startswith("\x1b["):
                count = int(piece[2:-1]) if piece[2:-1].isdigit() else 0
                if piece.endswith("A"):
                    self.row = max(0, self.row - (count or 1))
                elif piece.endswith("B"):
                    self.row += count or 1
                elif piece.endswith("C"):
                    self.col += count or 1
                elif piece.endswith("H"):  # the installer scrolls a whole window first
                    self.lines, self.row, self.col = [""], 0, 0
                elif piece.endswith("K"):
                    self.lines[self.row] = self.lines[self.row][:self.col]
                elif piece.endswith("J"):
                    self.lines[self.row] = self.lines[self.row][:self.col]
                    del self.lines[self.row + 1:]
            elif piece != "\a":
                line = self.lines[self.row].ljust(self.col)
                self.lines[self.row] = line[:self.col] + piece + line[self.col + len(piece):]
                self.col += len(piece)


def in_terminal(run, answers: list = (), env: dict | None = None, interrupt: str | None = None, size=(24, 80)) -> tuple:
    """run() in a child with its own terminal: (exit code, everything it wrote). answers are (text to wait for, reply)."""
    import fcntl
    import termios
    pid, fd = pty.fork()
    if pid == 0:
        code = 99
        try:
            os.environ.pop("NO_COLOR", None)
            os.environ.update({"TERM": "xterm-256color", "COLORTERM": "truecolor", **(env or {})})
            sys.stdin, sys.stdout, sys.stderr = (open(n, m, encoding="utf-8", closefd=False)
                                                 for n, m in ((0, "r"), (1, "w"), (2, "w")))
            signal.signal(signal.SIGINT, signal.default_int_handler)
            time.sleep(0.2)
            code = run()
            sys.stdout.flush()
        finally:
            os._exit(code)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", *size, 0, 0))
    text, answers, seen, end = "", list(answers), 0, time.monotonic() + 60
    decoder = codecs.getincrementaldecoder("utf-8")("replace")  # a read can end in the middle of a character
    while time.monotonic() < end:
        if not select.select([fd], [], [], 0.2)[0]:
            continue
        try:
            data = os.read(fd, 65536)
        except OSError:
            break
        if not data:
            break
        text += decoder.decode(data)
        plain = ui.SGR.sub("", text)
        if answers and answers[0][0] in plain[seen:]:
            seen = plain.index(answers[0][0], seen) + len(answers[0][0])
            os.write(fd, answers.pop(0)[1].encode())
        if interrupt and interrupt in plain:
            os.write(fd, b"\x03")
            interrupt = None
    else:
        os.kill(pid, signal.SIGKILL)
    code = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) if hasattr(os, "waitstatus_to_exitcode") else \
        os.WEXITSTATUS(os.waitpid(pid, 0)[1])
    os.close(fd)
    return code, text.replace("\r\n", "\n"), answers


WRITER = """
import json, sys, time
a = sys.argv
def tell(step, status, message, **more):
    print(json.dumps(dict(v=1, t=0, step=step, status=status, pct=None, message=message, **more)), flush=True)
image, result = a[a.index("--image") + 1], a[a.index("--result") + 1]
json.dump(a[1:], open(image + ".argv", "w"))
print("noise from a helper", file=sys.stderr, flush=True)
tell("write", "info", "Writing 0.1 GB to sdb")
for i in range(6):
    tell("write", "progress", "Writing", done=i * 20000000, total=100000000)
    time.sleep(0.4)
tell("verify", "progress", "Verifying", done=100000000, total=100000000)
json.dump(dict(disk="sdb", model="Test Stick", size=1, bytes_written=1, verified=True), open(result, "w"))
tell("eject", "info", "sdb is written and synced.")
"""


DIRECT_WRITER = WRITER.split("image, result", 1)[0] + """
spec, result = json.load(open(a[a.index("--result") - 1])), a[a.index("--result") + 1]
tell("macos", "start", "Getting macOS from Apple and writing it")
for i in range(6):
    tell("macos", "progress", "Downloading OS", done=i * 20000000, total=100000000)
    time.sleep(0.4)
tell("macos", "done", "macOS is written")
tell("volumes", "start", "Making the volumes")
tell("volumes", "done", "The volumes are written and read back")
json.dump(dict(spec["receipt"], layout=dict(root_partuuid="X")), open(result, "w"))
"""


class TestTerminal(cli.Contract):
    def setUp(self) -> None:
        super().setUp()
        (self.dir / "writer.py").write_text(WRITER)
        for p in (mock.patch.object(mi, "sudo_prefix", lambda args: [sys.executable, str(self.dir / "writer.py")]),
                  mock.patch.object(ui.Screen, "before_sudo", lambda self, why: None),
                  mock.patch.object(ui, "voiceover", lambda: False),
                  mock.patch.object(ui, "desktop", lambda: False),
                  mock.patch.object(ui, "reduced_motion", lambda: False)):
            p.start()
            self.addCleanup(p.stop)
        self.log = lambda: next((self.cache / "logs").glob("*-install.log")).read_text()

    def cursor_is_back(self, text: str) -> None:
        self.assertGreater(text.rindex("\x1b[?25h"), text.rindex("\x1b[?25l"))

    def argv(self, *extra: str) -> list:
        return ["--base-image", str(self.base), "--boot-from-base", "--cache", str(self.cache), *extra]

    def test_a_whole_run_to_a_drive(self) -> None:
        code, text, left = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")),
                                       [("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "y\n")])
        self.assertEqual((code, left), (0, []), text)
        self.assertIn("THIS DRIVE WILL BE ERASED", text)
        self.assertRegex(ui.SGR.sub("", text), r"Writing the drive: \d+ MB of 100 MB")
        self.assertNotIn("noise from a helper", text)
        self.assertIn("noise from a helper", self.log())
        self.assertIn("Composing sdb.img", self.log())
        self.cursor_is_back(text)
        t = Terminal()
        t.feed(ui.SGR.sub("", text))
        final = "\n".join(t.lines)
        self.assertIn("Your drive is ready", final)
        self.assertNotIn("Installing Malum", final)  # the progress is gone, nothing of it is left behind
        self.assertNotIn("Type ERASE", final)
        self.assertIn("to cancel: ERASE sdb", self.log())  # but the log has it

    def test_the_typed_confirmation_is_as_strict_as_before(self) -> None:
        with mock.patch.object(mi, "compose_flow", side_effect=AssertionError("went too far")):
            for reply in ("\n", "y\n", "yes\n", "ERASE\n", "erase sdb\n", "ERASE sdc\n", "sdb\n", "\x04"):
                code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")), [("Type ERASE sdb", reply)])
                self.assertEqual(code, events.INTERRUPTED if reply == "\x04" else events.REFUSED, reply)
                self.assertRegex(text, "nothing was changed|wasn't touched")
            code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")),
                                        [("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "\n")])
            self.assertEqual(code, events.REFUSED)

    def test_ctrl_c_while_writing(self) -> None:
        code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")),
                                    [("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "y\n")],
                                    interrupt=" MB of 100 MB")
        self.assertEqual(code, events.INTERRUPTED, text)
        self.assertIn("is erased and not finished", " ".join(ui.SGR.sub("", text).split()))
        self.assertTrue(text.rstrip().endswith("again."), text[-300:])  # and nothing is left running
        self.cursor_is_back(text)

    def test_the_terminal_works_after_a_kill(self) -> None:
        def killed() -> int:
            import termios
            parent = os.getpid()
            child = os.fork()
            if child == 0:
                time.sleep(1.5)
                os.kill(parent, signal.SIGTERM)
                os._exit(0)
            before = termios.tcgetattr(0)
            try:
                mi.main(self.argv("--disk", "sdb", "--confirm-erase", "sdb", "--yes"))
            except SystemExit as end:
                ui.atexit._run_exitfuncs()
                return end.code if termios.tcgetattr(0) == before else 1
            return 2

        code, text, _ = in_terminal(killed)
        self.assertEqual(code, 128 + signal.SIGTERM, text)
        self.cursor_is_back(text)

    def test_a_bug_goes_to_the_log(self) -> None:
        with mock.patch.object(mi.compose, "compose", side_effect=ZeroDivisionError("boom")):
            code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb", "--yes")),
                                        [("Type ERASE sdb", "ERASE sdb\n")])
        self.assertEqual(code, events.ERROR)
        self.assertIn("The installer has a bug", text)
        self.assertNotIn("Traceback", text)
        self.assertIn("ZeroDivisionError", self.log())
        self.cursor_is_back(text)

    def guided(self, answers: list, interrupt: str | None = None) -> tuple:
        """./malum-install alone on Linux; the downloads, the kernel and linux_build.py are made up."""
        (self.dir / "writer.py").write_text(DIRECT_WRITER)

        def kernel(args, rep, p, ipsw, out) -> None:
            p.kernel = {"sha256": "k" * 64, "boot_args": args.boot_args}

        with contextlib.ExitStack() as stack:
            for p in (mock.patch.dict(os.environ, {"HOME": str(self.dir)}),
                      mock.patch.object(mi, "DEFAULT_CACHE", self.cache),
                      mock.patch.object(media, "reachable", lambda url: None),
                      mock.patch.object(media, "fetch_plugin", lambda folder: self.dir),
                      mock.patch.object(mi, "make_kernel", kernel),
                      mock.patch.object(mi, "stage", lambda args, rep, p, work: {"format": 1}),
                      mock.patch.object(install_linux, "missing_tools", lambda drive=True: []),
                      mock.patch.object(install_linux.platform, "system", lambda: "Linux"),
                      mock.patch.object(sys, "platform", "linux"),
                      mock.patch.object(install_linux, "fetch_parts", lambda args, rep: self.dir / "parts"),
                      mock.patch.object(install_linux, "SPACE_CACHE", 1)):
                stack.enter_context(p)
            return in_terminal(lambda: mi.main([]), answers, interrupt=interrupt)

    ANSWERS = [("Press Return", "\n"), ("Drive number", "9\n"), ("Drive number", "1\n"),
               ("Name of the computer", "\n"), ("Account name", "cam\n"), ("see it)", "correct horse\n"),
               ("same again", "correct horse\n"), ("Sign in by itself", "n\n"),
               ("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "y\n")]

    def test_guided(self) -> None:
        code, text, left = self.guided(self.ANSWERS)
        self.assertEqual((code, left), (0, []), text)
        plain = ui.SGR.sub("", text)
        for part in ("Welcome to Malum", "This computer is supported", "The tools it needs are installed", "The plan",
                     "Put macOS 27.2.1 on the drive", "Make the volumes", "Your drive is ready"):
            self.assertIn(part, plain)
        said = " ".join(plain.split())
        self.assertRegex(said, r"asks for your password on it once, before step \d+, and waits")
        self.assertNotRegex(said, "[Tt]his Mac|the Mac|Mac password|System Settings")
        self.assertNotIn("correct horse", text + self.log())
        self.assertIn("--disk sdb --hostname malum --account cam", self.log().split("without questions:")[1])

    def test_guided_and_stopped(self) -> None:
        code, text, _ = self.guided(self.ANSWERS, interrupt=" MB of 100 MB")
        self.assertEqual(code, events.INTERRUPTED, text)
        said = " ".join(ui.SGR.sub("", text).split())
        self.assertIn("is erased and not finished", said)
        self.assertIn("--disk sdb", said[said.index("not finished"):])
        self.cursor_is_back(text)

    def test_the_welcome_draws_itself(self) -> None:
        def welcome() -> int:
            args = mi.build_parser().parse_args([])
            began = time.monotonic()
            ui.Screen(args).welcome()
            print(f"took {time.monotonic() - began:.2f}")
            return 0 if sys.stdin.readline() == "after\n" else 1

        moved = {}
        for name, answers, env, still in (("whole", [("took", "after\n")], {}, False),
                                          ("ssh", [("took", "after\n")], {"SSH_CONNECTION": "1.2.3.4 5 6.7.8.9 22"}, False),
                                          ("skipped", [("Ctrl-C stops", " "), ("took", "after\n")], {}, False),
                                          ("reduced", [("took", "after\n")], {}, True)):
            with mock.patch.object(ui, "reduced_motion", lambda still=still: still):
                code, text, left = in_terminal(welcome, answers, env)
            self.assertEqual((code, left), (0, []), text)
            t = Terminal()
            t.feed(ui.SGR.sub("", text))
            screen = "\n".join(t.lines)
            for line in ui.Paint(True).picture(mascot.figure()):
                self.assertIn(ui.SGR.sub("", line).rstrip(), screen, name)
            self.assertIn("Welcome to Malum", screen)
            moved[name] = len(re.findall(r"\x1b\[\d+A", text))
            seconds = float(re.search(r"took ([\d.]+)", text).group(1))
            self.assertLess(seconds, 3 if name in ("whole", "ssh") else 0.6)
            self.assertLess(len(text), 20000)
        self.assertGreater(moved["whole"], 12)
        self.assertGreater(moved["ssh"], 12)
        self.assertLess(moved["skipped"], 26)
        self.assertEqual(moved["reduced"], 0)

    def test_plain_text_when_asked(self) -> None:
        shown = []
        for extra, env in ((["--plain"], {}), ([], {"NO_COLOR": "1"}), ([], {"TERM": "dumb"})):
            out = self.dir / "same.img"
            code, text, _ = in_terminal(lambda: mi.main(self.argv("--out", str(out), "--yes", *extra)), env=env)
            self.assertEqual(code, 0, text)
            self.assertNotIn("\x1b", text)
            self.assertIn("Malum installer on ", text)
            self.assertIn("Disks this run touches: none; output is a file", text)
            shown.append(text)
            mi.remove_image(out)
        self.assertFalse(list((self.cache / "logs").glob("*-install.log")) if (self.cache / "logs").is_dir() else [])


class TestSameImage(cli.Contract):
    """The screens decide nothing: the same image, manifest and helper commands with and without them."""

    def frozen(self, argv: list, answers: list = ()) -> tuple:
        ids = [uuid.UUID(int=i + 1) for i in range(50)]

        def run() -> int:
            with mock.patch.object(uuid, "uuid4", side_effect=ids), \
                    mock.patch.object(mi.time, "gmtime", lambda *a: time.struct_time((2026, 12, 24, 0, 0, 0, 3, 358, 0))), \
                    mock.patch.object(compose.fat32.time, "time", lambda: 1.8e9), \
                    mock.patch.object(ui.Screen, "before_sudo", lambda self, why: None), \
                    mock.patch.object(ui, "voiceover", lambda: False), mock.patch.object(ui, "desktop", lambda: False):
                return mi.main(argv)
        return in_terminal(run, answers)

    def test_same_bytes_from_a_base_image(self) -> None:
        got = {}
        for name, extra in (("plain", ["--plain"]), ("screens", [])):
            out = self.dir / "image.img"
            cache = self.dir / "cache"
            code, text, _ = self.frozen(["--base-image", str(self.base), "--boot-from-base", "--cache", str(cache),
                                         "--out", str(out), "--size", "96m", "--yes", *extra])
            self.assertEqual(code, 0, text)
            self.assertEqual("Your image is ready" in text, name == "screens")
            got[name] = (hashlib.sha256(out.read_bytes()).hexdigest(),
                         json.loads(compose.manifest_path(out).read_text()))
            mi.remove_image(out)
        self.assertEqual(got["plain"], got["screens"])

    def test_same_commands_in_a_mac_build(self) -> None:
        """Everything of a Mac build up to the helpers, which get the same command lines and files."""
        key = self.dir / "key.pub"
        key.write_text("ssh-ed25519 AAAA me\n")
        password = self.dir / "pw"
        password.write_text("correct horse\n")
        record = self.dir / "record.json"

        def logged(cmd, log, rep, step, verbose, tag="", stopped=None) -> int:
            work = self.cache / "work"
            image = Path(cmd[cmd.index("--out") + 1])
            boot = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted((work / "boot").iterdir())}
            private = {p.name: len(p.read_bytes()) for p in sorted(Path(cmd[cmd.index("--account") + 1]).parent.iterdir())}
            record.write_text(json.dumps([re.sub(r"private\.\w+", "private", " ".join(cmd)), boot, private,
                                          (work / "receipt.json").read_text()]))
            image.write_bytes(b"image")
            receipt = json.loads((work / "receipt.json").read_text())
            receipt["layout"] = {"root_partuuid": "X"}
            (work / "receipt.json").write_text(json.dumps(receipt))
            return 0

        def stage(boot, args) -> list:
            boot.mkdir(parents=True, exist_ok=True)
            (boot / "kernel_2712.img").write_bytes(b"kernel")
            return ["kernel_2712.img"]

        def kernel(args, rep, p, ipsw, out) -> None:
            p.kernel = {"sha256": "k" * 64, "boot_args": args.boot_args}

        got = {}
        patches = [mock.patch.object(mi, "check_host", lambda: "27.4"), mock.patch.object(mi, "run_logged", logged),
                   mock.patch.object(drv, "host", return_value="darwin"),
                   mock.patch.object(drv, "drives", return_value=([DRIVE], [])),
                   mock.patch.object(mi.shutil, "disk_usage", lambda p: SimpleNamespace(free=10 ** 12)),
                   mock.patch.object(media, "download_ipsw", lambda cache: cache / "x.ipsw"),
                   mock.patch.object(media, "fetch_plugin", lambda d: d / "MalumV3DMetal.bundle"),
                   mock.patch.object(mi, "bundle_cdhashes", lambda b: list(mi.metal_plugin.CDHASHES)),
                   mock.patch.object(mi, "make_kernel", kernel), mock.patch.object(mi, "stage_boot", stage),
                   mock.patch.object(media, "extract_images", lambda ipsw, d: {"os": "sha"}),
                   mock.patch.object(mi, "stage_radio", lambda k, args: "pinned")]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)
        for name, extra in (("plain", ["--plain"]), ("screens", [])):
            out = self.dir / "mac.img"
            code, text, _ = self.frozen(["--cache", str(self.cache), "--out", str(out), "--size", "29g", "--account",
                                         "cam", "--password-file", str(password), "--auto-login", "--ssh-key",
                                         str(key), "--hostname", "malum", "--yes", *extra])
            self.assertEqual(code, 0, text)
            self.assertNotIn("horse", text)
            got[name] = (json.loads(record.read_text()), json.loads(compose.manifest_path(out).read_text()))
            mi.remove_image(out)
        self.assertEqual(got["plain"], got["screens"])


class TestCalls(Folder):
    """The bell and the notification: waiting for the password, an error, the end."""

    class Tty(io.StringIO):
        def isatty(self) -> bool:
            return True

    def calls(self, run: Run, action, desktop: bool = True, popen=None) -> tuple:
        """(bells, texts of the notifications)"""
        run.screen.stream = run.out = self.Tty()
        with mock.patch.object(ui, "desktop", return_value=desktop), \
                mock.patch.object(ui.subprocess, "Popen", side_effect=popen) as started:
            action()
        for call in started.call_args_list:
            self.assertEqual(call.args[0][:2], ["/usr/bin/osascript", "-e"])
        return run.out.getvalue().count("\a"), [re.fullmatch(r'display notification "([\w .]+)" with title "Malum"',
                                                             c.args[0][2]).group(1) for c in started.call_args_list]

    def test_when(self) -> None:
        def ended(code: int, step: str | None = "write", **kw) -> tuple:
            run = self.run_of(**kw)
            if step:
                run.to(step)
            return self.calls(run, lambda: run.screen.result(code, "x"))
        self.assertEqual(ended(events.OK), (1, ["Your drive is ready."]))
        self.assertEqual(ended(events.OK, "hash", drive=None), (1, ["Your image is ready."]))
        self.assertEqual(ended(events.WRITE), (1, ["The installer stopped with an error."]))
        self.assertEqual(ended(events.INTERRUPTED), (0, []))  # the person pressed Ctrl-C
        self.assertEqual(ended(events.PREFLIGHT, None), (0, []))  # still at the questions

    def test_waiting_for_the_password(self) -> None:
        for needed in (True, False):
            run = self.run_of()
            with mock.patch.object(ui.subprocess, "run", side_effect=lambda argv, **_: SimpleNamespace(
                    returncode=int(needed and argv[1] == "-n"))):
                got = self.calls(run, lambda: run.screen.before_sudo("Why"))
                run.screen.stop.set()
            self.assertEqual(got, (1, ["The installer is waiting for your password."]) if needed else (0, []))

    def test_only_the_bell_or_nothing(self) -> None:
        run = self.run_of()
        self.assertEqual(self.calls(run, lambda: run.screen.call("Hello."), desktop=False), (1, []))
        self.assertEqual(self.calls(run, lambda: run.screen.call("Hello."), popen=OSError("no osascript"))[0], 1)
        run = self.run_of()  # not a terminal
        with mock.patch.object(ui.subprocess, "Popen", side_effect=AssertionError("called")):
            run.screen.call("Hello.")
        self.assertEqual(run.take(), "")

    def test_desktop(self) -> None:
        for platform, env, answer, want in (("darwin", {}, b"Aqua\n", True), ("darwin", {}, b"Background\n", False),
                                            ("darwin", {"SSH_CONNECTION": "x"}, b"Aqua\n", False),
                                            ("linux", {}, b"Aqua\n", False)):
            with mock.patch.object(ui.sys, "platform", platform), \
                    mock.patch.object(ui.subprocess, "run", return_value=SimpleNamespace(stdout=answer)):
                self.assertEqual(ui.desktop(env), want)
        with mock.patch.object(ui.sys, "platform", "darwin"), mock.patch.object(ui.subprocess, "run", side_effect=OSError):
            self.assertFalse(ui.desktop({}))


class TestSudo(Folder):
    def test_asks_only_when_needed(self) -> None:
        log = self.dir / "calls"
        sudo = self.dir / "sudo"
        ask = "-v -p " + ui.SUDO_PROMPT
        for works, want in ((0, ["-n true"]), (1, ["-n true", ask]), (2, ["-n true", ask, ask])):  # 2: too late once
            log.write_text("")
            sudo.write_text(textwrap.dedent(f"""\
                #!/bin/sh
                echo "$*" >> {log}
                [ "$1" = -n ] && exit {works}
                [ {works} = 2 ] && [ $(wc -l < {log}) = 2 ] && exit 1
                exit 0
                """))
            sudo.chmod(0o755)
            run = self.run_of()
            with mock.patch.dict(os.environ, {"PATH": f"{self.dir}:{os.environ['PATH']}"}), \
                    mock.patch.object(sys, "stdin", io.StringIO("\n")):
                run.screen.before_sudo("The next step needs it.")
            self.assertEqual(log.read_text().splitlines(), want)
            text = run.take()
            self.assertEqual("The next step needs it." in text, bool(works))
            self.assertEqual("Nothing is lost" in text, works == 2)
            run.screen.stop.set()

    def test_the_password_is_kept_until_the_end(self) -> None:
        run, calls = self.run_of(), []

        def sudo(argv, **_):
            calls.append(argv)
            return SimpleNamespace(returncode=0)
        run.screen.stop = mock.Mock(wait=mock.Mock(side_effect=[False, False, True]))
        with mock.patch.object(ui.subprocess, "run", sudo):
            run.screen.keep_sudo()
        self.assertEqual(calls, [["sudo", "-n", "-v"]] * 2)
        self.assertEqual(run.screen.stop.wait.call_args.args, (60,))


if __name__ == "__main__":
    with contextlib.suppress(KeyboardInterrupt):
        unittest.main()
