"""NVMe requests must stay whole on the Pi, whose PCIe doesn't see the CPU's cache (nvme_cache_driver.cpp)."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT
UNALIGNED = "        if ((mapping.va & (is_write ? 3u : 63u)) != 0u) return kIOReturnNoMemory;\n"
BEFORE = "\n            mapping.sync(md_offset, total_bytes, pre_op);\n"
AFTER = "                    mapping.sync(off, bytes, CacheOp::CleanInvalidate);\n"
AWAIT = "        bool ok = await_io(d, win_slot[k], 5000000ULL, lowqd_read_bytes);\n"
EARLY_AFTER = "        if (!is_write) mapping.sync(win_blk[k] * sb, win_cnt[k] * sb, CacheOp::CleanInvalidate);\n"

ZM_PRE = "            if (!sync_phys_range_no_barrier(pa, seg_used, seg_pre_op)) {\n"
ZM_POST_CONTIG = "                    post_ok = sync_phys_range_no_barrier(win_pa[k], bytes, post_op);\n"
ZM_POST_SG = "                            return sync_md_phys_read(drv, buffer, off, bytes);\n"
ZM_EARLY_AFTER = "        if (!is_write) sync_md_phys_read(d, buffer, win_blk[k] * sb, win_cnt[k] * sb);\n"

F4K_PRE_WRITE = "        w2::dcache_4k_aligned_unrolled(kva, w2::CacheSyncOp::Clean);\n"
F4K_POST_READ = (
    "        w2::dcache_4k_aligned_unrolled(kva, post_ivac ? w2::CacheSyncOp::Invalidate\n"
    "                                                      : w2::CacheSyncOp::CleanInvalidate);\n"
)
F4K_ISSUE_AWAIT = (
    "    bool ok = issue_io_rw_fast(d, i, is_write, prp1_dma, block, nblocks_m1, fua) &&\n"
    "              await_io(d, i, 5000000ULL, lowqd_read_bytes);\n"
)
F4K_EARLY_AFTER = (
    "    bool ok = issue_io_rw_fast(d, i, is_write, prp1_dma, block, nblocks_m1, fua);\n"
    "    if (!is_write) w2::dcache_4k_aligned_unrolled(kva, w2::CacheSyncOp::CleanInvalidate);\n"
    "    ok = ok && await_io(d, i, 5000000ULL, lowqd_read_bytes);\n"
)
F4K_RANGE_END = "    const uintptr_t end = kva + kFast4kBytes;\n"
F4K_PTOVIRT = "\n    const uintptr_t kva = kpi_ml_static_ptovirt(pa);\n"


def cut(source, start, end="\n}\n"):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


def replace_once(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def hook_dcache_range(func_text):
    """Replace only the ARM64 cache instruction in dcache_range_no_barrier with the model."""
    func_text = replace_once(func_text, "#if defined(__aarch64__)", "#if 1")
    func_text = replace_once(func_text, '__asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");', "::model_dc_cvac(p);")
    func_text = replace_once(func_text, '__asm__ volatile("dc ivac, %0" ::"r"(p) : "memory");', "::model_dc_ivac(p);")
    func_text = replace_once(
        func_text, '__asm__ volatile("dc civac, %0" ::"r"(p) : "memory");', "::model_dc_civac(p);"
    )
    return func_text


def hook_slayer(header_text):
    """Replace only the ARM64 cache instructions in dcache_4k_aligned_unrolled with the model."""
    header_text = replace_once(header_text, "#if defined(__aarch64__) && !defined(MALUM_HOST_TEST)", "#if 1")
    for op, fn in (("cvac", "model_dc_cvac"), ("ivac", "model_dc_ivac"), ("civac", "model_dc_civac")):
        asm = (
            f'            __asm__ volatile("dc {op}, %0\\n\\t"\n'
            f'                             "dc {op}, %1\\n\\t"\n'
            f'                             "dc {op}, %2\\n\\t"\n'
            f'                             "dc {op}, %3"\n'
            f"                             :\n"
            f'                             : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u)\n'
            f'                             : "memory");'
        )
        call = f"            ::{fn}(p); ::{fn}(p + 64u); ::{fn}(p + 128u); ::{fn}(p + 192u);"
        header_text = replace_once(header_text, asm, call)
    return header_text


class TestNvmeCache(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cxx = shutil.which("clang++") or shutil.which("g++")
        if not cls.cxx:
            raise unittest.SkipTest("no host C++ compiler")
        cls.kpi_dir = tempfile.TemporaryDirectory()
        subprocess.run(
            [sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", cls.kpi_dir.name],
            check=True,
            capture_output=True,
        )
        source = source_tree.nvme_driver()
        cls.path = (
            cut(source, "inline constexpr uint64_t kMaxDramPhys", "\n")
            + cut(source, "enum class CacheOp", "\n")
            + hook_dcache_range(cut(source, "inline void dcache_range_no_barrier("))
            + cut(source, "inline void dsb_ishst(")
            + cut(source, "bool sync_phys_range_no_barrier(")
            + cut(source, "[[maybe_unused]] bool sync_md_phys(")
            + cut(source, "bool sync_md_phys_read(")
            + cut(source, "struct BufferMapping {", "\n};\n")
            + cut(source, "IOReturn start_rw(")
            + cut(source, "IOReturn direct_rw(")
            + cut(source, "IOReturn bounced_rw(")
            + cut(source, "IOReturn direct_rw_fast_4k(")
            + cut(source, "IOReturn blk_doAsyncReadWrite(")
        )
        cls.slayer = hook_slayer((KEXT / "nvme_cpu_slayer.hpp").read_text())

    @classmethod
    def tearDownClass(cls):
        if hasattr(cls, "kpi_dir"):
            cls.kpi_dir.cleanup()

    def result(self, text, slayer=None, mode=None):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "nvme_request.inc").write_text(text)
            (Path(tmp) / "nvme_cpu_slayer.hpp").write_text(self.slayer if slayer is None else slayer)
            exe = Path(tmp) / "nvme_cache_driver"
            subprocess.run(
                [
                    self.cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    tmp,
                    "-I",
                    self.kpi_dir.name,
                    *KEXT.includes,
                    TESTS / "nvme_cache_driver.cpp",
                    "-o",
                    exe,
                ],
                check=True,
            )
            cmd = [exe] if mode is None else [exe, mode]
            return subprocess.run(cmd, capture_output=True, text=True, timeout=300)

    def changed(self, *changes, slayer_changes=(), mode=None):
        text = self.path
        for old, new in changes:
            self.assertEqual(text.count(old), 1, old)
            text = text.replace(old, new)
        slayer = self.slayer
        for old, new in slayer_changes:
            self.assertEqual(slayer.count(old), 1, old)
            slayer = slayer.replace(old, new)
        return self.result(text, slayer=slayer, mode=mode)

    def test_data_stays_whole(self):
        done = self.result(self.path)
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_the_model_finds_each_mistake(self):
        mistakes = {
            "a read into a buffer that shares a line with other data": [(UNALIGNED, UNALIGNED.replace("63u", "3u"))],
            "a write from an address the drive can't take": [(UNALIGNED, UNALIGNED.replace("3u : 63u", "0u : 63u"))],
            "nothing cleaned before a command": [(BEFORE, "")],
            "nothing invalidated after a read": [(AFTER, "")],
            "invalidated while the drive still writes": [(AFTER, ""), (AWAIT, EARLY_AFTER + AWAIT)],
            "only part of a command cleaned": [(BEFORE, BEFORE.replace("total_bytes", "total_bytes - 64u"))],
            "the next command's bytes cleaned": [(BEFORE, BEFORE.replace("md_offset", "md_offset + total_bytes"))],
        }
        for name, changes in mistakes.items():
            with self.subTest(name):
                done = self.changed(*changes, mode="mapped")
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn("FAIL line", done.stderr)

    def test_zeromap_model_finds_each_mistake(self):
        mistakes = {
            "no clean before a write": [
                (ZM_PRE, ZM_PRE.replace("if (!sync_phys_range_no_barrier", "if (!is_write && !sync_phys_range_no_barrier"))
            ],
            "no invalidate after a read": [
                (ZM_POST_CONTIG, "                    post_ok = true;\n"),
                (ZM_POST_SG, "                            return true;\n"),
            ],
            "invalidate before the drive is done": [
                (ZM_POST_CONTIG, "                    post_ok = true;\n"),
                (ZM_POST_SG, "                            return true;\n"),
                (AWAIT, ZM_EARLY_AFTER + AWAIT),
            ],
            "only part of the range maintained": [
                (ZM_PRE, ZM_PRE.replace("seg_used, seg_pre_op", "seg_used > 64u ? seg_used - 64u : seg_used, seg_pre_op"))
            ],
            "the wrong physical piece maintained": [
                (ZM_PRE, ZM_PRE.replace("(pa, seg_used", "(pa ^ kPrpPageSize, seg_used"))
            ],
        }
        for name, changes in mistakes.items():
            with self.subTest(name):
                done = self.changed(*changes, mode="zeromap")
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn("FAIL line", done.stderr)

    def test_fast_4k_model_finds_each_mistake(self):
        mistakes = {
            "no clean before a write": ([(F4K_PRE_WRITE, "")], ()),
            "no invalidate after a read": ([(F4K_POST_READ, "")], ()),
            "invalidate before the drive is done": ([(F4K_POST_READ, ""), (F4K_ISSUE_AWAIT, F4K_EARLY_AFTER)], ()),
            "only part of the range maintained": (
                (),
                [(F4K_RANGE_END, F4K_RANGE_END.replace("kFast4kBytes", "kFast4kBytes - 256u"))],
            ),
            "the wrong physical piece maintained": (
                [(F4K_PTOVIRT, F4K_PTOVIRT.replace("(pa)", "(pa ^ w2::kFast4kBytes)"))],
                (),
            ),
        }
        for name, (changes, slayer_changes) in mistakes.items():
            with self.subTest(name):
                done = self.changed(*changes, slayer_changes=slayer_changes, mode="fast4k")
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn("FAIL line", done.stderr)


if __name__ == "__main__":
    unittest.main()
