#!/usr/bin/env python3
"""Move files from the old folders (malum-kext, malum-xlate, ...) to core, drivers and boards, and fix what names them.

    move_to_boards.py                      everything docs/moved-files.txt lists
    move_to_boards.py --area kext          one part of that table
    move_to_boards.py --also OLD NEW       one more file or folder/ that the table doesn't have; repeat as needed
    move_to_boards.py --old-names          only list the lines that still name an old folder

This is for a branch that was made before the move. Merge or rebase first, in the steps docs/BOARDS.md gives: git follows
the renames, and only new files stay behind in the old folders. Then run this from the top of the repository, with
everything committed.

It rewrites paths: includes, links, build scripts, comments, and how the tests find a file. It doesn't touch the old
research (arm64/, tools/, patches/), and it can't know what a sentence about a whole old folder means. --old-names
shows what is left for you.
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
from pathlib import Path, PurePosixPath

TABLE = "docs/moved-files.txt"
OLD = "malum-kext|malum-xlate|malum-metal|malum-air2v3d|config"
SPLIT = {"malum-kext": "KEXT", "malum-xlate": "XLATE"}  # these went to more than one folder
LEAVE = ("arm64/", "tools/", "patches/", "licenses/", TABLE, "docs/BOARDS.md", "scripts/move_to_boards.py",
         "scripts/check_boards.py", "tests/test_move_to_boards.py")
PATH = re.compile(rf"(?<![\w-])(?P<up>(?:\.\./)+)?(?P<path>(?:{OLD})/[\w.+*?{{}},/-]*)")
LINK = re.compile(r"(\]\()([^)\s#:]+)((?:#[^)]*)?\))")
INCLUDE = re.compile(r'(?m)^(\s*#\s*(?:include|import)\s*")((?:\.\./)+[^"]+)(")')
JOINED = re.compile(rf'"({OLD})"((?: / "[^"]+")+)')
WHOLE = re.compile(rf'(?<=/ )"({OLD.replace("|config", "")})"')
OWN_FOLDER = "sys.path.insert(0, str(Path(__file__).resolve().parent))"
HERE = r"Path\(__file__\)\.resolve\(\)"
ROOT = rf"(?:pathlib\.)?{HERE}\.(?:parents\[1\]|parent\.parent)|(?:\w+(?:\.parent|\.parents\[1\])?)"


def git(*args: str) -> str:
    return subprocess.run(["git", *args], check=True, capture_output=True, text=True).stdout


def read_table(areas: list | None) -> list:
    lines, area = [], None
    for line in Path(TABLE).read_text(encoding="utf-8").splitlines():
        if line.startswith("# ") and len(line.split()) == 2:
            area = line[2:]
        elif line and line[0] != "#" and (not areas or area in areas):
            lines.append(tuple(line.split()))
    return lines


class Moves:
    def __init__(self, table: list, tracked: list) -> None:
        self.files = {o: n for o, n in table if not o.endswith("/")}
        self.folders = [(o, n) for o, n in table if o.endswith("/")]
        self.tops = {o.split("/")[0] for o, _ in table}
        self.tracked = set(tracked)

    def new(self, path: str) -> str | None:
        """The new path of a file or a folder, or None if it didn't move or its files went to several folders."""
        if path in self.files:
            return self.files[path]
        for old, new in self.folders:
            if path.startswith(old) or path + "/" == old:
                return new + path[len(old):] if path.startswith(old) else new.rstrip("/")
        if "*" in path or "{" in path or "?" in path:
            return self.pattern(path)
        return None

    def pattern(self, path: str) -> str | None:
        """malum-kext/trap_census.{hpp,cpp} and malum-kext/apple_usb_*.py, if the files stayed together."""
        if path.count("{") != path.count("}"):
            return None
        shape = "".join({"*": "[^/]*", "?": ".", "{": "(?:", "}": ")", ",": "|"}.get(c, re.escape(c)) for c in path)
        homes = {os.path.dirname(n) for o, n in self.files.items() if re.fullmatch(shape, o)}
        return f"{homes.pop()}/{os.path.basename(path)}" if len(homes) == 1 else None

    def where(self, folder: str) -> str:
        return self.new(folder) or folder


def relative(path: str, folder: str) -> str:
    return os.path.relpath(path, folder or ".").replace(os.sep, "/") + ("/" if path.endswith("/") else "")


