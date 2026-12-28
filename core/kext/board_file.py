# SPDX-License-Identifier: MIT
"""Reads boards/NAME/board.toml: which files make a board's kernel, and in which order (docs/BOARDS.md).

The installer runs with the Python 3.9 of the Xcode tools, which has no tomllib. So this reads the part of TOML that
the board files use: strings and lists of strings, without tables."""
from __future__ import annotations

import json
import re
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BOARDS = ROOT / "boards"
ENTRY = re.compile(r'^(\w+)[ \t]*=[ \t]*("[^"\n]*"|\[[^\]]*\])[ \t]*$', re.M)
TEXTS = ("name", "owner", "boot")
LISTS = ("drivers", "sources", "fast", "small", "far_text", "far_bss")


class BoardError(SystemExit):
    pass


@dataclass(frozen=True)
class Board:
    folder: Path
    name: str = ""
    owner: str = ""  # has the board and tests every release
    boot: str = ""
    drivers: tuple[str, ...] = ()  # folders in drivers/
    sources: tuple[str, ...] = ()  # in link order
    fast: tuple[str, ...] = ()  # -O2
    small: tuple[str, ...] = ()  # -Oz; the others get -Os
    far_text: tuple[str, ...] = ()
    far_bss: tuple[str, ...] = ()
    folders: tuple[Path, ...] = field(default=())  # the only ones its files and headers come from

    @property
    def experimental(self) -> bool:
        return self.folder.parent.name == "experimental"

    def path(self, name: str) -> Path:
        """A file of this board's build. The folders of drivers that aren't on its list are never searched."""
        found = [f / name for f in self.folders if (f / name).is_file()]
        if len(found) != 1:
            where = " and ".join(str(p.parent) for p in found) or "none of its folders"
            raise BoardError(f"{self.folder.name}: {name} is in {where}")
        return found[0]


def parse(text: str) -> dict:
    text = re.sub(r"#.*", "", text)
    if ENTRY.sub("", text).strip():
        raise ValueError(f"not a board file: {ENTRY.sub('', text).strip().splitlines()[0]}")
    data = {}
    for key, value in ENTRY.findall(text):
        if key in data:
            raise ValueError(f"{key} is there twice")
        data[key] = json.loads(re.sub(r",\s*\]$", "]", value))
    return data


def load(folder: Path, root: Path = ROOT) -> Board:
    try:
        data = parse((folder / "board.toml").read_text(encoding="utf-8"))
        for key, value in data.items():
            if key not in TEXTS + LISTS or isinstance(value, str) != (key in TEXTS):
                raise ValueError(f"{key} isn't a field of a board file, or has the wrong kind of value")
    except (OSError, ValueError) as error:
        raise BoardError(f"{folder / 'board.toml'}: {error}") from None
    data = {k: v if isinstance(v, str) else tuple(v) for k, v in data.items()}
    folders = (root / "core/kext", *(root / "drivers" / d for d in data.get("drivers", ())), folder / "kext")
    if missing := [f for f in folders[:-1] if not f.is_dir()]:
        raise BoardError(f"{folder / 'board.toml'}: there is no {missing[0].relative_to(root)}")
    return Board(folder=folder, folders=folders, **data)


def find(name: str, experimental: bool = False) -> Board:
    """The board with this folder name. An experimental one has to be asked for."""
    if (BOARDS / name / "board.toml").is_file() and Path(name).name == name:
        return load(BOARDS / name)
    if (BOARDS / "experimental" / name / "board.toml").is_file():
        if not experimental:
            raise BoardError(f"{name} is experimental and may not start at all. Add --experimental to build it anyway.")
        return load(BOARDS / "experimental" / name)
    raise BoardError(f"no board {name}; there are: {', '.join(sorted(p.parent.name for p in BOARDS.glob('**/board.toml')))}")
