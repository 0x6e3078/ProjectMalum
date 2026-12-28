"""The words of /private/tmp/malum_off all fit in what the plug-in reads of the file."""
import re
import unittest
from pathlib import Path

METAL = Path(__file__).resolve().parents[1] / "drivers/v3d71/metal"
CALL = re.compile(r'\b(?:rv_off|rv_off_word|mfws_off|merging)\("(\w+)"\)')


class TestSwitchWords(unittest.TestCase):
    def test_all_words_fit(self):
        limit = int(re.search(r"MALUM_SWITCH_BYTES (\d+)", (METAL / "switch_file.h").read_text())[1])
        words = set()
        for folder in ("plugin", "compositor"):
            for path in sorted((METAL / folder).iterdir()):
                if path.suffix in (".inc", ".c", ".h"):
                    words.update(CALL.findall(path.read_text()))
        self.assertGreater(len(words), 20)
        self.assertLess(len(" ".join(sorted(words))) + 1, limit)


if __name__ == "__main__":
    unittest.main()
