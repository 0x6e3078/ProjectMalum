# SPDX-License-Identifier: MIT
"""The folders this board's scripts import Python modules from. Importing this puts them on sys.path."""
from __future__ import annotations

import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FOLDERS = (HERE / "boot", HERE / "installer", ROOT / "core/kernel", ROOT / "core/installer",
           ROOT / "drivers/rp1", ROOT / "drivers/cyw43455")


def find(name: str) -> Path:
    """A script by its file name. The names are different in all of these folders."""
    return next(folder / name for folder in FOLDERS if (folder / name).is_file())


# In front of everything else: an installed package can have the name of one of our modules (there is one called gpt).
# None of ours has the name of a module of Python; tests/test_malum_paths.py checks that.
_ours = [str(folder) for folder in FOLDERS]
sys.path[:] = _ours + [path for path in sys.path if path not in _ours]
