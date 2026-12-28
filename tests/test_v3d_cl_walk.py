"""The kext's V3D 7.1 packet lengths match the generated Mesa pack header they come from."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PACK = ROOT / "drivers/v3d71/metal/v3d_packet_v71_pack.h"
WALK = ROOT / "drivers/v3d71/v3d_cl_walk.hpp"


class TestClPacketLengths(unittest.TestCase):
    def test_table_matches_pack_header(self):
        src = PACK.read_text()
        ops = dict(re.findall(r"#define V3D71_(\w+)_opcode\s+(\d+)", src))
        lengths = dict(re.findall(r"#define V3D71_(\w+)_length\s+(\d+)", src))
        expected = {}
        for name, op in ops.items():
            expected.setdefault(int(op), set()).add(int(lengths[name]))
        for op, lens in expected.items():
            self.assertEqual(len(lens), 1, f"opcode {op} has several lengths: {lens}")
        expected = {op: lens.pop() for op, lens in expected.items()}

        table = WALK.read_text().split("kClOpLengths[] = {", 1)[1].split("};", 1)[0]
        got = {int(op): int(n) for op, n in re.findall(r"\{(\d+),\s*(\d+)\}", table)}
        self.assertEqual(got, expected)


if __name__ == "__main__":
    unittest.main()
