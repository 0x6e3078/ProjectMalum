"""Unit tests for scripts/sip_bisect_helper.py."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent.parent / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import sip_bisect_helper as sbh  # noqa: E402


class SipBisectHelperTests(unittest.TestCase):
    def test_plan_covers_all_12_testable_bits_and_never_sets_debugger(self) -> None:
        plan = sbh.build_bisect_plan()
        self.assertEqual(len(sbh.testable_bits()), 12)
        self.assertEqual(len(plan), 4 + 12)
        for step in plan:
            self.assertEqual(step["csr_mask"] & 0x0008, 0, f"forbidden debugger bit set in {step}")
        self.assertEqual(plan[0]["csr_hex"], "0x0000")
        self.assertEqual(plan[1]["csr_hex"], "0x0802")

    def test_summarize_results_infers_minimal_mask_and_renders_table(self) -> None:
        entries = [
            {
                "csr_mask": "0x0000",
                "run_id": "run_0000",
                "boot": False,
                "desktop": False,
                "wifi": False,
                "gpu_plugin": False,
                "udf": False,
                "panics": 0,
                "failure_detail": "APFS root auth refused unsealed root",
            },
            {
                "csr_mask": "0x1ff5",  # cleared unrestricted_fs (0x0002)
                "cleared_bit": "unrestricted_fs",
                "run_id": "run_1ff5",
                "boot": True,
                "desktop": True,
                "wifi": True,
                "gpu_plugin": False,
                "udf": True,
                "panics": 0,
                "failure_detail": "RavynV3DMetal rejected by _rootless_check_trusted_class",
            },
            {
                "csr_mask": "0x17f7",  # cleared unauthenticated_root (0x0800)
                "cleared_bit": "unauthenticated_root",
                "run_id": "run_17f7",
                "boot": False,
                "desktop": False,
                "wifi": False,
                "gpu_plugin": False,
                "udf": False,
                "panics": 0,
                "failure_detail": "root mount failed",
            },
            {
                "csr_mask": "0x1ff6",  # cleared untrusted_kexts (0x0001)
                "cleared_bit": "untrusted_kexts",
                "run_id": "run_1ff6",
                "boot": True,
                "desktop": True,
                "wifi": True,
                "gpu_plugin": True,
                "udf": True,
                "panics": 0,
            },
            {
                "csr_mask": "0x0802",
                "run_id": "run_0802",
                "boot": True,
                "desktop": True,
                "wifi": True,
                "gpu_plugin": True,
                "udf": True,
                "panics": 0,
            },
        ]
        summary = sbh.summarize_results(entries)
        self.assertEqual(summary["inferred_required_hex"], "0x0802")
        self.assertEqual(summary["smallest_passing_mask"], "0x0802")
        self.assertEqual(summary["smallest_passing_run_id"], "run_0802")

        by_name = {r["short_name"]: r for r in summary["bit_rows"]}
        self.assertEqual(by_name["kernel_debugger"]["status"], "FORBIDDEN")
        self.assertEqual(by_name["unrestricted_fs"]["status"], "REQUIRED")
        self.assertEqual(by_name["unauthenticated_root"]["status"], "REQUIRED")
        self.assertEqual(by_name["untrusted_kexts"]["status"], "CAN_CLEAR")
        self.assertEqual(by_name["task_for_pid"]["status"], "PENDING")

        md = sbh.format_bisect_markdown(summary)
        self.assertIn("`0x0802`", md)
        self.assertIn("RavynV3DMetal rejected", md)

    def test_stage_dry_run_rejects_in_place_and_debugger_bit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            kc_in = d / "vma2_arm64_e.csr_0000.img"
            kc_in.write_bytes(b"dummy")
            with self.assertRaises(ValueError):
                sbh.stage_candidates(kc_in, d, ["0x0000"], dry_run=True)
            with self.assertRaises(ValueError):
                sbh.stage_candidates(d / "base.img", d / "out", ["0x0008"], dry_run=True)

            staged = sbh.stage_candidates(d / "base.img", d / "out", ["strict", "minimal"], dry_run=True)
            self.assertEqual([s["csr_hex"] for s in staged], ["0x0000", "0x0802"])

    def test_cli_plan_and_summarize(self) -> None:
        self.assertEqual(sbh.main(["plan", "--json"]), 0)
        with tempfile.TemporaryDirectory() as td:
            res_path = Path(td) / "res.json"
            res_path.write_text(
                json.dumps(
                    [
                        {
                            "csr_mask": "0x0802",
                            "run_id": "r1",
                            "boot": True,
                            "desktop": True,
                            "wifi": True,
                            "gpu_plugin": True,
                            "udf": True,
                            "panics": 0,
                        }
                    ]
                ),
                encoding="utf-8",
            )
            self.assertEqual(sbh.main(["summarize", "--results", str(res_path)]), 0)


if __name__ == "__main__":
    unittest.main()
