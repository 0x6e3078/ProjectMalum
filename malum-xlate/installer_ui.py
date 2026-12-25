"""The screens of malum-install in a terminal: welcome, questions, plan, progress, errors and the end.

Only what is shown lives here. Screen is an install_events.Reporter: malum_install.py runs the same steps and checks
in the same order with it and with the plain one, which is still used without a terminal, with NO_COLOR, --plain,
--json, --non-interactive and --dry-run. The plain text of a run always goes to the log.

With VoiceOver on, or in a window smaller than 80x24, there is no picture and nothing is redrawn: every step gets a
line when it starts and one when it is done. With Reduce Motion on, the picture stands still.
"""
from __future__ import annotations

import atexit
import errno
import getpass
import io
import os
import re
import select
import shlex
import shutil
import subprocess
import sys
import textwrap
import threading
import time
import traceback
from pathlib import Path

import install_compose as compose
import install_drive
import install_events as events
import install_media as media
import installer_mascot as mascot
import ipsw_stream
import macos_account
import metal_plugin
from installer_mascot import GREEN, RED, Paint

ROOT = Path(__file__).resolve().parent.parent
HOME = "github.com/Cam396/ProjectMalum"
HELP = HOME + "/issues"
IMAGE_DATA = 18.1e9  # what a finished image holds; the build has no byte count of its own
IMAGES_DATA = 17.2e9  # the three decrypted images
CHECK_TIME = 60  # seconds to read the download once
WIDTH, HEIGHT = 80, 24

TEXT_AT = mascot.STAGE + 3  # where the text next to the working mascot starts
TICK = 0.125  # seconds between two pictures of the mascot; the text changes once a second
# The account on the Pi has a password too, so it says whose this is.
SUDO_PROMPT = f"  Your {'Mac password' if sys.platform == 'darwin' else 'password on this computer'} (you won't see it): "
SGR = re.compile(r"\x1b\[[0-9;]*m")


# ---- text ------------------------------------------------------------------------------------

def width(text: str) -> int:
    return len(SGR.sub("", text))


def size(count: float) -> str:
    return f"{count / 1e9:.1f} GB" if count >= 9.95e8 else f"{count / 1e6:.0f} MB"


def drive_size(count: float) -> str:
    return f"{count / 1e12:.1f} TB" if count >= 9.95e11 else f"{count / 1e9:.0f} GB"


def duration(seconds: float) -> str:
    seconds = int(seconds)
    if seconds < 60:
        return f"{seconds} s"
    minutes = round(seconds / 60)
    return f"{minutes} min" if minutes < 60 else f"{minutes // 60} h {minutes % 60:02d} min"


def short_path(path) -> str:
    """The path as the user would type it here: relative to this folder, or with ~."""
    path = Path(path)
    for base, prefix in ((Path.cwd(), ""), (Path.home(), "~/")):
        try:
            return prefix + str(path.relative_to(base))
        except ValueError:
            pass
    return str(path)


def typed(path: Path) -> str:
    """The path for a command line: with ~ if that needs no quotes."""
    try:
        here = "~/" + str(path.relative_to(Path.home()))
    except ValueError:
        here = str(path)
    return here if re.fullmatch(r"[\w./~-]+", here) else shlex.quote(str(path))


def installer() -> str:
    """How to start this malum-install again: from this folder, or from anywhere."""
    return "./malum-install" if Path.cwd() == ROOT else typed(ROOT / "malum-install")


def in_words(message: str) -> str:
    """The common system errors, said the way a person would."""
    message = re.sub(r"^(unexpected error: |install_drive: )", "", message)
    lost = re.match(r"the download of \w+://([^/\s]+)\S* stopped(?:, and there was no connection for (\d+) min)?(.*?)"
                    r"(\. Run the same command.*)?$", message)
    if lost:
        host, minutes, detail, _ = lost.groups()
        return f"There was no connection to {host} for {minutes} minutes" if minutes else \
            f"The download from {host} stopped{detail}"
    found = re.search(r"\[Errno (\d+)\] ([^:]*)", message)
    if not found:
        return message
    text = {errno.ENXIO: "The drive stopped answering. It may have been unplugged, or the cable, port or drive is bad",
            errno.EBUSY: "Another program is using the drive. Close it, or unplug the drive and connect it again",
            errno.EPERM: "This computer didn't let the installer open the drive. A locked card or a managed Mac can "
                         "be the reason",
            errno.ENOSPC: "There's no space left"}
    text[errno.EIO] = text[errno.ENODEV] = text[errno.ENXIO]
    text[errno.EACCES] = text[errno.EPERM]
    words = text.get(int(found.group(1)))
    return f"{words} ({found.group(2).strip()})" if words else message


# ---- which output ------------------------------------------------------------------------------

def voiceover() -> bool:
    return sys.platform == "darwin" and \
        subprocess.run(["/usr/bin/pgrep", "-x", "VoiceOver"], capture_output=True).returncode == 0


def reduced_motion() -> bool:
    """System Settings > Accessibility > Display > Reduce motion."""
    if sys.platform != "darwin":
        return False
    r = subprocess.run(["/usr/bin/defaults", "read", "com.apple.universalaccess", "reduceMotion"], capture_output=True)
    return r.stdout.strip() == b"1"


def on_pi(model: Path = Path("/proc/device-tree/model")) -> bool:
    """True if this computer is a Raspberry Pi itself, so that it may have to stop before its new drive can start."""
    try:
        return model.read_bytes().startswith(b"Raspberry Pi")
    except OSError:
        return False


def desktop(env=None) -> bool:
    """True if this runs in the session of the Mac's desktop, so that a notification reaches the person."""
    env = os.environ if env is None else env
    if sys.platform != "darwin" or "SSH_CONNECTION" in env or "SSH_TTY" in env:
        return False
    try:
        return subprocess.run(["/bin/launchctl", "managername"], capture_output=True, timeout=5).stdout.strip() == b"Aqua"
    except (OSError, subprocess.TimeoutExpired):
        return False


def wanted(args, env=None) -> bool:
    """The screens are for a person at a terminal. Everything else gets the plain text."""
    env = os.environ if env is None else env
    return args.command == "install" and not (
        args.plain or args.json or args.non_interactive or args.dry_run or args.clean or args.list_drives) and \
        "NO_COLOR" not in env and env.get("TERM", "dumb") != "dumb" and \
        "utf" in (getattr(sys.stdout, "encoding", None) or "").lower() and \
        all(s.isatty() for s in (sys.stdin, sys.stdout, sys.stderr))


# ---- steps -----------------------------------------------------------------------------------

