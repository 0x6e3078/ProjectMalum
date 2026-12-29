#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Malum's own modules are the ones that get loaded, whatever else is installed (PyPI has a package called gpt)."""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BOARD = "boards/raspberry-pi-5"
FOLDERS = (f"{BOARD}/boot", f"{BOARD}/installer", "core/kernel", "core/installer", "drivers/rp1", "drivers/cyw43455")
FILES = [path for folder in FOLDERS for path in sorted((ROOT / folder).glob("*.py"))]
NAMES = [path.stem for path in FILES]
# Everything that is started by itself, by a person, by install.sh or by another part.
SCRIPTS = [f"{BOARD}/installer/{name}.py" for name in
           ("malum_install", "install_linux", "linux_build", "build_nvme_image", "update_metal_bundle")]
SCRIPTS += [f"{BOARD}/boot/malum_pack.py", f"{BOARD}/boot/build_kernel.py", "core/kernel/extract_ipsw.py",
            "core/kernel/malum_xlate.py", "core/kernel/inject_el1_shim.py", "core/installer/install_helper.py",
            "core/installer/install_drive.py"]
# Loads a script the way Python does when it is started, with one more folder of installed packages. Then says which of the
# names in argv[3:] came from somewhere else than the source tree.
START = """
import runpy, site, sys
from pathlib import Path
script, packages, *names = sys.argv[1:]
sys.path[:1] = [] if sys.flags.isolated else [str(Path(script).parent)]
site.addsitedir(packages)
runpy.run_path(script, run_name="started")
root = Path(script).resolve().parents[{up}]
wrong = [n for n in names if n in sys.modules and root not in Path(sys.modules[n].__file__).resolve().parents]
print("from elsewhere:", wrong, "of", len([n for n in names if n in sys.modules]))
sys.exit(bool(wrong))
"""


class MalumPaths(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        folder = tempfile.TemporaryDirectory()
        cls.addClassCleanup(folder.cleanup)
        cls.packages = Path(folder.name)
        for name in NAMES:
            (cls.packages / name).mkdir()
            (cls.packages / name / "__init__.py").write_text(f"raise ImportError('the installed package {name} was loaded')\n")

    def start(self, script: str, *options: str) -> None:
        code = START.replace("{up}", str(len(Path(script).parts) - 1))
        env = {k: v for k, v in os.environ.items() if k != "PYTHONPATH"}
        r = subprocess.run([sys.executable, "-B", *options, "-c", code, str(ROOT / script), str(self.packages), *NAMES],
                           capture_output=True, text=True, env=env, cwd=self.packages.parent, stdin=subprocess.DEVNULL, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-1500:])

    def test_installed_packages_with_our_names_are_left_alone(self) -> None:
        for script in SCRIPTS:
            with self.subTest(script):
                self.start(script)

    def test_the_same_with_python_isolated(self) -> None:
        for script in SCRIPTS:
            if "malum_paths" in (ROOT / script).read_text(encoding="utf-8"):  # the others need their own folder from Python
                with self.subTest(script):
                    self.start(script, "-I")

    def test_our_names_are_not_pythons(self) -> None:
        """Our folders are in front, so a module of ours with such a name would take the place of Python's."""
        self.assertEqual(sorted(set(NAMES) & set(getattr(sys, "stdlib_module_names", sys.builtin_module_names))), [])
        self.assertEqual(sorted({name for name in NAMES if NAMES.count(name) > 1}), [])


if __name__ == "__main__":
    unittest.main()
