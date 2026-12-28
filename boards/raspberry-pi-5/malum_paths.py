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


for _folder in FOLDERS:
    if str(_folder) not in sys.path:
        sys.path.append(str(_folder))