class Step:
    """expect is the time it probably takes, in seconds; total the bytes it handles, if they can be counted."""

    def __init__(self, key: str, title: str, expect: float, total: float = 0, cost: str = "") -> None:
        self.key, self.title, self.expect, self.total, self.cost = key, title, expect, total, cost
        self.state = "waiting"  # then active, done
        self.parts, self.first = {}, {}
        self.label = None
        self.began = self.took = 0.0
        self.note = ""

    def count(self, label: str, done: float, now: float) -> None:
        self.first.setdefault(label, (done, now))
        self.parts[label], self.label = done, label

    def left(self, now: float) -> float:
        """Seconds still to go: from the measured speed as soon as there is one, before that from expect."""
        if self.label is None or not self.total:
            return max(self.expect - (now - self.began), self.expect / 20)
        later = 0
        if self.key == "ipsw":  # the download, then reading it once more to check it
            (start, since), done = self.first[self.label], self.parts[self.label]
            later = CHECK_TIME if self.label.startswith("Downloading") else 0
        else:
            start, since, done = 0, self.began, sum(self.parts.values())
        togo, moved, took = max(0.0, self.total - done), done - start, now - since
        usual = CHECK_TIME if self.label.startswith("Checking") else self.expect - later
        # The first seconds say little about the speed, so it counts more and more up to 30 seconds or a tenth.
        measured = togo * took / max(moved, self.total / 1000)
        trust = min(1.0, max(moved / self.total * 10, took / 30))
        return trust * measured + (1 - trust) * usual * togo / self.total + later

    def silent(self, now: float) -> bool:
        """A download that has brought nothing for ten seconds since it was started: its speed can't be known."""
        if self.key not in ("ipsw", "metal") or self.label is None or self.label.startswith("Checking"):
            return False
        start, since = self.first[self.label]
        return self.parts[self.label] <= start and now - since > 10


WRITES = ("write", "macos", "volumes")  # steps that change the drive
SAME_STEP = {"dtbs": "boot", "radio": "boot", "write.table": "write", "eject": "verify", "receipt": "verify"}
# One true sentence about each step, shown while it runs.
FACTS = {
    "ipsw": "This is the macOS that Apple ships for its own Macs, straight from Apple.",
    "parts": "These parts tell Malum how this macOS starts. They come straight from Apple.",
    "macos": "Every piece from Apple is unpacked, written and then checked, with no detour over another disk.",
    "volumes": "This puts macOS and your settings together, as on a Mac's own disk.",
    "metal": "With it, macOS draws its windows on the Pi's graphics chip.",
    "kernel": "Malum translates the kernel for the Pi's processor and adds the Pi's drivers.",
    "images": "macOS comes encrypted. Apple's own tool unpacks it here, on this Mac.",
    "boot": "These are the first files the Pi reads when you switch it on.",
    "build": "This puts macOS and your settings together, as on a Mac's own disk.",
    "hash": "With the checksum, another computer can tell that its copy is the same.",
    "base": "This makes sure that the image arrived undamaged.",
    "compose": "Every drive gets an identity of its own, so two of them never get mixed up.",
    "write": "Only the parts that hold something are written, so a big drive isn't slower.",
    "verify": "Everything that was written is read again and compared.",
}
TROUBLE = {
    "ipsw": ("macOS couldn't be downloaded", "The download continues where it stopped."),
    "parts": ("The first parts of macOS couldn't be downloaded", "Check the internet connection first."),
    "macos": ("macOS couldn't be written", "The same command goes on where it stopped."),
    "volumes": ("The volumes couldn't be made", "macOS itself is written, so only this step starts again."),
    "metal": ("The graphics driver couldn't be downloaded", "Check the internet connection first."),
    "kernel": ("The kernel couldn't be built", "Finished downloads are kept."),
    "images": ("macOS couldn't be unpacked", "Finished downloads are kept."),
    "boot": ("The start files couldn't be prepared", "Finished downloads are kept."),
    "build": ("The disk image couldn't be built", "Finished downloads are kept."),
    "hash": ("The image couldn't be checked", "Finished downloads are kept."),
    "base": ("The base image can't be used", ""),
    "compose": ("The image for this drive couldn't be made", ""),
    "write": ("The drive couldn't be written", "The finished image is kept, so only the writing starts again."),
    "verify": ("The drive doesn't hold what was written to it",
               "The finished image is kept. If it fails again, try another drive or port."),
}


def make_steps(args, p, mode: str) -> list:
    """The steps of this run in their real order, with their bytes and a rough time."""
    steps = []

    def add(key: str, title: str, expect: float, total: float = 0, cost: str = "") -> None:
        steps.append(Step(key, title, expect, total, cost))

    if p.reuse:
        add({"build": "build", "direct": "macos"}.get(mode, "compose"), "Use the image from last time", 1, 0, "ready")
    elif mode == "build":
        ipsw = Path(args.ipsw).expanduser() if args.ipsw else media.ipsw_path(args.cache)
        part = ipsw.with_name(ipsw.name + ".part")
        if media.stamped(ipsw, media.IPSW_DIGEST):
            add("ipsw", f"Use the downloaded macOS {media.VERSION}", 1, 0, "ready")
        elif args.ipsw or ipsw.exists():
            add("ipsw", f"Check the downloaded macOS {media.VERSION}", CHECK_TIME, media.IPSW_BYTES, "about 1 min")
        else:
            left = media.IPSW_BYTES - (part.stat().st_size if part.exists() else 0)
            seconds = left * 8 / 1e8
            add("ipsw", f"Download macOS {media.VERSION} from Apple", seconds + CHECK_TIME, media.IPSW_BYTES,
                f"{max(1, round(seconds / 60))} min at 100 Mbit/s")
            steps[-1].shown = left
        if p.fetch_plugin:
            add("metal", "Get Malum's graphics driver", 5, metal_plugin.BYTES, "seconds")
        if args.build_kernel:
            add("kernel", "Build the kernel for the Pi", 30, 0, "under 1 min")
        if all(media.stamped(args.cache / "images" / n, d) for n, d in media.IMAGES.values() if d):
            add("images", "Unpack macOS", 1, 0, "ready")
        else:
            add("images", "Unpack macOS", 120, IMAGES_DATA, "2 to 5 min")
        add("boot", "Prepare the start files", 5, 0, "seconds")
        add("build", "Build the disk image", 100, IMAGE_DATA, "2 to 5 min")
    elif mode == "direct":
        add("parts", "Get the start parts of macOS", 10, 0, "seconds")
        if p.fetch_plugin:
            add("metal", "Get Malum's graphics driver", 5, metal_plugin.BYTES, "seconds")
        if args.build_kernel:
            add("kernel", "Build the kernel for the Pi", 90, 0, "1 to 3 min")
        add("boot", "Prepare the start files", 5, 0, "seconds")
        seconds = 0 if args.ipsw else ipsw_stream.TOTAL * 8 / 1e8
        # Everything is counted twice: written, then read back.
        add("macos", f"Put macOS {media.VERSION} on the drive" if p.drive else f"Get macOS {media.VERSION} from Apple",
            max(seconds, 300) + 300, 2 * IMAGES_DATA,
            "10 to 30 min" if args.ipsw else f"{round(seconds / 60) + 5} min at 100 Mbit/s")
        steps[-1].shown = 0 if args.ipsw else ipsw_stream.TOTAL
        add("volumes", "Make the volumes", 180, 0, "2 to 5 min")
    else:
        add("base", "Check the base image", 60, 0, "1 to 5 min")
        if not args.boot_from_base:
            add("boot", "Prepare the start files", 5, 0, "seconds")
        add("compose", "Fit the image to the drive" if p.drive else "Make the image", 120, 0, "2 to 5 min")
    if p.drive and mode != "direct":
        add("write", "Write the drive", 240, IMAGE_DATA, "2 to 15 min")
        if not args.skip_verify:
            add("verify", "Read it back and compare", 240, IMAGE_DATA, "2 to 15 min")
    elif not p.drive and mode in ("build", "direct") and (not p.reuse or compose.unhashed(p.reuse)):
        add("hash", "Take the image's checksum", 45, p.size, "about 1 min")
    return steps


# ---- the reporter ------------------------------------------------------------------------------