def rewrite(text: str, old: str, new: str, moves: Moves) -> str:
    """The text of the file that was at old and is at new now."""
    was, now = os.path.dirname(old), os.path.dirname(new)

    def link(m: re.Match) -> str:
        """A relative link: to a file that moved, or from one."""
        target = os.path.normpath(os.path.join(was, m[2])).replace(os.sep, "/") + ("/" if m[2].endswith("/") else "")
        if m[2].startswith("/") or target.startswith("..") or not (moves.new(target) or was != now):
            return m[0]
        return m[1] + relative(moves.new(target) or target, now) + m[3]

    def path(m: re.Match) -> str:
        before = text_now[max(0, m.start() - 6):m.start()]
        if before.endswith("build/"):  # build/malum-kext is where the compiler writes
            return m[0]
        name = m["path"] if "{" in m["path"] else m["path"].split(",")[0]
        name = name.rstrip(".,")
        rest = m["path"][len(name):]
        to = moves.new(name)
        if to is None or to.endswith("/" + name) and text_now[:m.start()].endswith(to[:-len(name)]):
            return m[0]  # not ours, or boards/raspberry-pi-5/config/..., where it is already
        if not m["up"]:
            return to + rest
        # From the file's own folder, or from a folder above it that is on the include path.
        base = was
        while os.path.normpath(os.path.join(base, m["up"] + name)).replace(os.sep, "/") != name.rstrip("/"):
            if not base:
                return m[0]
            base = os.path.dirname(base)
        return relative(to, moves.where(base)) + rest

    def include(m: re.Match) -> str:
        """#include "../x/y.h": from the file's own folder, or from a folder above it that is on the include path."""
        for base in [was, *(str(p) for p in PurePosixPath(was).parents)]:
            target = os.path.normpath(os.path.join(base, m[2])).replace(os.sep, "/")
            if target in moves.tracked:
                start = now if base == was else moves.where(base)
                return m[1] + relative(moves.new(target) or target, start) + m[3]
        return m[0]

    if new.endswith(".md"):
        text = LINK.sub(link, text)
    if re.search(r"\.(c|h|cc|cpp|hpp|m|inc|S)$", new):
        text = INCLUDE.sub(include, text)
    text_now = text
    text = PATH.sub(path, text)
    if new.endswith(".sh"):
        text = re.sub(r"(?<=/)(malum-metal|malum-air2v3d)(?=[\"'\s])", lambda m: moves.new(m[1]) or m[1], text)
    if new.endswith(".py"):
        text = JOINED.sub(joined(moves), text)
        text = WHOLE.sub(lambda m: f'"{moves.new(m[1]) or m[1]}"', text)
        if was != now:
            text = deeper(text, was, now)
    return text


def joined(moves: Moves):
    def replace(m: re.Match) -> str:
        to = moves.new("/".join([m[1], *re.findall(r'"([^"]+)"', m[2])]))
        return f'"{to}"' if to else m[0]
    return replace


def deeper(text: str, was: str, now: str) -> str:
    """Path(__file__)...parents[N] for the top of the repository, from a folder at another depth."""
    n, to = was.count("/") + 1, now.count("/") + 1
    up = rf"parents\[{n}\]|parent{re.escape('.parent') * n}(?!\.parent|\w)"
    return re.sub(rf"({HERE}\.)(?:{up})", rf"\g<1>parents[{to}]", text)


def rewrite_test(text: str, moves: Moves) -> str:
    """Tests named a folder and then a file in it. tests/source_tree.py finds the file wherever it is."""
    tops = "|".join(t for t in SPLIT if t in moves.tops)
    if not tops:
        return text
    before, mark = text, "@import source_tree@"
    # The top of the repository, seen from a module: that was one folder up, and now it can be three.
    text = re.sub(r"Path\(\w+\.__file__\)(?:\.resolve\(\))?\.(?:parents\[1\]|parent\.parent)(?!\.parent)",
                  "Path(__file__).resolve().parents[1]", text)
    text = re.sub(rf"(?m)^{re.escape(OWN_FOLDER)}\n(?:import source_tree.*\n)", mark + "\n", text)
    text = re.sub(r"(?m)^import source_tree\n", "", text)
    text = re.sub(rf'(?:(?<!\w)\((?:{ROOT}) / "({tops})"\)|(?:{ROOT}) / "({tops})")(?! /)',
                  lambda m: "source_tree." + SPLIT[m[1] or m[2]], text)
    text = re.sub(rf'(?:{ROOT}) / "({tops})" / (?=\w)', lambda m: f"source_tree.{SPLIT[m[1]]} / ", text)
    names = set(re.findall(r"(?m)^\s*(\w+) = source_tree\.(?:KEXT|XLATE)$", text))
    names |= {r"source_tree\.KEXT", r"source_tree\.XLATE"}
    if re.search(r"\bfrom test_\w+ import KEXT", text):
        names.add("KEXT")
    group = "|".join(sorted(names))
    text = re.sub(rf'"-I",(\s*)(?:str\(({group})\)|({group}))(?=\s*[,\]\)])', lambda m: f"*{m[2] or m[3]}.includes", text)
    text = re.sub(rf'f"-I\{{({group})\}}"', r"*\1.includes", text)
    # Importing source_tree puts all the folders on sys.path, so the lines that did it for one folder go.
    text = re.sub(rf"(?m)^sys\.path\.insert\(0, str\((?:{group})\)\)$", mark, text)
    text = re.sub(rf"(?m)^ +sys\.path\.insert\(0, str\((?:{group})\)\)\n", "", text)
    text = re.sub(r"(?m)^sys\.path\[:0\] = \[(.*)\]$", lambda m: rest_of_path(m, group, mark), text)
    used = [m.start() for m in re.finditer(rf"{mark}|\bsource_tree\.", text)]
    if used:
        line = f"{OWN_FOLDER}\nimport source_tree  # noqa: E402" if mark in text else "import source_tree"
        if text.startswith(mark, used[0]):
            start = used[0]
        else:
            top = text[:text.rfind("\n", 0, used[0]) + 1]
            start = [m.end() + 1 for m in re.finditer(r"(?m)^(?:import|from) .*[^(\n]$", top)][-1]
            line = "\n" + line
        if "source_tree." not in text:
            line += ",F401"
        text = text[:start] + line + "\n" + text[start:]
        text = re.sub(rf"(?m)^{mark}\n", "", text)
        text = re.sub(r"\n{4,}", "\n\n\n", text)
    return text if text.split() != before.split() else before


