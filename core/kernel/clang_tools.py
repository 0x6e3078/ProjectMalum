# SPDX-License-Identifier: MIT
"""Build the freestanding AArch64 parts with clang and elflink.py instead of an aarch64-linux-gnu toolchain.

This is how a Mac builds them: the Xcode command line tools have the compiler, elflink.py is the linker. Linux keeps
its toolchain; MALUM_TOOLS=clang takes this path there as well, for the tests."""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

import elflink

TARGET = "--target=aarch64-none-elf"


def enabled() -> bool:
    choice = os.environ.get("MALUM_TOOLS", "clang" if sys.platform == "darwin" else "gnu")
    if choice not in ("clang", "gnu"):
        raise SystemExit(f"MALUM_TOOLS is {choice}; it can be clang or gnu")
    return choice == "clang"


def flags_for(src: Path, flags: list[str] | tuple[str, ...]) -> list[str]:
    """The flags one source is built with. -mgeneral-regs-only is for code made from C: clang 14 (Debian 12, and the
    newest on macOS 12) also refuses vector instructions in assembly with it, whatever the file's .arch says."""
    return [flag for flag in flags if src.suffix != ".S" or flag != "-mgeneral-regs-only"]


def compile_objects(work: Path, sources: list[Path], flags: list[str]) -> list[tuple[str, bytes]]:
    """Compile or assemble each source into work and return the objects for elflink.link()."""
    objects = []
    for src in sources:
        obj = work / f"{src.name}.o"
        subprocess.run(["clang", TARGET, *flags_for(src, flags), "-c", str(src), "-o", str(obj)], check=True)
        objects.append((str(obj), obj.read_bytes()))
    return objects


def build(work: Path, sources: list[Path], flags: list[str], script: str,
          defsyms: dict[str, int] | None = None) -> elflink.Linked:
    work.mkdir(parents=True, exist_ok=True)
    return elflink.link(compile_objects(work, sources, flags), script, defsyms=defsyms)


def text_only(linked: elflink.Linked, what: str) -> bytes:
    """The code of a part that must not need any other section."""
    extra = [name for name, section in linked.sections.items() if name != ".text" and section[2]]
    if extra:
        raise RuntimeError(f"{what} must be pure .text; found {', '.join(extra)}")
    return linked.data(".text")