class Screen(events.Reporter):
    pretty = True

    def __init__(self, args, out=None, env=None, speak=None, clock=time.monotonic, size_of=None) -> None:
        super().__init__(False)
        env = os.environ if env is None else env
        self.args, self.clock = args, clock
        self.stream = out or sys.stdout
        self.size_of = size_of or (lambda: shutil.get_terminal_size((WIDTH, HEIGHT)))
        self.paint = Paint(env.get("COLORTERM", "").lower() in ("truecolor", "24bit"))
        columns, rows = self.size_of()
        self.art = columns >= WIDTH and rows >= HEIGHT and not (voiceover() if speak is None else speak)
        self.live = self.art and not args.verbose
        self.seed = int(time.time()) if out is None else 0
        self.moves = self.art and out is None and not reduced_motion()
        self.worker, self.above = mascot.Worker(self.seed), None  # above: lines from the welcome's picture down to the cursor
        self.steps, self.current, self.drive, self.target = [], None, None, None
        self.disk = "none"  # none, untouched, writing, unchecked, checked
        self.guided = False
        self.notes, self.trouble, self.noted = [], None, False
        self.log_text = io.StringIO()
        self.log = events.Reporter(False, self.log_text, self.log_text)
        self.log_path = self.saved = self.ticker = self.echo = self.watch = None
        self.shown, self.last_size, self.top, self.began = [], None, 0.0, None
        self.plainly, self.plain_said = False, (None, 0.0)  # the picture had a mistake: only lines from then on
        self.texts, self.texts_at = [], -1.0
        self.eta = None  # when it was worked out, when it was last right, the seconds to go
        self.said = {}
        self.ending = False  # Ctrl-C was pressed and a helper still tidies up
        self.lock = threading.RLock()
        self.stop = threading.Event()

    # ---- printing --------------------------------------------------------------------------------
    @property
    def columns(self) -> int:
        return max(40, self.size_of()[0])

    def put(self, text: str = "") -> None:
        self.stream.write(text + "\n")
        self.stream.flush()

    def wrap(self, text: str, indent: int = 2, room: int | None = None) -> list:
        room = room or min(self.columns, 100) - 2
        return textwrap.wrap(text, room, initial_indent=" " * indent, subsequent_indent=" " * indent,
                             break_on_hyphens=False, break_long_words=False) or [""]

    def para(self, text: str) -> None:
        for line in self.wrap(text):
            self.put(line)

    def heading(self, text: str) -> None:
        self.put()
        self.put("  " + self.paint.bold(text))
        self.put()

    def beside_logo(self, lines: list, grid: list | None = None) -> list:
        if not self.art:
            return ["  " + line for line in lines]
        logo = self.paint.picture(grid or mascot.figure())
        lines = [""] * max(0, (len(logo) - len(lines)) // 2) + lines
        lines += [""] * (len(logo) - len(lines))
        return ["  " + (logo[i] if i < len(logo) else " " * mascot.WIDE) + "    " + line
                for i, line in enumerate(lines)]

    def call(self, text: str) -> None:
        """For somebody who does something else meanwhile: the terminal's bell and a notification of macOS. If macOS
        doesn't show it, the bell is all there is. The text is seen by everybody in the room, so it names nobody."""
        try:
            if not self.stream.isatty():
                return
            self.stream.write("\a")
            self.stream.flush()
            if desktop():
                subprocess.Popen(["/usr/bin/osascript", "-e", f'display notification "{text}" with title "Malum"'],
                                 stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                 start_new_session=True)
        except (OSError, ValueError):
            pass

    def rows(self, pairs: list) -> None:
        """Labelled paragraphs: What happened, Your drive, Next."""
        for label, text in pairs:
            lines = self.wrap(text, 17) if text else []
            for i, line in enumerate(lines):
                self.put("  " + self.paint.bold(f"{label:<15}") + line[17:] if i == 0 else line)
            self.put()

    # ---- questions -------------------------------------------------------------------------------
    def read(self, prompt: str) -> str:
        try:
            answer = input("  " + prompt)
        except EOFError:
            raise KeyboardInterrupt from None
        self.log.say(prompt + answer)
        return answer

    @property
    def trace(self):
        return self.log.err

    def ask(self, prompt: str, default: str | None = None) -> str:
        try:
            self.stream.write("  " + prompt + (f" [{default}]" if default else "") + ": ")
            self.stream.flush()
            line = sys.stdin.readline()
        except UnicodeDecodeError:
            return ""
        if not line:
            raise KeyboardInterrupt
        return line.strip() or default or ""

    def yes(self, prompt: str, default: bool = False) -> bool:
        answer = self.ask(f"{prompt} {'[Y/n]' if default else '[y/N]'}").lower()
        return answer in ("y", "yes") if answer else default

    def welcome(self) -> None:
        self.put()
        for line in self.beside_logo([self.paint.bold("Welcome to Malum"), "", "This makes a drive for your Raspberry Pi 5",
                                      "that starts macOS. You need the 8 GB model, the",
                                      "only one we've tested.", "", "A few questions first. Then you see the whole",
                                      "plan, and nothing happens until you agree.", "", "Ctrl-C stops at any time."],
                                     mascot.drawing(0) if self.moves else None):
            self.put(line)
        self.above = 12
        if self.moves:
            self.play(lambda now: mascot.drawing(now / mascot.BUILD), mascot.BUILD, mascot.figure())

    def play(self, picture, seconds: float, end: list) -> None:
        """A short animation in the picture that was printed last: picture(now) for some seconds, then end. A key
        skips it."""
        self.keys(False, False)
        self.stream.write("\x1b[?25l")
        began = time.monotonic()
        cells = self.paint.cells(picture(0))
        try:
            while time.monotonic() - began < seconds:
                cells = self.over(cells, picture(time.monotonic() - began))
                if self.pressed(TICK):
                    break
        finally:
            self.over(cells, end)
            self.stream.write("\x1b[?25h")
            self.stream.flush()
            self.keys(True)

    def over(self, old: list, grid: list) -> list:
        """Turns the picture that starts self.above lines higher into grid, writing only what differs."""
        new = self.paint.cells(grid)
        text = ""
        for i, (a, b) in enumerate(zip(old, new)):
            if a != b:
                text += f"\x1b[{self.above - i}A\r\x1b[2C{mascot.changes(self.paint, a, b)}\r\x1b[{self.above - i}B"
        self.stream.write(text)
        self.stream.flush()
        return new

    def watching(self, work) -> None:
        """work() while the welcome's mascot looks down at what is being checked."""
        done = threading.Event()

        def look() -> None:
            began, cells = time.monotonic(), self.paint.cells(mascot.figure())
            while not done.wait(TICK):
                now = time.monotonic() - began + 1  # the first blink comes soon
                cells = self.over(cells, mascot.figure((1, 1), "closed" if mascot.blinking(now) else "open"))
            self.over(cells, mascot.figure())

        if not (self.moves and self.above and self.above < self.size_of()[1]):
            return work()
        eyes = threading.Thread(target=look, daemon=True)
        self.stream.write("\x1b[?25l")
        eyes.start()
        try:
            work()
        finally:
            done.set()
            eyes.join()
            self.stream.write("\x1b[?25h")
            self.stream.flush()

    def pressed(self, seconds: float) -> bool:
        """Waits, and ends early if a key was pressed. The key is taken away."""
        if not select.select([sys.stdin], [], [], seconds)[0]:
            return False
        os.read(sys.stdin.fileno(), 100)
        return True

    def check_computer(self, run_doctor) -> None:
        """run_doctor(reporter) is the ordinary doctor; here it gets a few plain sentences."""
        self.heading("1 of 3   " + ("This Mac" if sys.platform == "darwin" else "This computer"))
        quiet = Quiet()
        if self.above:
            self.above += 3
        if sys.platform == "darwin":  # looking at a card or USB drive makes macOS ask, before the first question of ours
            self.before_question(install_drive.question_note())
        self.watching(lambda: run_doctor(quiet))
        found = {c["name"]: c for c in quiet.data.get("checks", [])}
        good = {"host": "This computer is supported", "tools": "Apple's command line tools are installed"
                if sys.platform == "darwin" else "The tools it needs are installed",
                "space": "There's enough free space", "network": "The download servers answer"}
        bad = {"host": "This needs a Mac with Apple silicon, or Linux",
               "tools": "Some tools are missing. Run  xcode-select --install  and start again"
               if sys.platform == "darwin" else "Some tools are missing. Install them and start again",
               "space": "There isn't enough free space", "network": "The internet connection doesn't work yet"}
        for name, text in good.items():
            check = found.get(name)
            if not check or check["status"] == "skip":
                continue
            if check["status"] == "ok":
                extra = f" ({check['data']['free'] / 1e9:.0f} GB)" if name == "space" else ""
                self.put(f"  {self.tick()} {text}{extra}")
                continue
            message, hint = check["message"], bad[name]
            if name == "space":
                message = (f"{check['data']['free'] / 1e9:.0f} GB are free, and Malum needs about "
                           f"{check['data']['need'] / 1e9:.0f} GB on this disk while it builds")
                hint = "Free up some space" + (" (System Settings > General > Storage shows what takes it up)"
                                               if sys.platform == "darwin" else "") + ", then run the same command again"
            self.put(f"  {self.paint.colour('!', RED)} {bad[name]}")
            for line in self.wrap(message, 4):
                self.put(line)
            if check["status"] == "fail":
                raise events.InstallError(message, events.PREFLIGHT, hint)

    def tick(self) -> str:
        return self.paint.colour("\u2713", GREEN) if self.art else "OK:"

    WHY_NOT = {"internal disk": "built into this computer", "smaller than 32 GB": "too small, it has to be 32 GB or more",
               install_drive.PROTECTED: "in use by this computer"}

    def choose_drive(self, protect: list) -> None:
        """Sets args.disk or args.out. The rules for which drives are offered are install_drive's."""
        looked = False
        while True:
            try:
                drives, refusals = install_drive.drives(protect)
            except install_drive.DriveError as error:
                raise events.InstallError(str(error), error.code) from None
            if drives:
                self.para("Which drive should Malum go on? Everything on it will be erased, but not before you have "
                          "confirmed it.")
                self.put()
                for i, d in enumerate(drives, 1):
                    self.put(f"  {self.paint.bold(str(i))}  {self.paint.bold(d.model)}, {drive_size(d.size)}, {d.bus} "
                             f"({d.name})")
                    self.put(f"     On it now: {', '.join(d.volumes) or 'nothing'}")
            elif looked:
                self.para("Still no drive to write to. Take it out and put it in again, or try another reader or port. It "
                          "can take a few seconds until it shows up.")
            else:
                self.para("Connect the SD card for the Pi now, 32 GB or more, in the Mac's own slot or in a USB reader. "
                          "Then press Return." if sys.platform == "darwin" else
                          "Connect the SD card for the Pi now, 32 GB or more, in a USB reader or in this computer's own "
                          "slot. It can't be the one this computer runs from. Then press Return.")
            if refusals:
                self.put()
                self.para(f"Not offered: {'; '.join(f'{n} ({self.WHY_NOT.get(why, why)})' for n, why in refusals[:4])}"
                          + (" and more" if len(refusals) > 4 else ""))
            self.put()
            self.para("Return looks again. F makes an image file instead of writing a drive.")
            self.put()
            answer = self.ask("Drive number" if drives else "Return or F").lower()
            self.put()
            if answer == "f":
                name = self.ask("Save the image as", "malum.img")
                self.args.out = Path(name).expanduser()
                return
            found = next((d for i, d in enumerate(drives, 1) if answer in (str(i), d.name)), None)
            if found:
                self.args.disk = found.name
                return
            if answer:
                self.para("That isn't one of the choices.")
                self.put()
            looked = True

    def ask_password(self, name: str) -> str:
        while True:
            try:
                first = getpass.getpass(f"  New password for {name} (you won't see it): ")
                if first == getpass.getpass("  The same again: "):
                    return macos_account.check_password(first)
                self.para("Those two were different. Please try again.")
            except ValueError as error:
                self.para(f"That password doesn't work: {error}. Please try again.")
            except EOFError:
                raise KeyboardInterrupt from None

    def ask_names(self) -> None:
        a = self.args
        self.heading("3 of 3   Your Malum computer")
        while not a.hostname:
            name = self.ask("Name of the computer", "malum")
            if re.fullmatch(r"[A-Za-z0-9]([A-Za-z0-9-]{0,61}[A-Za-z0-9])?", name):
                a.hostname = name
            else:
                self.para("Please use letters, digits and hyphens only.")
        while not a.account:
            name = self.ask("Account name, the one you sign in with", "malum")
            try:
                macos_account.check_name(name)
                a.account = name
            except ValueError as error:
                self.para(f"That name doesn't work: {error}")
        self.para("Now a password for that account. It's for the Pi, so it needn't be the one of this computer.")
        a.password = self.ask_password(a.account)
        self.put()
        a.auto_login = self.yes("Sign in by itself when the Pi starts? Anyone with the drive could then get in.")
        for key in ("id_ed25519.pub", "id_ecdsa.pub", "id_rsa.pub"):
            key = Path.home() / ".ssh" / key
            if key.is_file():
                self.para(f"You have an SSH key, {short_path(key)}. With it you could use the Pi from this computer's "
                          "terminal too.")
                if self.yes("Allow that?"):
                    a.ssh_key = key
                break

    def guide(self, run_doctor, protect) -> None:
        """./malum-install without options: fills in the same options that the command line has."""
        a, self.guided = self.args, True
        self.welcome()
        self.check_computer(run_doctor)
        self.put()
        self.ask("Press Return to choose the drive")
        self.heading("2 of 3   The drive")
        self.choose_drive(protect(a))
        if a.disk:
            install_drive.check_access(a.disk)
        if a.out and not a.base_image:
            a.size = "28g"  # install_drive.MIN_BYTES: fits every drive
        if not a.base_image:
            self.ask_names()
        self.log.say("The same run without questions: " + self.command())

    def command(self) -> str:
        """This run as a command line, without the password."""
        a = self.args
        words = []
        for name in ("base_image", "disk", "out", "size", "hostname", "account", "ssh_key"):
            value = getattr(a, name)
            if value:
                words += ["--" + name.replace("_", "-"), str(value)]
        words += [f for f, on in (("--boot-from-base", a.boot_from_base), ("--auto-login", a.auto_login)) if on]
        return " ".join([installer(), *map(shlex.quote, words)])

    # ---- the plan --------------------------------------------------------------------------------
    def plan(self, args, p, mode: str) -> None:
        self.steps, self.drive, self.target = make_steps(args, p, mode), p.drive, p.image
        self.disk = "untouched" if p.drive else "none"
        self.watch = p.image.with_name(p.image.name + ".malum-partial")
        self.heading("The plan")
        wide = self.columns >= WIDTH
        for i, s in enumerate(self.steps, 1):
            bytes_ = getattr(s, "shown", s.total)
            amount = size(bytes_) if bytes_ else ""
            if wide:
                self.put(f"  {i:2}  {s.title:<37}{amount:>8}   {s.cost}")
            else:
                self.put(f"  {i:2}  {s.title}")
                self.put("      " + ", ".join(x for x in (amount, s.cost) if x))
        whole = f"about {duration(max(60, round(sum(s.expect for s in self.steps) / 300) * 300))}"
        self.put(f"      {'All of it':<45}   {whole}" if wide else f"      All of it: {whole}")
        self.put()
        facts = []
        if any(s.key == "ipsw" and s.title.startswith("Download") or s.key == "macos" and getattr(s, "shown", 0)
               for s in self.steps):
            facts.append(f"macOS comes straight from Apple ({media.IPSW_URL.split('/')[2]}).")
        if args.account:
            facts.append(f"Computer: {args.hostname or 'default name'}. Account: {args.account}"
                         f"{', signs in by itself' if args.auto_login else ''}. SSH: "
                         f"{'on' if args.ssh_key or args.root_ssh_key else 'off'}.")
        if not p.drive:
            facts.append(f"The result is a file: {short_path(p.image)}. No drive is touched.")
        asks = next((i for i, s in enumerate(self.steps, 1) if s.key == "write" or
                     (s.key == "build" or s.key == "macos" and p.drive) and not p.reuse), None)
        if mode == "build":  # so it's a Mac
            facts.append("Leave the Mac plugged in and its lid open." + (
                f" It asks for your Mac password once, before step {asks}, and waits until you're there." if asks else ""))
        elif mode == "direct" and not p.reuse:
            facts.append("Leave this computer on and connected, and a laptop's lid open." + (
                f" It asks for your password on it once, before step {asks}, and waits until you're there." if asks else ""))
        elif asks:
            facts.append(f"Before step {asks} you're asked for your password on this computer.")
        for fact in facts:
            self.para(fact)
        if facts:
            self.put()

    def erase_box(self, drive) -> None:
        lines = ["THIS DRIVE WILL BE ERASED", drive.model, f"{drive_size(drive.size)}, {drive.bus}, {drive.name}",
                 f"On it now: {', '.join(drive.volumes) or 'nothing'}"]
        if not self.art:
            for line in lines:
                self.para(line + ".")
            return
        room = self.columns - 8
        lines = [x if len(x) <= room else x[:room - 3] + "..." for x in lines]
        inner = max(44, *map(len, lines))
        edge = lambda text: self.paint.colour(text, RED)  # noqa: E731
        self.put("  " + edge("\u250f" + "\u2501" * (inner + 4) + "\u2513"))
        for i, line in enumerate(lines):
            body = line.ljust(inner)
            self.put("  " + edge("\u2503") + "  " + (edge(body) if i == 0 else self.paint.bold(body) if i < 3 else body)
                     + "  " + edge("\u2503"))
        self.put("  " + edge("\u2517" + "\u2501" * (inner + 4) + "\u251b"))

    # ---- while it runs ---------------------------------------------------------------------------
    def begin(self) -> None:
        """Opens the log. From here on, whatever a helper prints goes there and not into the picture."""
        if self.began is not None:
            return
        self.began = self.clock()
        self.log_path = self.args.cache / "logs" / (time.strftime("%Y%m%dT%H%M%SZ", time.gmtime()) + "-install.log")
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        f = self.log_path.open("w", encoding="utf-8", buffering=1)
        f.write(self.log_text.getvalue() + (f"Seed of the mascot's scenes: {self.seed}\n" if self.moves else ""))
        self.log._out = self.log._err = f
        if self.live:
            self.go_live(f)
        else:
            self.put()
            self.para(f"Starting. Details go to {short_path(self.log_path)}")

    def go_live(self, log) -> None:
        if self.stream is sys.stdout:
            sys.stdout.flush()
            sys.stderr.flush()
            self.saved = (os.dup(1), os.dup(2))
            self.stream = os.fdopen(os.dup(1), "w", encoding="utf-8")
            os.dup2(log.fileno(), 1)
            os.dup2(log.fileno(), 2)
            self.keys(False)
            atexit.register(self.leave)  # also after a signal: malum_install.handle_stops
        # The questions and the plan move up out of the window; they can still be scrolled to.
        self.stream.write("\n" * self.size_of()[1] + "\x1b[H\x1b[?25l")
        self.ticker = threading.Thread(target=self.tick_tock, daemon=True)
        self.ticker.start()

    def keys(self, shown: bool, lines: bool = True) -> None:
        """Keys pressed while it runs would land in the picture, so they aren't echoed. Ctrl-C still works.
        Without lines every key counts at once, not only after Return."""
        try:
            import termios
            fd = sys.stdin.fileno()
            if shown and self.echo:
                termios.tcsetattr(fd, termios.TCSADRAIN, self.echo)
            elif not shown:
                self.echo = termios.tcgetattr(fd)
                quiet = termios.tcgetattr(fd)
                quiet[3] &= ~(termios.ECHO if lines else termios.ECHO | termios.ICANON)
                termios.tcsetattr(fd, termios.TCSADRAIN, quiet)
        except (ImportError, OSError, ValueError, termios.error):
            pass

    def tick_tock(self) -> None:
        while not self.stop.wait(TICK if self.moves else 1.0):
            with self.lock:
                if not self.stop.is_set():
                    self.draw(False)

    def measure(self) -> None:
        """The image build doesn't report bytes, so look at how much of the file is there."""
        s = self.current
        if s and s.key == "build" and s.state == "active" and self.watch:
            try:
                s.count("file", self.watch.stat().st_blocks * 512, self.clock())
            except OSError:
                pass

    def erase(self) -> None:
        if self.shown:
            self.stream.write(f"\r\x1b[{len(self.shown)}A\x1b[J")
            self.shown = []

    def leave(self) -> None:
        """Stop drawing and give the terminal back as it was."""
        self.stop.set()
        with self.lock:
            if self.ticker:
                self.erase()
                self.stream.write("\x1b[?25h")
                self.stream.flush()
                self.ticker = None
            if self.saved:
                sys.stdout.flush()
                sys.stderr.flush()
                for fd, old in zip((1, 2), self.saved):
                    os.dup2(old, fd)
                    os.close(old)
                self.saved, self.stream = None, sys.stdout
                self.keys(True)
                atexit.unregister(self.leave)

    def draw(self, fresh: bool = True) -> None:
        """Brings the screen up to date. Whatever goes wrong in here, the installation never notices."""
        try:
            if not self.plainly:
                return self.draw_picture(fresh)
        except Exception:
            self.give_up_the_picture()
        try:
            self.draw_plainly()
        except Exception:
            pass  # not even a line can be written: the work goes on, and the log has all of it

    def give_up_the_picture(self) -> None:
        self.plainly = True
        try:
            self.log.say("The picture stopped, the installation goes on:\n" + traceback.format_exc())
        except Exception:
            pass
        try:
            self.erase()
            self.put("  The picture had a problem. The installation goes on without it.")
        except Exception:
            self.shown = []

    def draw_plainly(self) -> None:
        """A line when a step begins, and one every ten seconds."""
        s, now = self.current, self.clock()
        key, then = self.plain_said
        step = (s.key if s else None, self.disk, self.ending)
        if step == key and now - then < 10:
            return
        self.plain_said = (step, now)
        if step != key and s:
            self.put(f"  {s.title}")
            self.put(f"  {self.drive_line()}")
        self.measure()
        self.put(f"  {self.now()}")

    def draw_picture(self, fresh: bool) -> None:
        """Writes only what differs from the last time. Without fresh the text is only looked at once a second; the
        mascot always is."""
        columns, rows = self.size_of()
        now = self.clock()
        if self.last_size not in (None, (columns, rows)):
            self.stream.write("\x1b[2J\x1b[H")  # the old lines have wrapped somewhere else
            self.shown, fresh = [], True
        self.last_size = (columns, rows)
        if fresh or now - self.texts_at >= 1:
            self.measure()
            self.texts, self.texts_at = self.frame(columns), now
        art = self.paint.cells(self.working()) if columns >= WIDTH and self.steps else []
        lines = [(art[i] if i < len(art) else [], text) for i, text in enumerate(self.texts)][:max(1, rows - 1)]
        if len(lines) != len(self.shown):
            up = f"\r\x1b[{len(self.shown)}A" if self.shown else ""
            text = up + "".join((self.paint.line(a) + "   " if a else "") + t + "\x1b[K\n" for a, t in lines) + "\x1b[J"
        else:
            text = ""
            for i, ((a, t), (b, u)) in enumerate(zip(self.shown, lines)):
                new = "\r" + mascot.changes(self.paint, a, b) if a != b else ""
                if t != u:
                    new += (f"\r\x1b[{TEXT_AT}C" if b else "\r") + u + "\x1b[K"
                if new:
                    text += f"\x1b[{len(lines) - i}A{new}\r\x1b[{len(lines) - i}B"
        self.shown = lines
        if text:
            self.stream.write(text)
            self.stream.flush()

    def working(self) -> list:
        """The mascot and its blocks at this moment."""
        s = self.current
        if not s:
            return self.worker.grid(time.monotonic(), None, None, 0, "other", self.moves)
        part, key = None, s.key
        kind = {"ipsw": "download", "images": "unpack", "verify": "check", "hash": "check", "compose": "build"}.get(key, key)
        if s.total and s.parts and key != "metal":
            part = min(1.0, (s.parts[s.label] if key == "ipsw" else sum(s.parts.values())) / s.total)
        if key == "ipsw" and (s.label or "").startswith("Checking"):
            key, kind = "ipsw check", "check"
        return self.worker.grid(time.monotonic(), key, part, 2 + self.steps.index(s),
                                kind if kind in mascot.BETWEEN else "other", self.moves)

    def remaining(self) -> float:
        now = self.clock()
        return sum(s.left(now) if s.state == "active" else s.expect for s in self.steps if s.state != "done")

    def to_go(self) -> float:
        """remaining() for the screen: it counts down, and goes up only if it has been wrong for ten seconds."""
        now, found = self.clock(), self.remaining()
        if self.eta is None:
            self.eta = (now, now, found)
        then, right, shown = self.eta
        shown = max(0.0, shown - (now - then))
        if found <= shown or now - right > 10:
            right, shown = now, found
        self.eta = (now, right, shown)
        return shown

    def overall(self) -> float:
        """How much of the time has gone, 0 to 1. It never goes back, even if the drive gets slower."""
        if self.steps and all(s.state == "done" for s in self.steps):
            self.top = 1.0
        elif self.began is not None:
            now = self.clock()
            spent = sum(s.took if s.state == "done" else now - s.began for s in self.steps if s.state != "waiting")
            self.top = max(self.top, min(0.99, spent / max(spent + self.to_go(), 1)))
        return self.top

    def frame(self, columns: int) -> list:
        """The text of the whole progress screen, line by line. The mascot stands left of lines 1 to 12."""
        art = columns >= WIDTH
        right = [self.paint.bold("Installing Malum"), ""]
        if self.drive and len(self.drive.model) < 23:
            right[0] += f" on {self.drive.model}, {drive_size(self.drive.size)}"
        for s in self.steps:
            if s.state == "done":
                right.append(f"{self.tick()} {s.title:<38}{s.note or duration(s.took):>10}")
            elif s.state == "active":
                right.append(self.paint.bold(f"\u203a {s.title:<38}") + f"{duration(self.clock() - s.began):>10}")
            else:
                right.append(f"\u00b7 {s.title}")
        part = self.overall()
        left = self.to_go()
        right += ["", self.paint.bold(f"{int(part * 100)}% done") + f" after {duration(self.clock() - self.began)}, "
                  + ("waiting for the download" if any(s.state == "active" and s.silent(self.clock()) for s in self.steps)
                     else f"about {duration(left)} to go" if left >= 60 else "less than a minute to go")]
        if art:
            right = [""] * max(0, (12 - len(right)) // 2) + right
            right += [""] * (12 - len(right))
        lines = right if art else ["  " + r for r in right]
        room = columns - (TEXT_AT if art else 0) - 1
        lines = [x if width(x) <= room else SGR.sub("", x)[:room] for x in lines]
        below = ["  " + self.paint.bar(part, min(columns, 100) - 4), "", "  " + self.now(), "  " + self.drive_line()]
        fact = FACTS.get(self.current.key) if self.current else None
        if fact and not (self.current.key == "compose" and self.args.keep_guids):
            below += ["", "  " + fact]
        below += [""] + self.wrap(f"Details: {short_path(self.log_path)}", 2, columns - 2)
        return [""] + lines + [x if width(x) <= columns - 1 else SGR.sub("", x)[:columns - 1] for x in below]

    def now(self) -> str:
        s = self.current
        if self.ending:
            return "Stopping. This takes a few seconds, everything is put away first."
        if not s:
            return ""
        if s.key == "build":
            return f"Building the image: {size(s.parts.get('file', 0))} of about {size(s.total)}"
        label, done, total, rate = self.said.get(s.key) or (None, 0, 0, None)
        if not label:
            return f"{s.title}..."
        text = f"{label}: {size(done)} of {size(total)}"
        if rate and done < total:
            text += f", {rate / 1e6:.0f} MB/s"
        elif rate == 0 and label.startswith("Downloading"):
            text += ". No connection, trying again"
        return text

    def drive_line(self) -> str:
        return {"none": "No drive is touched. Ctrl-C stops; finished parts are kept.",
                "untouched": "The drive hasn't been touched yet. Ctrl-C stops; finished parts are kept.",
                "writing": "The drive is being written. Please leave it connected.",
                "unchecked": f"Checking the {self.medium()}. Don't remove it yet.",
                "checked": "The drive is written and checked."}[self.disk]

    def medium(self) -> str:
        return "card" if self.drive and self.drive.bus in ("SD", "Secure Digital") else "drive"

    # ---- events ------------------------------------------------------------------------------------
    def move_to(self, key: str) -> Step | None:
        """Make this step the current one; the ones before it are done."""
        key = SAME_STEP.get(key, key)
        step = next((s for s in self.steps if s.key == key), None)
        if not step or step is self.current or step.state == "done":
            return step
        for s in self.steps[:self.steps.index(step)]:
            self.finish(s)
        step.state, step.began, self.current = "active", self.clock(), step
        if not self.live:
            self.put()
            self.para(f"Step {self.steps.index(step) + 1} of {len(self.steps)}: {step.title}.")
        return step

    def finish(self, step: Step, note: str = "") -> None:
        if step.state == "done":
            return
        step.took = self.clock() - step.began if step.state == "active" else 0
        step.state, step.note = "done", note
        if step.key == "write":
            for s in self.steps:
                if s.key == "verify" and step.took:
                    s.expect = step.took  # reading back takes about as long as writing did
        if not self.live:
            # "Done" is only for the end: whoever hears it here could take the card out before it's checked.
            after = next((s.key for s in self.steps if s.state == "waiting"), None)
            took = note or duration(step.took)
            if step.key == "write" and after == "verify":
                self.para(f"Written, {took}. Checking the {self.medium()} next, don't remove it yet.")
            else:
                self.para(f"Finished, {took}." + (" Checking the image next." if after == "hash" else ""))

    def start(self, step: str, message: str) -> None:
        with self.lock:
            self.begin()
            self.log.start(step, message)
            if self.drive and step in ("macos", "volumes"):
                self.disk = "writing"
            self.move_to(step)
            if self.live:
                self.draw()

    def done(self, step: str, message: str, **data) -> None:
        with self.lock:
            self.log.done(step, message)
            found = next((s for s in self.steps if s.key == step), None)
            if found:
                self.finish(found)
            if step == "write" or step == "volumes" and self.drive:
                self.disk = "checked" if data.get("verified", True) else "unchecked"
                for s in self.steps:
                    self.finish(s)

    def skipped(self, step: str, message: str, **data) -> None:
        with self.lock:
            self.begin()
            self.log.skipped(step, message)
            found = next((s for s in self.steps if s.key == step), None)
            if found:
                self.move_to(step)
                self.finish(found, "ready")

    def info(self, step: str, message: str, **data) -> None:
        with self.lock:
            self.log.info(step, message)
            if step == "write" and message.startswith("Writing "):
                self.move_to("write")
                self.disk = "writing"
            if step == "eject" and message.startswith("Could not eject"):
                self.notes.append(message)
            if self.args.verbose and self.began is not None:
                self.para(message)

    def warning(self, step: str, message: str) -> None:
        with self.lock:
            self.log.warning(step, message)
            if self.live and self.ticker:
                self.erase()
            for line in self.wrap("Note: " + message + ("" if message.endswith((".", "!", "?")) else ".")):
                self.put(line)
            if self.live and self.ticker:
                self.draw()
            else:
                self.put()

    def failed(self, step: str, message: str) -> None:
        self.log.info(step, message)
        self.trouble = message

    def planned(self, step: str, index: int, message: str) -> None:
        self.log.planned(step, index, message)

    def say(self, text: str = "") -> None:
        self.log.say(text)

    LABELS = {"Downloading": "Downloading macOS", "Checking IPSW": "Checking the download", "Writing": "Writing the drive",
              "Verifying": "Reading the drive back", "Decrypting": "Unpacking macOS", "Extracting": "Unpacking macOS",
              "MalumV3DMetal": "Getting the graphics driver", "Checking": "Checking", "Hashing": "Reading the image"}

    def progress(self, step: str, done: int, total: int, label: str, rate: float | None = None) -> None:
        with self.lock:
            self.begin()
            self.log.progress(step, done, total, label, rate)
            if self.drive and step in ("write.table", "verify", *WRITES):
                self.disk = "writing" if step in WRITES else "unchecked"
            s = self.move_to(step)
            if not s:
                return
            if step != "write.table":
                s.count(label, done, self.clock())
                if s.key in ("ipsw", "write", "verify", "hash"):
                    s.total = max(total, 1)
            if rate is None and self.clock() - s.began > 3:
                rate = done / (self.clock() - s.began)
            label = next((text for start, text in self.LABELS.items() if label.startswith(start)), label)
            before = self.said.get(s.key)
            self.said[s.key] = (label, done, total, rate)
            if self.live:
                return  # the clock draws, once a second
            tenth = 10 * done // max(total, 1)
            if total > 1e8 and tenth and not (before and before[0] == label and 10 * before[1] // max(total, 1) == tenth):
                self.para(f"{label}: {tenth * 10} percent, {size(done)} of {size(total)}.")

    def raw(self, line: str) -> None:
        """An event of the helper that writes the drive (it runs with --json)."""
        try:
            event = events.json.loads(line)
            step, status, message = event["step"], event["status"], event["message"]
        except (ValueError, KeyError, TypeError):
            self.log.say(line.rstrip("\n"))
            return
        try:
            if status == "progress":
                self.progress(step, event["done"], event["total"], message)
            elif status in ("start", "done", "info", "warning"):
                getattr(self, status)(step, message)
            else:
                self.log.say(message)
        except Exception:  # the helper is in the middle of a drive: keep reading what it says, or it can't go on
            with self.lock:
                self.give_up_the_picture()

    def stopping(self) -> None:
        with self.lock:
            self.ending = True
            if self.ticker:
                self.draw()

    def wait_for(self, proc) -> None:
        """After Ctrl-C, which the helper got too: take its last events."""
        self.stopping()
        try:
            for line in proc.communicate(timeout=30)[0].splitlines():
                self.raw(line)
        except (subprocess.TimeoutExpired, ValueError):
            pass

    def before_question(self, note: str) -> None:
        if self.noted:
            return
        self.noted = True
        lines = [*self.wrap(note), ""]
        for line in lines:
            self.put(line)
        if self.above:
            self.above += len(lines)

    def before_sudo(self, why: str) -> None:
        """Ask for the password at a quiet moment instead of in the middle of the picture."""
        if subprocess.run(["sudo", "-n", "true"], capture_output=True).returncode == 0:
            return
        with self.lock:  # the ticker waits for it, so nothing is drawn meanwhile
            if self.ticker:
                self.erase()
                self.stream.write("\x1b[?25h")
                self.keys(True)
            self.call("The installer is waiting for your password.")
            self.para(why)
            self.stream.flush()
            out = self.stream.fileno() if self.saved else None
            # sudo gives up after five minutes, and the person may be away for the length of the download.
            while subprocess.run(["sudo", "-v", "-p", SUDO_PROMPT], stdout=out, stderr=out).returncode:
                self.put()
                self.para("That took too long or wasn't the right password. Nothing is lost, the installer waits here.")
                self.ask("Press Return to try again, or Ctrl-C to stop")
            threading.Thread(target=self.keep_sudo, daemon=True).start()
            if self.ticker:
                self.keys(False)
                self.stream.write("\x1b[?25l")
                self.draw()

    def keep_sudo(self) -> None:
        """sudo forgets the password after five minutes. Until this run ends it's asked for only once."""
        while not self.stop.wait(60):
            if subprocess.run(["sudo", "-n", "-v"], stdin=subprocess.DEVNULL, capture_output=True).returncode:
                return

    # ---- the end -----------------------------------------------------------------------------------
    def result(self, code: int, message: str, hint: str | None = None, **data) -> None:
        self.log.result(code, message, hint)
        self.leave()
        if self.began is not None and code != events.INTERRUPTED:  # before that, and at Ctrl-C, the person is there
            self.call("The installer stopped with an error." if code != events.OK else
                      f"Your {'drive' if self.drive else 'image'} is ready.")
        if code == events.OK:
            self.finished(message, data)
        elif code == events.INTERRUPTED:
            self.stopped()
        else:
            self.problem(code, message, hint)

    def finished(self, message: str, data: dict) -> None:
        took = f"It took {duration(self.clock() - self.began)}." if self.began is not None else ""
        if self.drive:
            checked = "written and checked" if self.disk == "checked" else "written, but not read back"
            right = [self.paint.bold("Your drive is ready"), "", f"The drive is {checked}. {took}", "",
                     "1  Put the card into the Raspberry Pi 5, with a" if self.medium() == "card" else
                     "1  Connect the drive to the Raspberry Pi 5, and a",
                     "   monitor, a keyboard and a mouse.",
                     "2  Plug in the 27 W power supply. With a weaker",
                     "   one the Pi runs slowly.",
                     "3  Wait, up to 20 minutes the first time. White text",
                     "   runs over the screen, then the sign-in window or",
                     "   the desktop appears. Don't switch it off before."]
        else:
            right = [self.paint.bold("Your image is ready"), "", *self.wrap(short_path(self.target), 0, 52), took, "",
                     "1  Write it to a drive of 32 GB or more:", "   malum-install --base-image, on a Mac or Linux.",
                     "2  Connect the drive to the Raspberry Pi 5 and", "   plug in its 27 W power supply.",
                     "3  Wait until the white text ends and macOS appears.",
                     "   The first start can take up to 20 minutes."]
        self.scene(right, mascot.happy, 3.0)
        for note in self.notes:
            self.para("Note: " + note)
        if self.log_path:
            self.para(f"Log: {short_path(self.log_path)}")
        self.para(f"Stuck? {HOME}/blob/main/docs/INSTALL.md#first-boot")
        if self.drive:
            if on_pi():
                self.para("If this is the Pi for it: shut it down and unplug it before you change the card.")
            self.para("Going back: shut down and put the old card in. The Pi itself isn't changed.")
        self.para("Intel apps need Rosetta, which isn't installed yet: docs/ROSETTA.md")
        kept = self.downloads()
        if kept > 1e9:
            self.para(f"The downloads take up {kept / 1e9:.0f} GB here. This deletes them:")
            self.put(f"  {self.cleaner()}")
        self.para(f"Tell us how it went, good or bad: {HELP}")
        self.put()

    def cleaner(self) -> str:
        cache = "" if self.args.cache == (ROOT / "build/install").resolve() else f" --cache {typed(self.args.cache)}"
        return f"{installer()}{cache} --clean all"

    def downloads(self) -> float:
        """Bytes of what a second drive could use again: the download and the unpacked macOS."""
        total = 0
        for folder in ("ipsw", "images"):
            try:
                total += sum(f.lstat().st_blocks * 512 for f in (self.args.cache / folder).iterdir())
            except OSError:
                pass
        return total

    def scene(self, text: list, picture, seconds: float) -> None:
        """The last picture of a run: text next to the mascot, which moves for a moment and then stays as it is."""
        self.put()
        lines = self.beside_logo(text, picture(0 if self.moves else seconds))
        for line in lines:
            self.put(line)
        self.put()
        if self.moves:
            self.above = len(lines) + 1
            if self.above < self.size_of()[1]:
                self.play(picture, seconds, picture(seconds))

    def drive_state(self, stopped: bool) -> str:
        name = self.drive.model if self.drive else ""
        if self.disk == "writing" or (self.disk == "unchecked" and not stopped):
            return f"{name} is erased and not finished. The Pi can't start from it yet."
        return {"none": "No drive was touched.", "untouched": f"{name} wasn't touched. Everything on it is still there.",
                "unchecked": f"{name} is written, but it wasn't checked to the end. Write it again to be sure.",
                "checked": f"{name} is written and checked."}[self.disk]

    def again(self) -> str:
        if not self.answered():
            return "Run the same command again."
        return "The line below starts it again with the same answers." + (
            " Only the password is asked for again." if self.args.account else "")

    def answered(self) -> bool:
        """The answers of the guided run are all there, so they can be given back as one command."""
        return self.guided and bool(self.args.disk or self.args.out)

    def again_line(self) -> None:
        """In one piece, however long it is: a command that was broken into lines can't be copied."""
        if self.answered():
            self.put(f"  {self.command()}")
            self.put()

    def stopped(self) -> None:
        self.put()
        self.heading("Stopped")
        self.rows([("Your drive", self.drive_state(True))] +
                  ([("Next", f"Finished parts are kept. {self.again()}")] if self.began is not None else []))
        if self.began is not None:
            self.again_line()

    def problem(self, code: int, message: str, hint: str | None) -> None:
        step = self.current if self.began is not None else None
        log = re.search(r"Last lines of (.+?):\n", message)
        first = message.split(" Last lines of ")[0].split("\n")[0]
        command, more = None, ""
        shut = message.startswith(install_drive.NOT_LET)
        if shut:
            title, command = "macOS didn't let Malum open the drive", install_drive.ask_again_command()
            more = "The finished image is kept." if step else ""
            advice = "This line makes macOS ask again next time. Click Allow then:" if command else hint or ""
            advice = advice[:1].upper() + advice[1:] + ("" if command else ".")
            first, self.trouble = message.split(". ", 1)[1], None
        elif message.startswith("cancelled"):
            title, advice = "Cancelled", self.again()
            first = "You didn't confirm, so nothing was changed." if message.startswith("cancelled.") else \
                "That" + message.split(" that", 1)[1]
        elif code == events.ERROR:
            title, advice = "The installer has a bug", f"Please report it with the log: {HELP}"
        elif step:
            title, more = TROUBLE.get(step.key, ("The installation stopped", ""))
            advice = " ".join(x for x in ((hint[0].upper() + hint[1:] + "." if hint else ""), self.again(), more) if x)
        else:
            title = {events.USAGE: "One thing is missing or doesn't fit",
                     events.REFUSED: "Stopped, to be safe"}.get(code, "This computer isn't ready yet")
            advice = hint or ""
        first = in_words(self.trouble or first)
        first = first[:1].upper() + first[1:] + ("" if first.endswith((".", "!", "?")) else ".")
        paths = [x for x in (log and log.group(1), self.log_path) if x]
        rows = [("Next", advice), ("Then", " ".join(x for x in (command and self.again(), more) if x) if shut else ""),
                ("Details", ", ".join(short_path(x) for x in paths[:1]))]
        if step and code != events.ERROR:
            rows.append(("Help", HELP))
        where = f"Step {self.steps.index(step) + 1} of {len(self.steps)}: {step.title}" if step else ""
        if self.art:
            self.scene([self.paint.colour(title, RED), where, "", *self.wrap(first, 0, 52), "",
                        *self.wrap(self.drive_state(False), 0, 52)], mascot.worry, 2.0)
        else:
            self.put()
            self.para(title)
            if where:
                self.para(where)
            self.put()
            rows = [("What happened", first), ("Your drive", self.drive_state(False)), *rows]
        for row in rows:
            if row[1]:
                self.rows([row])
            if row[0] == "Next" and command:  # in one piece, so that it can be copied
                self.put(f"  {command}")
                self.put()
            if row[1] and self.again() in row[1]:
                self.again_line()


class Quiet(events.Reporter):
    """Runs doctor without printing and keeps its result."""

    def __init__(self) -> None:
        super().__init__(False)
        self.data = {}

    def _human(self, text: str, err: bool = False) -> None:
        pass

    def result(self, code: int, message: str, hint: str | None = None, **data) -> None:
        self.data = data
