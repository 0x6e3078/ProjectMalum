#!/usr/bin/env python3
"""Run a script of malum-install as root, but no longer than the installer itself.

    sudo python3 install_helper.py CACHE SCRIPT [ARGUMENT ...]

Ctrl-C and a closed window reach the script by themselves. A kill only reaches the installer, and the script would go
on with nobody watching. The installer holds CACHE/lock (install_media.Lock) while a script runs, and the system frees
it when the installer ends, however that happens. So this waits for that lock and then sends the script SIGTERM; the
script tidies up. It holds CACHE/helper.lock itself until the script has ended, and no other run starts before that.
Both are locks of the system on an open file: a crash or a restart leaves none behind. A process number could belong to
another process by now, and sudo closes pipes and files that the installer could pass on.
"""
from __future__ import annotations

import fcntl
import runpy
import signal
import sys
import threading
from pathlib import Path

import install_events as events


def end_with_installer(cache: Path):
    """Returns the helper's own lock file, which has to stay open."""
    held = (cache / "helper.lock").open()
    fcntl.flock(held, fcntl.LOCK_EX)
    installer = (cache / "lock").open()
    try:
        fcntl.flock(installer, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        pass
    else:
        sys.exit(events.INTERRUPTED)  # it ended while sudo asked for the password
    main = threading.main_thread().ident

    def watch() -> None:
        with installer:
            fcntl.flock(installer, fcntl.LOCK_EX)
        signal.pthread_kill(main, signal.SIGTERM)  # to that thread, or it could sleep on in a system call

    threading.Thread(target=watch, daemon=True).start()
    return held


if __name__ == "__main__":
    HELD = end_with_installer(Path(sys.argv[1]))
    sys.argv = sys.argv[2:]
    runpy.run_path(sys.argv[0], run_name="__main__")
