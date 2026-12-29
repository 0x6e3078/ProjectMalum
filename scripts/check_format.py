#!/usr/bin/env python3
"""Check the C, C++ and Objective-C lines added since a commit with clang-format: check_format.py BASE

Run from the top of the repository by check.sh. Lines that only moved keep the format they had.
"""

import re
import subprocess
import sys
from pathlib import Path

DIRS = re.compile(r"^(core|drivers|boards|malum-audio)/")
GENERATED = re.compile(r"(v3d_packet_v71_pack|v3d71_shaders_gen)\.h$")
PATTERNS = ["*.c", "*.cc", "*.cpp", "*.h", "*.hpp", "*.inc", "*.m", "*.mm"]
COLOURS = {"new": "green", "newMoved": "magenta", "meta": "normal", "frag": "normal", "func": "normal"}
ADDED, MOVED = "\x1b[32m+", "\x1b[35m+"


def added_lines(base: str) -> dict[str, list[int]]:
    """The numbers of the new lines per file. git marks blocks of moved lines only by colour."""
    config = [arg for name, colour in COLOURS.items() for arg in ("-c", f"color.diff.{name}={colour}")]
    diff = subprocess.check_output(
        ["git", *config, "diff", "-U0", "--no-ext-diff", "--color=always", "--color-moved=blocks",
         "--diff-filter=ACMR", base, "--", *PATTERNS],
        encoding="utf-8", errors="replace",
    )
    result: dict[str, list[int]] = {}
    name, number = None, 0
    for line in diff.split("\n"):
        if line.startswith((ADDED, MOVED)):
            if name and line.startswith(ADDED):
                result.setdefault(name, []).append(number)
            number += 1
            continue
        plain = re.sub(r"\x1b\[[0-9;]*m", "", line)
        if plain.startswith("+++ b/"):
            name = plain[6:]
            if not DIRS.match(name) or GENERATED.search(name):
                name = None
        elif hunk := re.match(r"@@ \S+ \+(\d+)", plain):
            number = int(hunk[1])
    return result


def ranges(numbers: list[int]) -> list[str]:
    spans: list[list[int]] = []
    for number in numbers:
        if spans and number == spans[-1][1] + 1:
            spans[-1][1] = number
        else:
            spans.append([number, number])
    return [f"{first}:{last}" for first, last in spans]


def main() -> int:
    files = added_lines(sys.argv[1])
    if not files:
        print("[FMT] No changed active C/C++/ObjC lines in range")
    failed = False
    for name, numbers in sorted(files.items()):
        spans = ranges(numbers)
        # clang-format takes the language from the file name; .inc files are parts of an Objective-C or C file
        shown = f"{name}.m" if name.endswith(".inc") else name
        result = subprocess.run(
            ["clang-format", "--dry-run", "--Werror", "--style=file", f"--assume-filename={shown}",
             *(f"--lines={span}" for span in spans)],
            input=Path(name).read_bytes(), capture_output=True,
        )
        if result.returncode != 0:
            # newer versions say <stdin> instead of the name they were given
            print(result.stderr.decode(errors="replace").replace("<stdin>:", f"{shown}:"), file=sys.stderr)
            failed = True
        else:
            print(f"[FMT] PASS {name} ({', '.join(spans)})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
