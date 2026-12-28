"""scripts/check_format.py: new lines are checked, in .inc files too, and moved lines are not."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OLD = """static int  first_of_the_old_functions( int value ){
  return value+1;
}
static int  second_of_the_old_functions( int value ){
  return value+2;
}
"""
GOOD = "static int added(int value) {\n    return value + 3;\n}\n"
BAD = "static int  added( int value ){\n  return value+3;\n}\n"


@unittest.skipUnless(shutil.which("clang-format") and shutil.which("git"), "needs clang-format and git")
class TestCheckFormat(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tree = Path(tmp.name)
        shutil.copy(ROOT / ".clang-format", self.tree)
        self.main = self.tree / "drivers/v3d71/metal/main.m"
        self.part = self.tree / "drivers/v3d71/metal/plugin/part.inc"
        self.part.parent.mkdir(parents=True)
        self.main.write_text(OLD)
        self.git("init", "-q")
        self.commit()

    def git(self, *args):
        subprocess.run(["git", "-C", self.tree, "-c", "user.name=t", "-c", "user.email=t@example.invalid", *args],
                       check=True, capture_output=True)

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "x")

    def check(self):
        self.git("add", "-A")
        return subprocess.run([sys.executable, ROOT / "scripts/check_format.py", "HEAD"], cwd=self.tree,
                              capture_output=True, text=True)

    def test_moved_lines_keep_their_format(self):
        self.main.write_text('#include "plugin/part.inc"\n')
        self.part.write_text(OLD)
        self.assertEqual(self.check().returncode, 0)

    def test_new_lines_next_to_moved_ones(self):
        self.main.write_text('#include "plugin/part.inc"\n')
        self.part.write_text(OLD + GOOD)
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("part.inc (7:9)", result.stdout)
        self.part.write_text(OLD + BAD)
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn("part.inc.m:7:", result.stderr)

    def test_a_changed_line_in_a_part(self):
        self.part.write_text(OLD)
        self.commit()
        self.part.write_text(OLD.replace("value+2", "value+4"))
        self.assertEqual(self.check().returncode, 1)
        self.part.write_text(OLD.replace("  return value+2", "    return value + 4"))
        self.assertEqual(self.check().returncode, 0)

    def test_objective_c_in_a_part(self):
        self.part.write_text("- (id)objectAt:(int)index {\n    return [self find:index];\n}\n")
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_other_directories(self):
        (self.tree / "other.c").write_text(BAD)
        self.assertEqual(self.check().returncode, 0)


if __name__ == "__main__":
    unittest.main()
