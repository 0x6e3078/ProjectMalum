#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Checks the rules of docs/BOARDS.md that a program can check.

    check_boards.py                     the layout: core names no board or chip, and every board uses only its own drivers
    check_boards.py --since COMMIT      also: if a change is for another board, the Raspberry Pi's kernel stays the same
    check_boards.py --same-kernel A B   two finished kernel.raw files are equal, apart from the random seed in each
"""
from __future__ import annotations

import argparse
import ast
import io
import re
import subprocess
import sys
import tempfile
import tokenize
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "core/kext"))
import board_file  # noqa: E402

PI = "boards/raspberry-pi-5"
CODE = (".c", ".cpp", ".h", ".hpp", ".inc", ".S", ".s", ".m", ".ld", ".py")
NAMES = re.compile(r"(?i)raspberry|(?-i:P[iI]_?5)|(?<![a-z])r?pi_?5|(?<![a-z])rpi|bcm_?\d{4}|(?<![a-z\d])rp1(?!\d)|cyw_?43|v3d|videocore|"
                   r"(?<![a-z\d])cm5(?!\d)|orange_?pi|(?<![a-z])rk3\d\d\d|(?<![a-z])mali(?![a-z])")
# Code in core that still names a board or chip, or needs a driver's header. A list to make shorter, not longer:
# an entry that isn't needed any more is an error too. docs/BOARDS.md says what each one is waiting for.
NAMES_LEFT = {
    "core/kernel/hw_crypt.S": {"pi5", "bcm2712"},
    "core/kext/addon_slot.h": {"pi5"},
    "core/kext/build_malum_kext.py": {"pi5", "raspberry", "rp1"},
    "core/kext/nvme_smart_uc.cpp": {"pi5"},
    "core/kext/nvram_persist.cpp": {"pi5"},
    "core/kext/nvram_store.cpp": {"pi5"},
}
INCLUDES_LEFT = {
    "core/kext/nvram_controller.cpp": {"malum_platform.hpp"},
    "core/kext/nvram_persist.cpp": {"malum_platform.hpp"},
}
INCLUDE = re.compile(r'(?m)^\s*#\s*(?:include|import)\s*"([^"]+)"')


def without_comments(path: Path, text: str) -> str:
    if path.suffix != ".py":
        keep = re.compile(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/', re.S)
        return keep.sub(lambda m: m[0] if m[0][0] in "\"'" else re.sub(r"[^\n]", " ", m[0]), text)
    lines = text.splitlines(keepends=True)
    for node in ast.walk(ast.parse(text)):  # a string that is a statement: documentation
        if isinstance(node, ast.Expr) and isinstance(node.value, ast.Constant) and isinstance(node.value.value, str):
            for i in range(node.lineno - 1, node.end_lineno):
                lines[i] = "\n"
    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        if token.type == tokenize.COMMENT:
            row, column = token.start
            lines[row - 1] = lines[row - 1][:column] + "\n"
    return "".join(lines)


def files(root: Path, folder: str) -> list:
    return sorted(p for p in (root / folder).rglob("*") if p.is_file() and "__pycache__" not in p.parts)


def check_core(root: Path, names_left: dict, includes_left: dict) -> list:
    """Rule 1. Comments may name a board: they often say where a number was measured."""
    errors, names, includes = [], defaultdict(set), defaultdict(set)
    elsewhere = {p.name for top in ("drivers", "boards") for p in files(root, top)}
    here = {p.name for p in files(root, "core")}
    for path in files(root, "core"):
        rel = path.relative_to(root).as_posix()
        if NAMES.search(rel):
            errors.append(f"{rel}: the file is named after a board or chip, so it belongs in drivers/ or boards/")
        if path.suffix not in CODE:
            continue
        code = without_comments(path, path.read_text(encoding="utf-8"))
        for number, line in enumerate(code.splitlines(), 1):
            for m in NAMES.finditer(line):
                names[rel].add(m[0].lower())
                if m[0].lower() not in names_left.get(rel, ()):
                    errors.append(f"{rel}:{number}: core code names a board or chip: {m[0]}")
        for name in INCLUDE.findall(code):
            name = Path(name).name
            if name in elsewhere and name not in here:
                includes[rel].add(name)
                if name not in includes_left.get(rel, ()):
                    errors.append(f"{rel}: core code includes {name}, which belongs to a driver or a board")
    for left, found in ((names_left, names), (includes_left, includes)):
        for rel, words in left.items():
            if gone := set(words) - found[rel]:
                errors.append(f"scripts/check_boards.py: {rel} doesn't need its exception for {', '.join(sorted(gone))} any more")
    return errors


def check_boards(root: Path) -> list:
    """Rule 3, and that supported boards use nothing experimental."""
    errors = []
    boards = sorted((root / "boards").glob("**/board.toml"))
    if not boards:
        errors.append("boards/ has no board.toml")
    for path in boards:
        rel = path.parent.relative_to(root).as_posix()
        try:
            board = board_file.load(path.parent, root)
            used = [board.path(name) for name in board.sources]
        except board_file.BoardError as error:
            errors.append(str(error))
            continue
        if not board.owner:
            errors.append(f"{rel}: board.toml names no owner, someone who has the board and tests it")
        for name in {n for n in board.sources if board.sources.count(n) > 1}:
            errors.append(f"{rel}: {name} is in sources twice")
        for name in {*board.fast, *board.small, *board.far_text, *board.far_bss} - set(board.sources):
            errors.append(f"{rel}: {name} has a setting, but isn't in sources")
        if not board.experimental:
            errors += [f"{rel}: a supported board can't use drivers/{d}" for d in board.drivers if d.startswith("experimental")]
        # A header is searched in all of the board's folders, so one name must not mean two files.
        errors += twice(root, [f for folder in board.folders if folder.is_dir() for f in folder.iterdir() if f.is_file()])
        for source in used:
            for name in INCLUDE.findall(source.read_text(encoding="utf-8")):
                if not (source.parent / name).is_file() and not any((f / name).is_file() for f in board.folders):
                    if any(p.name == Path(name).name for top in ("core", "drivers", "boards") for p in files(root, top)):
                        errors.append(f"{source.relative_to(root).as_posix()}: {name} is in no driver that {rel} lists")
    supported = [p for top in ("core", "drivers", "boards") for p in files(root, top)
                 if p.suffix in CODE and "experimental" not in p.relative_to(root).parts[:2]]
    # The tests and scripts find files by name alone. Each main chip has its own malum_platform.hpp.
    errors += twice(root, [p for p in supported if "metal" not in p.parts and "air2v3d" not in p.parts],
                    allowed=("malum_platform.hpp",))
    for path in supported:
        for name in INCLUDE.findall(path.read_text(encoding="utf-8")):
            if "experimental/" in name:
                errors.append(f"{path.relative_to(root).as_posix()}: includes {name}, which is experimental")
    return list(dict.fromkeys(errors))


def twice(root: Path, paths: list, allowed: tuple = ()) -> list:
    places = defaultdict(set)
    for path in paths:
        places[path.name].add(path.relative_to(root).as_posix())
    return [f"two files are named {name}: {', '.join(sorted(where))}" for name, where in sorted(places.items())
            if len(where) > 1 and name not in ("README.md", "board.toml", *allowed)]


def git(*args: str) -> str:
    return subprocess.run(["git", "-C", str(ROOT), *args], check=True, capture_output=True, text=True).stdout


def objects(tree: Path, out: Path) -> dict:
    """The Pi's drivers, compiled without Apple's files. A tree from before the move has its builder in malum-kext."""
    builder = next(p for p in (tree / "core/kext/build_malum_kext.py", tree / "malum-kext/build_malum_kext.py") if p.is_file())
    subprocess.run([sys.executable, str(builder), "--compile-only", "--synthetic-kpi", "--build-dir", str(out)],
                   check=True, stdout=subprocess.DEVNULL)
    return {p.name: p.read_bytes() for p in out.rglob("*.o")}


def for_another_board(changed: list) -> list:
    ours = tuple(f"{folder}/" for folder in (PI, *(f"drivers/{d}" for d in board_file.load(ROOT / PI).drivers)))
    return [f for f in changed if f.startswith(("boards/", "drivers/")) and f.count("/") > 1 and not f.startswith(ours)]


def check_same_build(base: str) -> list:
    """Rule 4."""
    changed = git("diff", "--name-only", "--no-renames", f"{base}...HEAD").splitlines()
    if not for_another_board(changed):
        print("[boards] nothing here is for another board, so the Pi's kernel may change")
        return []
    advice = "Put it into a pull request of its own, which gets the full test on a Pi"
    errors = [f"{f}: this goes into the Raspberry Pi 5's kernel too. {advice}" for f in changed
              if f.startswith(("core/kernel/", PI + "/boot/", PI + "/board.toml")) and not f.endswith(".md")]
    with tempfile.TemporaryDirectory() as work:
        tree = Path(work) / "base"
        tree.mkdir()
        subprocess.run(["git", "-C", str(ROOT), "archive", "-o", f"{work}/base.tar", base], check=True)
        subprocess.run(["tar", "-xf", f"{work}/base.tar", "-C", str(tree)], check=True)
        before, after = objects(tree, Path(work) / "before"), objects(ROOT, Path(work) / "after")
    differ = sorted(n for n in before.keys() | after.keys() if before.get(n) != after.get(n))
    if differ:
        errors.append(f"a change for another board changes the Raspberry Pi 5's drivers: {', '.join(differ)}. {advice}")
    print(f"[boards] compared the {len(after)} compiled drivers of the Raspberry Pi 5 with {base[:10]}")
    return errors


def check_same_kernel(a: Path, b: Path) -> list:
    one, two = a.read_bytes(), b.read_bytes()
    if len(one) != len(two):
        return [f"the kernels have different sizes: {len(one)} and {len(two)} bytes"]
    # A device tree property: 32 bytes of name, 4 of length, then the value.
    start = one.find(b"random-seed".ljust(32, b"\0") + (256).to_bytes(4, "little"))
    seed = range(start + 36, start + 36 + 256) if start >= 0 else range(0)
    differ = [i for at in range(0, len(one), 4096) if one[at:at + 4096] != two[at:at + 4096]
              for i in range(at, min(at + 4096, len(one))) if one[i] != two[i] and i not in seed]
    if differ:
        return [f"the kernels differ in {len(differ)} bytes outside the random seed, first at {differ[0]:#x}"]
    print("[boards] the kernels are the same, apart from the random seed")
    return []


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--since", metavar="COMMIT")
    ap.add_argument("--same-kernel", nargs=2, type=Path, metavar=("A", "B"))
    args = ap.parse_args()
    if args.same_kernel:
        errors = check_same_kernel(*args.same_kernel)
    else:
        errors = check_core(ROOT, NAMES_LEFT, INCLUDES_LEFT) + check_boards(ROOT)
        if args.since:
            errors += check_same_build(args.since)
    for error in errors:
        print(f"[boards] {error}", file=sys.stderr)
    if not errors:
        print("[boards] PASS")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
