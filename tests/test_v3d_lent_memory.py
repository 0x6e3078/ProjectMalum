"""A GPU buffer's pages: one more behind its end that can be read, and memory freed only after the GPU has
forgotten its address."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
KEXT = source_tree.KEXT


def cut(source, start, end="\n}\n"):
    """The text of a definition: from start, skipping declarations, up to and including the next end."""
    at = re.search(re.escape(start) + r"[^;{]*\{", source).start()
    return source[at:source.index(end, at) + len(end)]


class TestLentMemory(unittest.TestCase):
    def test_order(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "v3d71_hw.cpp").read_text()
        entry = cut(source, "enum class BoFailure", "\n};\n") + cut(source, "struct BoEntry", "\n};\n")
        code = "".join(cut(source, f) for f in [
            "void register_bo_slot_locked(",
            "BoEntry *find_bo_locked(",
            "int alloc_bo_slot_locked(",
            "void publish_page_edits(",
            "BoEntry *bo_failed_locked(",
            "template <class Runs> BoEntry *install_buffer_locked(",
            "void release_backing(",
            "bool any_lent(",
            "void return_lent(",
            "bool destroy_bo_locked(",
            "void reclaim_lent(",
        ])
        code += re.search(r"constexpr uint64_t kMaxLentBytes = .*\n", source)[0]
        code += re.search(r"^void settle_lent\(\) noexcept \{.*?\n\}\n", source, re.S | re.M)[0]
        code = re.sub(r"__asm__ volatile\([^;]*\);", "", code)
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "v3d_entry.inc").write_text(entry)
            (Path(tmp) / "v3d_lent.inc").write_text(code)
            exe = Path(tmp) / "v3d_lent_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-missing-field-initializers",
                 "-I", tmp, *KEXT.includes, TESTS / "v3d_lent_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_worker(self):
        worker = cut((KEXT / "v3d71_hw.cpp").read_text(), "void worker_thread(void *) noexcept", "\n}\n")
        wait = worker[worker.index("while (q.count == 0u) {"):worker.index("kpi_IOLockSleep(q.lock, &q.count")]
        self.assertIn("reclaim_lent();", wait, "an idle worker must flush and free before it sleeps")
        self.assertRegex(worker, r"return_lent\(\);\s+settle_lent\(\);[^\n]*\n\s*\}\n\}\n$")


if __name__ == "__main__":
    unittest.main()
