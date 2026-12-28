"""core/kext/board_file.py: reads board.toml like a TOML reader does, and gives a board only its own drivers."""
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import source_tree  # noqa: E402

import board_file  # noqa: E402

try:
    import tomllib
except ModuleNotFoundError:  # Python 3.10
    tomllib = None

BOARD = 'name = "Test"\nowner = "somebody"\ndrivers = ["chip"]\nsources = [\n    "a.cpp",  # first\n    "b.cpp",\n]\n'


class ParseTest(unittest.TestCase):
    @unittest.skipUnless(tomllib, "needs tomllib")
    def test_same_as_tomllib(self):
        paths = sorted((source_tree.ROOT / "boards").glob("**/board.toml"))
        self.assertTrue(paths)
        for text in (BOARD, *(p.read_text(encoding="utf-8") for p in paths)):
            self.assertEqual(board_file.parse(text), tomllib.loads(text))

    def test_what_it_does_not_read_is_an_error(self):
        for text in ("[table]\n", "sources = [1, 2]\nx\n", "name = 'single'\n", 'name = "a"\nname = "b"\n', 'name = "a\n'):
            with self.subTest(text=text), self.assertRaises(ValueError):
                board_file.parse(text)


class LoadTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        for name in ("core/kext/a.cpp", "drivers/chip/b.cpp", "drivers/other/c.cpp", "boards/test/kext/d.cpp"):
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            (self.root / name).touch()

    def load(self, text):
        (self.root / "boards/test/board.toml").write_text(text)
        return board_file.load(self.root / "boards/test", self.root)

    def test_files_come_from_core_the_listed_drivers_and_the_board(self):
        board = self.load(BOARD)
        self.assertEqual(board.sources, ("a.cpp", "b.cpp"))
        self.assertEqual([board.path(n).parent.name for n in ("a.cpp", "b.cpp", "d.cpp")], ["kext", "chip", "kext"])
        with self.assertRaisesRegex(SystemExit, "c.cpp is in none of its folders"):
            board.path("c.cpp")

    def test_mistakes(self):
        for text, message in ((BOARD.replace('"chip"', '"chop"'), "there is no drivers/chop"),
                              (BOARD + 'owners = "x"\n', "owners isn't a field"),
                              (BOARD + 'fast = "a.cpp"\n', "fast isn't a field of a board file, or has the wrong kind"),
                              ("name\n", "not a board file")):
            with self.subTest(message=message), self.assertRaisesRegex(SystemExit, message):
                self.load(text)

    def test_an_experimental_board_has_to_be_asked_for(self):
        folder = self.root / "boards/experimental/new"
        (folder / "kext").mkdir(parents=True)
        (folder / "board.toml").write_text(BOARD)
        with mock.patch.object(board_file, "BOARDS", self.root / "boards"), \
                mock.patch.object(board_file, "ROOT", self.root):
            with self.assertRaisesRegex(SystemExit, "Add --experimental"):
                board_file.find("new")
            with self.assertRaisesRegex(SystemExit, "no board other; there are: new"):
                board_file.find("other")

    def test_the_pi(self):
        board = board_file.find("raspberry-pi-5")
        self.assertFalse(board.experimental)
        for name in board.sources:
            self.assertTrue(board.path(name).is_file())


if __name__ == "__main__":
    unittest.main()
