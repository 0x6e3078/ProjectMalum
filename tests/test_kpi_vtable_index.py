# SPDX-License-Identifier: MIT
"""A call through kpi_vtable_X[...] has to skip the two words before the first function of a C++ vtable."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
USE = re.compile(r"\bkpi_vtable_\w+\[\s*([^\]\s][^\]]*)\]")


class KpiVtableIndex(unittest.TestCase):
    def test_every_index_skips_the_two_header_words(self):
        seen = 0
        for folder in ("core", "drivers"):
            for path in sorted((ROOT / folder).rglob("*.[ch]pp")):
                for line, text in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
                    for index in USE.findall(text):
                        seen += 1
                        with self.subTest(file=str(path.relative_to(ROOT)), line=line):
                            self.assertRegex(index, r"^2u? \+ ")
        self.assertGreaterEqual(seen, 4)


if __name__ == "__main__":
    unittest.main()
