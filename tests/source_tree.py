"""Where the tests find the code, whichever folder it is in.

    KEXT / "irq_wait.hpp"       the file, from core/kext, a driver or the Pi's board folder
    *KEXT.includes              the -I options for a compiler
    KEXT.glob("*.cpp")          every file that fits, from all of them

KEXT is the code that runs in the kernel, XLATE what makes and packs the kernel and the installer. The names of the
files are different in all of these folders; scripts/check_boards.py checks that. Importing this module also puts the
folders with Python modules on sys.path.
"""
import os
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PI = "boards/raspberry-pi-5"


class Folders:
    def __init__(self, *patterns: str) -> None:
        self.folders = [f for p in patterns for f in sorted(ROOT.glob(p)) if f.is_dir()]

    def __truediv__(self, name: str) -> Path:
        for folder in self.folders:
            if (folder / name).exists():
                return folder / name
        raise FileNotFoundError(f"{name} is in none of {', '.join(str(f.relative_to(ROOT)) for f in self.folders)}")

    def glob(self, pattern: str) -> list:
        return [path for folder in self.folders for path in folder.glob(pattern)]

    @property
    def includes(self) -> list:
        return [f"-I{folder}" for folder in self.folders]

    @property
    def python_path(self) -> str:
        """PYTHONPATH for a script that a test starts."""
        return os.pathsep.join(str(folder) for folder in self.folders)


KEXT = Folders("core/kext", "drivers/*", f"{PI}/kext")
XLATE = Folders("core/kernel", "core/installer", f"{PI}/boot", f"{PI}/installer", "drivers/*", f"{PI}/config")


def nvme_driver() -> str:
    """The Pi's NVMe driver in one piece, as the compiler sees it: nvme_bcm2712.cpp with core's nvme_drive_code.hpp in it. What
    the core part has from the chip's file is filled in, so that a test can cut single functions out."""
    chip, include = (KEXT / "nvme_bcm2712.cpp").read_text(encoding="utf-8"), '#include "nvme_drive_code.hpp"\n'
    core = (KEXT / "nvme_drive_code.hpp").read_text(encoding="utf-8").replace("#pragma once\n", "")
    names = dict(re.findall(r"constexpr [\w :*]+?(\w+) =\s*([^;]+);", chip[chip.index("namespace chip {"):chip.index("} // namespace chip")]))
    log = re.search(r'#define MALUM_NVME_LOG "(.*)"', chip)[1]
    busy = re.search(r"void busy\(\) noexcept \{\s*(.*);\s*\}", chip)[1]
    assert names["kReadOnly"] == "false"  # so the compiler leaves these out
    core, guards = re.subn(r"    if constexpr \(chip::kReadOnly\) \{\n(?: {8}.*\n)+    \}\n", "", core)
    assert guards == 6
    for left, right in (("(!chip::kReadOnly || g_may_write)", "!chip::kReadOnly"), ("chip::kReadOnly && !g_may_write", "chip::kReadOnly")):
        assert core.count(left) == 1, left
        core = core.replace(left, right)
    core, declared = re.subn(r"bool g_may_write = false;.*\n", "", core)
    assert declared == 1 and "g_may_write" not in core
    core = re.sub(r'MALUM_NVME_LOG\s*"', f'"{log}', re.sub(r"chip::(k\w+)", lambda m: names[m[1]], core))
    core = core.replace("chip::busy()", busy).replace("phys_to_dma(", "phys_to_bcm2712_dma(")
    for declared in ("DeviceDone stop_controller_dma(", "const char *setup_interrupt(", "static bool find_drive("):
        core, n = re.subn(re.escape(declared) + r"[^;{]*;\n", "", core)
        assert n == 1 and chip.count(declared) == 1, declared
    constants = re.findall(r"inline constexpr uint32_t kPci\w+ = .*\n", chip)
    for line in constants:
        chip = chip.replace(line, "")
    top = "/* NVMe Controller Registers (BAR0) */\n"  # where the tests that take all types and constants start
    assert constants and core.count(top) == 1
    core = core.replace(top, top + "".join(constants))
    core = re.sub(r"^ +diag::[^;]*;\n", "", core, flags=re.M)  # only for the log
    assert chip.count(include) == 1
    return chip.replace(include, core)


for _folder in {f.parent for f in (*KEXT.glob("*.py"), *XLATE.glob("*.py"))}:
    if str(_folder) not in sys.path:
        sys.path.insert(1, str(_folder))
