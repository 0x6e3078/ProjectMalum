#!/usr/bin/env python3
"""Host-side portability, syntax, hygiene, and negative/mutation gate tests."""
from __future__ import annotations

import py_compile
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

ACTIVE_PY_DIRS = (
    "core",
    "drivers",
    "boards",
    "malum-xlate",
    "malum-metal",
    "malum-air2v3d",
    "malum-bmc",
    "scripts",
    "tests",
)


class TestRepoPortability(unittest.TestCase):
    def test_active_python_files_compile(self) -> None:
        checked = 0
        for dname in ACTIVE_PY_DIRS:
            root = REPO_ROOT / dname
            if not root.is_dir():
                continue
            for pyfile in sorted(root.rglob("*.py")):
                py_compile.compile(str(pyfile), doraise=True)
                checked += 1
        self.assertGreater(checked, 10)

    def test_audit_repo_passes(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "audit_repo.py")],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_air2v3d_tests_do_not_use_ndebug_assert(self) -> None:
        test_cpp = (REPO_ROOT / "malum-air2v3d" / "tests" / "test_air2v3d.cpp").read_text()
        self.assertIn("MALUM_CHECK", test_cpp)
        self.assertIsNone(re.search(r"\bassert\s*\(", test_cpp))

    def test_audit_repo_rejects_defective_mutations(self) -> None:
        """Mutation test proving audit_repo.py actively catches injected defects."""
        audit = str(REPO_ROOT / "scripts" / "audit_repo.py")
        cases: list[tuple[str, str, bytes, str]] = [
            ("private_home_path", "malum-xlate/bad.py", b'p = "/home/alice/secret/kc.img"\n', "Linux home"),
            ("secret_token", "docs/leaked.txt", b"token = ghp_" + b"A" * 36 + b"\n", "GitHub personal access token"),
            ("macho_binary", "malum-metal/fake.bin", b"\xcf\xfa\xed\xfe\x00\x00\x00\x00", "Mach-O binary"),
            ("ndebug_assert", "malum-air2v3d/tests/bad.cpp", b"int main() { assert(1 == 1); }\n", "bare assert()"),
            ("misplaced_shebang", "core/kext/bad.py", b"import os\n#!/usr/bin/env python3\n", "misplaced shebang"),
        ]
        for name, rel_path, payload, expected_msg in cases:
            with self.subTest(defect=name), tempfile.TemporaryDirectory() as td:
                target = Path(td) / rel_path
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(payload)
                proc = subprocess.run(
                    [sys.executable, audit, "--scan-root", td],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                self.assertNotEqual(proc.returncode, 0, f"audit_repo failed to reject {name}")
                self.assertIn(expected_msg, proc.stderr, f"unexpected diagnostic for {name}")


if __name__ == "__main__":
    unittest.main()
