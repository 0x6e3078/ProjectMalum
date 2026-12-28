"""scripts/move_to_boards.py on a small repository: files, includes, links, scripts and tests of a branch from before."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "scripts/move_to_boards.py"
TABLE = """# kext
malum-kext/neutral.hpp core/kext/neutral.hpp
malum-kext/chip.cpp drivers/chip/chip.cpp
malum-kext/README.md drivers/README.md
# graphics
malum-metal/ drivers/gpu/metal/
# kernel
config/ boards/pi/config/
"""
FILES = {
    "docs/moved-files.txt": TABLE,
    "docs/GUIDE.md": "See [the drivers](../malum-kext/README.md#top) and `malum-kext/chip.cpp`.\n",
    "malum-kext/neutral.hpp": "#pragma once\n",
    "malum-kext/chip.cpp": '#include "neutral.hpp"\n#include "../malum-metal/shared.h"\n',
    "malum-kext/README.md": "[guide](../docs/GUIDE.md) [chip](chip.cpp)\n",
    "malum-metal/shared.h": '#include "../malum-kext/neutral.hpp"\n',
    "malum-metal/deep/x.inc": '#include "../shared.h"\n#include "../../malum-kext/neutral.hpp"\n',
    "build.sh": 'cc -I"$root/malum-metal" malum-kext/chip.cpp -o build/malum-kext/chip.o\n',
    "tests/test_a.py": ('import subprocess\nimport unittest\nfrom pathlib import Path\n\n'
                        'KEXT = Path(__file__).resolve().parents[1] / "malum-kext"\n'
                        'RUN = ["c++", "-I", str(KEXT), str(KEXT / "chip.cpp")]\n'
                        'TOP = Path(chip.__file__).parent.parent / "build.sh"\n'),
    "tools/old.md": "malum-kext/chip.cpp\n",
    "config/usb.txt": "",
    "docs/CONFIG.md": "`config/usb.txt`\n",
}


class MoveTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        for name, text in FILES.items():
            self.write(name, text)
        self.git("init", "-q")
        self.commit()

    def write(self, name, text):
        (self.root / name).parent.mkdir(parents=True, exist_ok=True)
        (self.root / name).write_text(text)

    def git(self, *args):
        return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                              cwd=self.root, check=True, capture_output=True, text=True).stdout

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "x")

    def run_script(self, *args):
        return subprocess.run([sys.executable, str(SCRIPT), *args], cwd=self.root, capture_output=True, text=True)

    def read(self, name):
        return (self.root / name).read_text()

    def check_result(self):
        self.assertEqual(self.read("drivers/chip/chip.cpp"), '#include "neutral.hpp"\n#include "../gpu/metal/shared.h"\n')
        self.assertEqual(self.read("drivers/gpu/metal/shared.h"), '#include "../../../core/kext/neutral.hpp"\n')
        self.assertEqual(self.read("drivers/gpu/metal/deep/x.inc"),
                         '#include "../shared.h"\n#include "../../../../core/kext/neutral.hpp"\n')
        self.assertEqual(self.read("docs/GUIDE.md"), "See [the drivers](../drivers/README.md#top) and `drivers/chip/chip.cpp`.\n")
        self.assertEqual(self.read("drivers/README.md"), "[guide](../docs/GUIDE.md) [chip](chip/chip.cpp)\n")
        self.assertEqual(self.read("build.sh"),
                         'cc -I"$root/drivers/gpu/metal" drivers/chip/chip.cpp -o build/malum-kext/chip.o\n')
        self.assertEqual(self.read("tools/old.md"), "malum-kext/chip.cpp\n")
        self.assertEqual(self.read("docs/CONFIG.md"), "`boards/pi/config/usb.txt`\n")
        test = self.read("tests/test_a.py")
        self.assertIn("from pathlib import Path\n\nimport source_tree\n", test)
        self.assertIn('KEXT = source_tree.KEXT\nRUN = ["c++", *KEXT.includes, str(KEXT / "chip.cpp")]\n', test)
        self.assertIn('TOP = Path(__file__).resolve().parents[1] / "build.sh"\n', test)

    def test_all_at_once(self):
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.check_result()

    def test_one_area_after_the_other_gives_the_same(self):
        for area in ("kext", "graphics", "kernel"):
            result = self.run_script("--area", area)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.commit()
        self.check_result()

    def test_a_second_run_changes_nothing(self):
        self.run_script()
        self.commit()
        self.assertEqual(self.run_script().stdout, "0 files moved, 0 files changed\n")

    def test_links_and_notes_at_the_old_paths_stay(self):
        self.run_script()
        self.write("malum-kext/README.md", "# Moved\n")
        (self.root / "malum-kext/chip.cpp").symlink_to("../drivers/chip/chip.cpp")
        self.write("malum-metal/new.h", "")
        self.commit()
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.git("ls-files", "malum-kext", "malum-metal").split(), ["malum-kext/README.md", "malum-kext/chip.cpp"])
        self.assertTrue((self.root / "drivers/gpu/metal/new.h").is_file())

    def test_a_new_file_of_a_branch_needs_a_place(self):
        self.write("malum-kext/new.cpp", '#include "../malum-metal/shared.h"\n')
        self.commit()
        result = self.run_script()
        self.assertEqual(result.returncode, 1)
        self.assertIn("malum-kext/new.cpp", result.stderr)
        self.assertEqual(self.git("status", "--porcelain"), "")
        result = self.run_script("--also", "malum-kext/new.cpp", "drivers/experimental/other/new.cpp")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.read("drivers/experimental/other/new.cpp"), '#include "../../gpu/metal/shared.h"\n')

    def test_changes_that_are_not_committed_stay_safe(self):
        self.write("malum-kext/chip.cpp", "changed\n")
        self.assertIn("commit your changes first", self.run_script().stderr)
        self.assertEqual(self.read("malum-kext/chip.cpp"), "changed\n")

    def test_old_names(self):
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.run_script("--old-names").stdout.strip(), "")
        self.write("docs/GUIDE.md", "The code in malum-kext is C++.\n")
        self.assertEqual(self.run_script("--old-names").stdout, "docs/GUIDE.md:1: The code in malum-kext is C++.\n")


if __name__ == "__main__":
    unittest.main()
