"""Verify MalumPi5NVMe publishes FUA-only IOStorageFeatures + exact IOMaximum transfer caps
without fabricated block geometry or speculative segment/DMA properties, and propagates FUA
(CDW12 bit 30) across direct, fast-4K, split/retry, and bounced paths including unaligned boundaries."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start, end="\n}\n"):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at : source.index(end, at) + len(end)]


class TestNvmeStorageProps(unittest.TestCase):
    def test_source_omits_fabricated_geometry_and_documents_no_plp_claim(self):
        nvme = source_tree.nvme_driver()
        props = (KEXT / "storage_props.hpp").read_text()

        # Must preserve FUA, Barrier, Unmap and exact max-transfer keys.
        self.assertIn('"Force Unit Access"', nvme)
        self.assertIn('"Barrier"', nvme)
        self.assertIn('"Unmap"', nvme)
        self.assertIn('"IOMaximumByteCountRead"', nvme)
        self.assertIn('"IOMaximumByteCountWrite"', nvme)
        self.assertIn('"IOMaximumBlockCountRead"', nvme)
        self.assertIn('"IOMaximumBlockCountWrite"', nvme)

        # Must explicitly state FUA makes no power-loss protection (PLP) claim.
        self.assertIn("makes no claim of drive power-loss protection (PLP)", nvme)

        # Must omit fabricated block geometry and speculative optional segment/DMA properties.
        for forbidden in (
            "Logical Block Size",
            "Physical Block Size",
            "IOMaximumSegmentCountRead",
            "IOMaximumSegmentCountWrite",
            "IOMaximumSegmentByteCountRead",
            "IOMaximumSegmentByteCountWrite",
            "IOMaximumSegmentAddressableBitCount",
            "phys_block_bytes",
            "derive_physical_block_bytes",
        ):
            self.assertNotIn(forbidden, nvme)
            self.assertNotIn(forbidden, props)

    def test_nvme_block_properties_and_fua_propagation(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        nvme = source_tree.nvme_driver()
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            (tmp_path / "vma2_kpi.hpp").write_text("#pragma once\n")
            (tmp_path / "storage_props.hpp").write_text((KEXT / "storage_props.hpp").read_text())
            (tmp_path / "nvme_publish_block_props.inc").write_text(
                cut(
                    nvme,
                    '    kpi_IORegistryEntry_setName(blk, "MalumPi5NVMe", nullptr);',
                    "        kpi_OSObject_release(feat);\n    }",
                )
            )
            rw_parts = [
                "IOReturn start_rw(",
                "IOReturn direct_rw(",
                "IOReturn bounced_rw(",
                "IOReturn direct_rw_fast_4k(",
                "IOReturn blk_doAsyncReadWrite(",
            ]
            (tmp_path / "nvme_fua_rw.inc").write_text("".join(cut(nvme, p) for p in rw_parts))
            exe = tmp_path / "nvme_storage_props_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-DMALUM_HOST_TEST",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-missing-field-initializers",
                    "-I",
                    str(tmp_path),
                    *KEXT.includes,
                    str(TESTS / "nvme_storage_props_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(res.returncode, 0, f"stderr:\n{res.stderr}\nstdout:\n{res.stdout}")
            self.assertIn("nvme_storage_props_driver: OK", res.stdout)


if __name__ == "__main__":
    unittest.main()
