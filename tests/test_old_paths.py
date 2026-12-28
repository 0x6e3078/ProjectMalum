"""The links at the old paths: commands from notes that were made before docs/moved-files.txt."""
import os
import re
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FOLDERS = ("malum-kext", "malum-xlate", "malum-metal", "malum-air2v3d", "config")
TABLE = [line.split() for line in (ROOT / "docs/moved-files.txt").read_text(encoding="utf-8").splitlines()
         if line and line[0] != "#"]


def new_path(old: str) -> str:
    return next(n + old[len(o):] if o.endswith("/") else n for o, n in TABLE
                if old == o or o.endswith("/") and old.startswith(o))


class OldPathsTest(unittest.TestCase):
    def links(self):
        found = [p for folder in FOLDERS for p in sorted((ROOT / folder).iterdir()) if p.is_symlink()]
        self.assertTrue(found)
        return found

    def test_each_link_goes_where_the_table_says(self):
        for link in self.links():
            with self.subTest(link=link.name):
                self.assertFalse(os.path.isabs(os.readlink(link)))
                self.assertEqual(link.resolve(), ROOT / new_path(link.relative_to(ROOT).as_posix()))
                self.assertTrue(link.is_file())

    def test_nothing_else_is_in_the_old_folders(self):
        tracked = subprocess.run(["git", "ls-files", "-z", "--", *FOLDERS], cwd=ROOT, capture_output=True, text=True)
        if tracked.returncode:
            self.skipTest("not a git checkout")
        for name in filter(None, tracked.stdout.split("\0")):
            with self.subTest(name=name):
                self.assertTrue((ROOT / name).is_symlink() or name.endswith("/README.md"))

    def test_the_note_in_each_folder(self):
        for folder in FOLDERS:
            text = (ROOT / folder / "README.md").read_text(encoding="utf-8")
            self.assertTrue(text.startswith("# Moved\n"), folder)
            for target in re.findall(r"\]\(([^)]+)\)", text):
                self.assertTrue((ROOT / folder / target).is_file(), target)

    def test_the_scripts_start_through_their_links(self):
        for link in self.links():
            if link.suffix != ".py" or "argparse" not in link.read_text(encoding="utf-8"):
                continue
            with self.subTest(link=link.name):
                run = subprocess.run([sys.executable, "-B", link.relative_to(ROOT).as_posix(), "--help"], cwd=ROOT,
                                     capture_output=True, text=True, timeout=60)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertIn("usage:", run.stdout)


if __name__ == "__main__":
    unittest.main()
