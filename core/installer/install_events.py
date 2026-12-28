"""Exit codes, errors and progress output for malum-install.

Human mode prints short lines. --json mode prints one JSON object per line on stdout and nothing
else there: every object has v, t, step, status, pct and message, and the last one has step
"result" with exit_code and kind. docs/INSTALL.md lists the fields.
"""
from __future__ import annotations

import json
import sys
import time

SCHEMA = 1

# Stable exit codes; docs/INSTALL.md and malum-install --help list them.
OK = 0
ERROR = 1
USAGE = 2
PREFLIGHT = 3
MEDIA = 4
BUILD = 5
WRITE = 6
REFUSED = 10
INTERRUPTED = 130

KINDS = {OK: "ok", ERROR: "error", USAGE: "usage", PREFLIGHT: "preflight", MEDIA: "media", BUILD: "build",
         WRITE: "write", REFUSED: "refused", INTERRUPTED: "interrupted"}

EXIT_CODE_HELP = """exit codes:
  0    done (or nothing left to do)
  1    unexpected error (a bug; the message says where)
  2    usage: a bad or missing option; the message names the flag to pass
  3    preflight failed: host, tools, free space, sudo, kernel or armstub
  4    download or verification failed: IPSW, images, device trees, base image
  5    building or composing the disk image failed
  6    writing the drive or reading it back failed
  10   refused for safety: the drive isn't allowed, the confirmation didn't match,
       the drive changed, or the output file exists
  130  interrupted"""

STATUSES = ("start", "progress", "done", "skipped", "planned", "info", "warning", "failed", "ok")


class InstallError(Exception):
    """An error with an exit code. hint is the next thing to run or the flag to pass."""

    def __init__(self, message: str, code: int = ERROR, hint: str | None = None) -> None:
        super().__init__(message)
        self.code = code
        self.hint = hint


def usage(message: str, hint: str | None = None) -> InstallError:
    return InstallError(message, USAGE, hint)


class Reporter:
    pretty = False  # installer_ui.Screen, which has more to show, says True

    def __init__(self, json_mode: bool = False, out=None, err=None) -> None:
        self.json = json_mode
        self._out, self._err = out, err
        self._last = {}
        self._open_line = False

    @property
    def out(self):
        return self._out or sys.stdout

    @property
    def err(self):
        return self._err or sys.stderr

    @property
    def tty(self) -> bool:
        return bool(getattr(self.err, "isatty", lambda: False)())

    # ---- low level ---------------------------------------------------------------------------
    def emit(self, step: str, status: str, message: str = "", pct: int | None = None, **extra) -> dict:
        if status not in STATUSES:
            raise ValueError(f"unknown status {status}")
        event = {"v": SCHEMA, "t": round(time.time(), 3), "step": step, "status": status,
                 "pct": None if pct is None else max(0, min(100, int(pct))), "message": message}
        for key, value in extra.items():
            if value is not None:
                event[key] = value
        if self.json:
            self.out.write(json.dumps(event, sort_keys=True, default=str) + "\n")
            self.out.flush()
        return event

    def _human(self, text: str, err: bool = False) -> None:
        if self.json:
            return
        stream = self.err if err else self.out
        if self._open_line:
            self.err.write("\n")
            self._open_line = False
        stream.write(text + "\n")
        stream.flush()

    # ---- steps -------------------------------------------------------------------------------
    def start(self, step: str, message: str) -> None:
        self.emit(step, "start", message)
        self._human(f"{message}...")

    def done(self, step: str, message: str, **data) -> None:
        self.emit(step, "done", message, 100, data=data or None)
        self._human(f"  {message}")

    def skipped(self, step: str, message: str, **data) -> None:
        self.emit(step, "skipped", message, 100, data=data or None)
        self._human(f"  {message}")

    def info(self, step: str, message: str, **data) -> None:
        self.emit(step, "info", message, data=data or None)
        self._human(message)

    def warning(self, step: str, message: str) -> None:
        self.emit(step, "warning", message)
        self._human(f"WARNING: {message}", err=True)

    def planned(self, step: str, index: int, message: str) -> None:
        self.emit(step, "planned", message)
        self._human(f"{index:2d}. {message}")

    def failed(self, step: str, message: str) -> None:
        self.emit(step, "failed", message)

    def progress(self, step: str, done: int, total: int, label: str, rate: float | None = None) -> None:
        """Throttled: a TTY gets a redrawn line, a log or --json a line every 10%."""
        pct = 100 * done // max(total, 1)
        last = self._last.get(step)
        now = time.monotonic()
        if self.json:
            if last is not None and (pct == last[0] or (now - last[1] < 1 and pct < 100)):
                return
            self._last[step] = (pct, now)
            self.emit(step, "progress", label, pct, done=done, total=total)
            return
        if self.tty:
            if last is not None and now - last[1] < 0.5 and done < total:
                return
            self._last[step] = (pct, now)
            speed = f"  {rate / 1e6:.0f} MB/s" if rate else ""
            self.err.write(f"\r  {label}: {pct:3d}%  {done / 1e9:.2f}/{total / 1e9:.2f} GB{speed}   ")
            self._open_line = done < total
            if done >= total:
                self.err.write("\n")
            self.err.flush()
        else:
            if last is not None and pct // 10 == last[0] // 10 and done < total:
                return
            self._last[step] = (pct, now)
            self.err.write(f"  {label}: {pct}%\n")
            self.err.flush()

    def raw(self, line: str) -> None:
        """Pass through a line from a helper process: JSON events as they are, text in human mode."""
        line = line.rstrip("\n")
        if self.json:
            try:
                event = json.loads(line)
            except ValueError:
                event = None
            if isinstance(event, dict) and {"v", "step", "status"} <= set(event):
                self.out.write(json.dumps(event, sort_keys=True) + "\n")
                self.out.flush()
            elif line.strip():
                self.emit("log", "info", line.strip())
        else:
            self._human(line)

    def say(self, text: str = "") -> None:
        """Human-only text (plans, summaries). --json carries the same facts in events."""
        self._human(text)

    def read(self, prompt: str) -> str:
        return input(prompt)

    def before_sudo(self, why: str) -> None:
        """sudo asks by itself."""

    def before_question(self, note: str) -> None:
        """macOS may ask the person something now."""
        self.info("target", note)

    def stopping(self) -> None:
        """After Ctrl-C, while a helper tidies up."""
        self._human("Stopping...", err=True)

    @property
    def trace(self):
        return sys.stderr

    # ---- the last line -----------------------------------------------------------------------
    def result(self, code: int, message: str, hint: str | None = None, **data) -> None:
        status = "ok" if code == OK else "failed"
        self.emit("result", status, message, 100 if code == OK else None, exit_code=code,
                  kind=KINDS.get(code, "error"), hint=hint, data=data or None)
        if code == OK:
            if message:
                self._human(message)
        else:
            self._human(f"malum-install: {message}" + (f"\n  next: {hint}" if hint else ""), err=True)


CURRENT = Reporter()


def set_reporter(reporter: Reporter) -> Reporter:
    """Make reporter the one install_media and install_drive report progress to."""
    global CURRENT
    CURRENT = reporter
    return reporter