def rest_of_path(m: re.Match, group: str, mark: str) -> str:
    parts = m[1].split(", ")
    rest = [p for p in parts if not re.fullmatch(rf"str\((?:{group})\)", p)]
    if len(rest) == len(parts):
        return m[0]
    return mark + (f"\nsys.path[:0] = [{', '.join(rest)}]" if rest else "")


def left_there(path: str) -> bool:
    """The links and notes that stay in the old folders for people with older instructions."""
    if path.endswith("/README.md"):
        return Path(path).read_text(encoding="utf-8").startswith("# Moved\n")
    return Path(path).is_symlink()


def old_names() -> list:
    """Lines that still name an old folder. build/malum-kext and the like are output folders and stay."""
    word = re.compile(rf"(?<![\w-])(?<!build/)(?:{OLD.replace('|config', '')})(?![\w-])")
    found = []
    for name in git("ls-files", "-z").split("\0"):
        if name and not name.startswith(LEAVE) and Path(name).is_file() and not Path(name).is_symlink():
            try:
                lines = Path(name).read_text(encoding="utf-8").splitlines()
            except UnicodeDecodeError:
                continue
            found += [f"{name}:{i}: {line.strip()[:160]}" for i, line in enumerate(lines, 1) if word.search(line)]
    return found


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--area", action="append", help="kext, kernel or graphics; repeat for more than one")
    ap.add_argument("--also", action="append", nargs=2, default=[], metavar=("OLD", "NEW"))
    ap.add_argument("--old-names", action="store_true")
    args = ap.parse_args()
    if not Path(TABLE).is_file():
        raise SystemExit("run this from the top of the repository")
    if args.old_names:
        print("\n".join(old_names()))
        return 0
    if git("status", "--porcelain", "--untracked-files=no"):
        raise SystemExit("commit your changes first")

    tracked = [f for f in git("ls-files", "-z").split("\0") if f]
    moves = Moves([tuple(pair) for pair in args.also] + read_table(args.area), tracked)
    tracked = [f for f in tracked if f.split("/")[0] not in moves.tops or not left_there(f)]
    unknown = [f for f in tracked if f.split("/")[0] in moves.tops and not moves.new(f)]
    if unknown:
        raise SystemExit("these files have no line in the table. Give each a place with --also OLD NEW:\n  "
                         + "\n  ".join(unknown))
    places = {f: moves.new(f) or f for f in tracked}
    for old, new in places.items():
        if old != new:
            if Path(new).exists():
                raise SystemExit(f"{new} is there already, so {old} can't move there")
            Path(new).parent.mkdir(parents=True, exist_ok=True)
            git("mv", old, new)
    changed = 0
    for old, new in places.items():
        if new.startswith(LEAVE) or Path(new).is_symlink() or not Path(new).is_file():
            continue
        try:
            with open(new, encoding="utf-8", newline="") as f:
                text = f.read()
        except UnicodeDecodeError:
            continue
        result = rewrite(text, old, new, moves)
        if new.startswith("tests/") and new.endswith(".py") and new != "tests/source_tree.py":
            result = rewrite_test(result, moves)
        if result != text:
            with open(new, "w", encoding="utf-8", newline="") as f:
                f.write(result)
            changed += 1
    git("add", "-u")
    print(f"{sum(o != n for o, n in places.items())} files moved, {changed} files changed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
