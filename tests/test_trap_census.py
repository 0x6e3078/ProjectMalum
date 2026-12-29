"""Host unit tests for trap_census.{hpp,cpp} and the EL1 shim's side of its ABI."""

import importlib.util
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
REPO = TESTS.parent
KEXT = source_tree.KEXT
SHIM = REPO / "core/kernel/malum_el1_shim.c"


def _build_mod():
    spec = importlib.util.spec_from_file_location("build_malum_kext_trap_census_test", KEXT / "build_malum_kext.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _define(text: str, name: str) -> int:
    found = re.search(rf"^#define {name} (0x[0-9a-fA-F]+|\d+)", text, re.M)
    if not found:
        raise AssertionError(f"#define {name} not found")
    return int(found.group(1), 0)


class TestTrapCensus(unittest.TestCase):
    def test_trap_census_host_suite(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            subprocess.run(
                [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(tmp)],
                check=True,
                capture_output=True,
            )
            exe = tmp / "trap_census_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-DMALUM_HOST_TEST",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-pthread",
                    *KEXT.includes,
                    "-I",
                    str(tmp),
                    str(TESTS / "trap_census_driver.cpp"),
                    str(KEXT / "trap_census.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        self.assertIn("all assertions passed", res.stdout)

    def test_shim_and_kext_agree_on_the_abi(self):
        shim = SHIM.read_text()
        header = (KEXT / "trap_census.hpp").read_text()
        build = _build_mod()

        # The switch is the first two words of the kext RW region; the record pointer must be kext code.
        self.assertEqual(_define(shim, "TRAP_ABI_VA"), build.KEXT_RW_VA)
        self.assertEqual(_define(shim, "TRAP_KEXT_RX_VA"), build.KEXT_RX_VA)
        self.assertEqual(_define(shim, "TRAP_KEXT_RX_MAX"), build.KEXT_RX_MAX)

        magic = int(re.search(r"kAbiMagic = (0x[0-9a-fA-F]+)ULL", header).group(1), 16)
        self.assertEqual(_define(shim, "TRAP_ABI_MAGIC"), magic)
        self.assertEqual(magic.to_bytes(8, "little"), b"TRAPCNS2")
        flag = int(re.search(r"kFlagCorecryptoRw = (\d+)ULL", header).group(1))
        self.assertEqual(_define(shim, "TRAP_ABI_FLAG_CORECRYPTO_RW"), flag)
        # The shim reads the flags as the third word; the struct has to keep that layout.
        self.assertRegex(
            re.search(r"struct Abi \{(.*?)\n\};", header, re.S).group(1),
            r"uint64_t magic;\s*RecordFn record;[^\n]*\n\s*uint64_t flags;",
        )
        self.assertIn("abi[0] == TRAP_ABI_MAGIC ? abi[2] : 0ULL", shim)
        # malum_rosetta_cpu: same field in both, and the kext's default is the shim's.
        shift = int(re.search(r"kRosettaCpuShift = (\d+)u;", header).group(1))
        self.assertEqual(_define(shim, "TRAP_ABI_ROSETTA_CPU_SHIFT"), shift)
        self.assertEqual(_define(shim, "TRAP_ABI_ROSETTA_CPU_MASK"), 0xFF << shift)
        default = int(re.search(r"kRosettaCpuDefault = (\d+)u;", header).group(1))
        self.assertEqual(_define(shim, "TRANSLATED_CPU"), default)

        # Interrupt words: the shim uses word indices, EL2 a physical address.
        self.assertEqual(_define(shim, "TRAP_ABI_NO_RELAY"), 64 // 8)
        self.assertEqual(_define(shim, "TRAP_ABI_T1_LOGS"), 32 // 8)
        self.assertEqual(_define(shim, "TRAP_ABI_FRINT"), 40 // 8)
        self.assertEqual(_define(shim, "TRAP_ABI_IRQS"), 128 // 8)
        self.assertEqual(_define(shim, "TRAP_ABI_IRQ_STRIDE"), 64 // 8)
        self.assertIn(
            f"uint64_t irqs[{_define(shim, 'TRAP_ABI_IRQ_CPUS')}][{_define(shim, 'TRAP_ABI_IRQ_STRIDE')}];",
            header,
        )
        el2 = (REPO / "boards/raspberry-pi-5/boot/malum_el2.c").read_text()
        self.assertIn(f"(0x43004000ULL + (0x{build.KEXT_RW_VA & 0xffffffff:08x}ULL - 0x07004000ULL))", el2)
        self.assertRegex(el2, rf"#define SHIM_ABI_MAGIC +{magic:#x}ULL")
        self.assertIn("(SHIM_ABI_PA + 64ULL)", el2)

        # Outcome numbers: the shim's CENSUS_* values are the Disp enumerators, in order.
        census = re.findall(r"^#define (CENSUS_\w+) (\d+)u", shim, re.M)
        self.assertEqual(
            [name for name, _ in census],
            [
                "CENSUS_PAGE_REWRITE",
                "CENSUS_WORD_REWRITE",
                "CENSUS_EMUL_TIER1",
                "CENSUS_EMUL_TIER3",
                "CENSUS_RETRY",
                "CENSUS_REFETCH",
                "CENSUS_DATA_ABORT",
                "CENSUS_UNHANDLED",
                "CENSUS_NO_READ",
            ],
        )
        self.assertEqual([int(value) for _, value in census], list(range(len(census))))
        disp = re.search(r"enum class Disp : uint8_t \{(.*?)\n\};", header, re.S).group(1)
        self.assertEqual(
            re.findall(r"^\s*(k\w+),", disp, re.M),
            [
                "kPageRewrite",
                "kWordRewrite",
                "kEmulTier1",
                "kEmulTier3",
                "kRetry",
                "kRefetch",
                "kDataAbort",
                "kUnhandled",
                "kNoRead",
            ],
        )

    def test_build_places_the_abi_first_in_rw(self):
        build = _build_mod()
        self.assertIn("trap_census.cpp", build.SOURCES)
        self.assertEqual(build.opt_flag_for_source("trap_census.cpp"), "-Oz")
        for brk_test_ro in (False, True):
            ld = build.generate_linker_script(Path("/tmp/kpi.ld"), brk_test_ro=brk_test_ro)
            data = ld[ld.index(".data : ALIGN(16)") :]
            self.assertLess(ld.index(f". = {build.KEXT_RW_VA:#x};"), ld.index(".data : ALIGN(16)"))
            self.assertLess(data.index("KEEP(*(.data.malum_trap_abi))"), data.index("*(.data*)"))


if __name__ == "__main__":
    unittest.main()
