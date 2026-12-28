"""Exercise the fixed shader compiler and linker without updating any files."""
from pathlib import Path
import copy
import json
import subprocess
import sys
import unittest

PROJECT = Path(__file__).resolve().parents[2]
OUT = PROJECT / "build/graphics/out"
sys.path.insert(0, str(PROJECT / "drivers/v3d71/metal/shaders"))
import link  # noqa: E402


class FixedPrograms(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        result = subprocess.run([OUT / "bin/compile-fixed"], capture_output=True, text=True, check=True)
        cls.groups = [json.loads(row) for row in result.stdout.splitlines()]

    def setUp(self):
        self.pins = link.manifest()
        self.records = copy.deepcopy(self.groups)

    def image(self):
        return link.link(self.records, self.pins)

    def test_complete_table(self):
        image = self.image()
        self.assertEqual(len(image.pipelines), 9)
        self.assertEqual(set(image.kernels), {"cs_saxpy_f32", "cs_fill_u32"})
        self.assertEqual(len(image.uploads), 29)
        generated = OUT / "generated/malum_programs.h"
        self.assertEqual(generated.read_text().splitlines(), list(link.header(image)))

    def test_every_stage_has_its_own_code_and_bindings(self):
        image = self.image()
        transfers = iter(image.uploads)
        cursor = 0
        for group in self.records:
            render = "pipeline" in group
            stages = (image.pipelines[group["pipeline"]] if render else image.kernels[group["kernel"]])
            for role in (link.RENDER if render else ("compute",)):
                program = group[role]
                offset, first, count, *state = stages[role]
                start, words = next(transfers)
                self.assertEqual(offset, start * 8)
                self.assertEqual(offset % 64, 0)
                self.assertEqual(image.words[start:start + words], program["code"] + ["0", "0"])
                self.assertEqual(first, cursor)
                self.assertEqual(image.uniforms[first:first + count], program["uniforms"])
                self.assertEqual(state, program["state"])
                cursor += count
        self.assertEqual(cursor, len(image.uniforms))

    def test_sampler_reads_all_four_channels(self):
        for label in ("quad_sampler", "mesh_sampler"):
            draw = next(group for group in self.records if group.get("pipeline") == label)
            # V3D TMU parameter 0 bits 0..3 select returned words. An RGBA8
            # sample needs two words, each containing two 16-bit components.
            tmu = [(kind, value) for kind, value in draw["fragment"]["uniforms"] if kind in (6, 7)]
            # P1 bit 2 masks helper pixels. The format bit stays clear for
            # half returns and bit 1 stays clear for normalized coordinates.
            self.assertEqual(tmu, [(6, 3), (7, 1 << 2)])

    def test_duplicates_and_missing_programs(self):
        self.records.append(self.records[0])
        with self.assertRaisesRegex(ValueError, "duplicate"):
            self.image()
        self.records.pop()
        self.records.pop()
        with self.assertRaisesRegex(ValueError, "manifest"):
            self.image()

    def test_malformed_pipeline(self):
        draw = self.records[0]
        draw["vertex"] = draw["coordinate"]
        with self.assertRaisesRegex(ValueError, "duplicate"):
            self.image()
        del draw["fragment"]
        with self.assertRaisesRegex(ValueError, "incomplete"):
            self.image()

    def test_changes_are_rejected(self):
        for record in (r for group in self.records for r in group.values() if isinstance(r, dict)):
            for field in ("code", "uniforms", "state"):
                with self.subTest(name=record["name"], field=field):
                    record[field].append(0)
                    with self.assertRaisesRegex(ValueError, "changed"):
                        self.image()
                    record[field].pop()

    def test_image_bounds_include_guards_and_alignment(self):
        image = link.Image()
        small = {"code": ["1"], "state": [0] * 16, "uniforms": []}
        image.place(small)
        self.assertEqual(image.place(small)[0], 64)
        remaining = link.CAPACITY // 8 - 16 - 2
        image.place(dict(small, code=["1"] * remaining))
        self.assertEqual(len(image.words) * 8, link.CAPACITY)
        with self.assertRaisesRegex(ValueError, "resident buffer"):
            image.place(small)
        with self.assertRaisesRegex(ValueError, "descriptor"):
            link.Image().place(dict(small, state=[256] * 16))
        with self.assertRaisesRegex(ValueError, "uniform table"):
            link.Image().place(dict(small, uniforms=[[0, 0]] * 65536))


if __name__ == "__main__":
    unittest.main()
