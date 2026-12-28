"""scripts/check_boards.py: this repository passes, and each check fails when its rule is broken."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import check_boards  # noqa: E402

BOARD = 'name = "Test"\nowner = "somebody"\ndrivers = ["chip"]\nsources = ["main.cpp", "chip.cpp"]\n'


class Tree(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.write("core/kext/main.cpp", '// measured on a Pi 5 (BCM2712)\n#include "main.hpp"\nint a;\n')
        self.write("core/kext/main.hpp", "/* rp1 */\n")
        self.write("core/kext/tool.py", '"""For the bcm2712."""\nx = 1  # v3d\n')
        self.write("drivers/chip/chip.cpp", '#include "chip.hpp"\n#include "main.hpp"\n')
        self.write("drivers/chip/chip.hpp", "")
        self.write("drivers/experimental/new/new.hpp", "")
        self.write("boards/test/board.toml", BOARD)
        self.write("boards/test/kext/board.hpp", "")

    def write(self, name, text):
        (self.root / name).parent.mkdir(parents=True, exist_ok=True)
        (self.root / name).write_text(text)

    def errors(self, names=None, includes=None):
        return check_boards.check_core(self.root, names or {}, includes or {}) + check_boards.check_boards(self.root)

    def fails(self, *messages):
        errors = self.errors()
        self.assertEqual(len(errors), len(messages), errors)
        for message in messages:
            self.assertTrue(any(message in e for e in errors), (message, errors))


class RulesTest(Tree):
    def test_this_repository(self):
        self.assertEqual(check_boards.check_core(ROOT, check_boards.NAMES_LEFT, check_boards.INCLUDES_LEFT), [])
        self.assertEqual(check_boards.check_boards(ROOT), [])

    def test_a_tree_that_keeps_the_rules(self):
        self.assertEqual(self.errors(), [])

    def test_core_names_a_chip(self):
        for line in ('kprintf("bcm2712");', "int rp1_reset;", "bool isPi5;", "#define RK3588 1", "void mali_start();", "v3d();",
                     'x("raspberrypi,5");', "int cyw43_up;"):
            with self.subTest(line=line):
                self.write("core/kext/main.cpp", line + "\n")
                self.fails("core/kext/main.cpp:1: core code names a board or chip")

    def test_ordinary_words_are_not_chips(self):
        self.write("core/kext/main.cpp", "int api50, normal, formalism, warp1, sharp10, pipe5, rk3;\n")
        self.assertEqual(self.errors(), [])

    def test_a_core_file_named_after_a_chip(self):
        self.write("core/kext/fan_bcm2712.hpp", "")
        self.fails("fan_bcm2712.hpp: the file is named after")

    def test_core_includes_a_driver(self):
        self.write("core/kext/main.cpp", '#include "chip.hpp"\n')
        self.fails("core code includes chip.hpp, which belongs to a driver")

    def test_an_exception_is_needed_or_goes(self):
        self.write("core/kext/main.cpp", 'x("PI5");\n')
        self.assertEqual(self.errors({"core/kext/main.cpp": {"pi5"}}), [])
        self.write("core/kext/main.cpp", "\n")
        self.assertIn("doesn't need its exception for pi5", "".join(self.errors({"core/kext/main.cpp": {"pi5"}})))

    def test_a_board_uses_a_driver_that_it_does_not_list(self):
        self.write("drivers/other/other.cpp", "")
        self.write("drivers/other/other.hpp", "")
        self.write("boards/test/board.toml", BOARD.replace('"chip.cpp"', '"chip.cpp", "other.cpp"'))
        self.fails("other.cpp is in none of its folders")
        self.write("boards/test/board.toml", BOARD)
        self.write("drivers/chip/chip.cpp", '#include "other.hpp"\n')
        self.fails("drivers/chip/chip.cpp: other.hpp is in no driver that boards/test lists")

    def test_a_supported_board_uses_something_experimental(self):
        self.write("boards/test/board.toml", BOARD.replace('["chip"]', '["chip", "experimental/new"]'))
        self.fails("a supported board can't use drivers/experimental/new")
        self.write("boards/test/board.toml", BOARD)
        self.write("drivers/chip/chip.cpp", '#include "../experimental/new/new.hpp"\n')
        self.fails("which is experimental")

    def test_an_experimental_board_may(self):
        self.write("boards/experimental/new/board.toml", BOARD.replace('["chip"]', '["chip", "experimental/new"]'))
        self.assertEqual(self.errors(), [])

    def test_nobody_owns_the_board(self):
        self.write("boards/test/board.toml", BOARD.replace('owner = "somebody"\n', ""))
        self.fails("names no owner")

    def test_two_files_with_one_name(self):
        self.write("drivers/chip/main.hpp", "")
        self.fails("two files are named main.hpp: core/kext/main.hpp, drivers/chip/main.hpp")

    def test_a_setting_for_a_file_that_is_not_built(self):
        self.write("boards/test/board.toml", BOARD + 'fast = ["gone.cpp"]\n')
        self.fails("gone.cpp has a setting, but isn't in sources")


@unittest.skipUnless((ROOT / ".git").exists(), "compares two commits, so it needs a git checkout")
class SameBuildTest(unittest.TestCase):
    """Rule 4, with the compiler replaced: what counts as a change for another board, and that a difference is an error."""

    def check(self, changed, before=b"same", after=b"same"):
        results = iter(({"a.o": before}, {"a.o": after}))
        real = check_boards.git
        with mock.patch.object(check_boards, "git", lambda *a: "\n".join(changed) if a[0] == "diff" else real(*a)), \
                mock.patch.object(check_boards, "objects", lambda *a: next(results)), \
                mock.patch("builtins.print"):
            return check_boards.check_same_build("HEAD")

    def test_a_change_for_the_pi_may_change_the_pi(self):
        self.assertEqual(self.check(["core/kext/a.cpp", "boards/raspberry-pi-5/kext/b.cpp", "boards/README.md"], after=b"new"), [])

    def test_a_change_for_another_board_may_not(self):
        for new in ("drivers/experimental/rk3588/pcie.cpp", "drivers/rk3588/pcie.cpp", "boards/orange-pi-5/board.toml"):
            with self.subTest(new=new):
                self.assertEqual(self.check([new, "core/kext/a.cpp"]), [])
                self.assertIn("changes the Raspberry Pi 5's drivers: a.o", self.check([new, "core/kext/a.cpp"], after=b"new")[0])
        self.assertIn("core/kernel/x.py: this goes into the Raspberry Pi 5's kernel too",
                      self.check(["boards/experimental/orange-pi-5/board.toml", "core/kernel/x.py"])[0])


class SameKernelTest(unittest.TestCase):
    def check(self, a, b):
        with tempfile.TemporaryDirectory() as work:
            paths = [Path(work) / n for n in "ab"]
            for path, data in zip(paths, (a, b)):
                path.write_bytes(data)
            return subprocess.run([sys.executable, str(ROOT / "scripts/check_boards.py"), "--same-kernel", *paths],
                                  capture_output=True, text=True)

    def test_only_the_seed_may_differ(self):
        def kernel(seed, last=b"\0"):
            return bytes(5000) + b"random-seed".ljust(32, b"\0") + (256).to_bytes(4, "little") + seed * 256 + bytes(4000) + last

        self.assertEqual(self.check(kernel(b"a"), kernel(b"b")).returncode, 0)
        result = self.check(kernel(b"a"), kernel(b"b", b"\1"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("differ in 1 bytes outside the random seed", result.stderr)
        self.assertIn("different sizes", self.check(kernel(b"a"), kernel(b"a") + b"\0").stderr)


if __name__ == "__main__":
    unittest.main()
