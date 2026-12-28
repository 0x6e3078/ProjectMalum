#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile rosetta_hook.c into the HOOK_WORDS list of rosetta_nep_patch.py.

Run it after a change to rosetta_hook.c. The list is in the script so that patching Rosetta on a Mac needs no
compiler. Another compiler version may give other words for the same source: tests/test_rosetta_hook.py checks what
the words do.
"""
from __future__ import annotations

import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "rosetta_hook.c"
SCRIPT = HERE / "rosetta_nep_patch.py"
# The emitter jumps to the first word. append() is the emitter's first instruction, which that jump replaced, and a
# jump to its second one: the only word that depends on where the hook is.
START = """
    .globl append
    b hook
append:
    stp x20, x19, [sp, #-32]!
    b emitter + 4
"""
RETURN = 2


def compile_hook(source: Path = SOURCE) -> list[int | None]:
    with tempfile.TemporaryDirectory() as td:
        start, elf, raw = Path(td, "start.S"), Path(td, "hook"), Path(td, "hook.bin")
        start.write_text(START)
        subprocess.run(
            ["aarch64-linux-gnu-gcc", "-Os", "-Wall", "-Wextra", "-Werror", "-ffreestanding", "-mgeneral-regs-only",
             "-ffixed-x18", "-fno-jump-tables", "-fno-stack-protector", "-fno-asynchronous-unwind-tables",
             "-mbranch-protection=none", "-nostdlib", "-static", "-fno-pic", "-no-pie", "-Wl,--build-id=none,-e,0",
             "-Wl,-Ttext=0x100000", "-Wl,--defsym=emitter=0x80000", str(start), str(source), "-o", str(elf)],
            check=True,
        )
        sections = subprocess.run(["aarch64-linux-gnu-objdump", "-h", str(elf)], capture_output=True, text=True,
                                  check=True).stdout
        if re.search(r"\.(rodata|data|bss|got)\b", sections):
            raise SystemExit("the hook must be code only:\n" + sections)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(raw)], check=True)
        code = raw.read_bytes()
    words: list[int | None] = list(struct.unpack(f"<{len(code) // 4}I", code))
    words[RETURN] = None
    return words


def main() -> int:
    words = compile_hook()
    items = ["None" if w is None else f"0x{w:08X}" for w in words]
    rows = ["    " + ", ".join(items[i : i + 8]) + "," for i in range(0, len(items), 8)]
    text = SCRIPT.read_text()
    new, count = re.subn(r"(?<=\nHOOK_WORDS = \[\n).*?(?=\n\]  # fmt: skip)", "\n".join(rows), text, count=1,
                         flags=re.DOTALL)
    if count != 1:
        raise SystemExit(f"{SCRIPT}: no HOOK_WORDS list")
    SCRIPT.write_text(new)
    print(f"{len(words)} words" + ("" if new != text else ", no change"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
