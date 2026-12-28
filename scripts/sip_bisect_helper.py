#!/usr/bin/env python3
"""Host-side SIP (csr_active_config) bisect planner, stager, and report generator.

Supports Round 3 Phase 1.D (SIP back on) by automating:
  1. Ordered single-bit and preset CSR bisect plans (never enabling CSR_ALLOW_KERNEL_DEBUGGER 0x8).
  2. Staging per-mask reinjected kernelcache copies via core/kernel/inject_el1_shim.py
     without modifying the baseline kernelcache in place.
  3. Evaluating pi_bench JSON run results (boot, desktop, Wi-Fi, GPU plug-in load, panics, UDF)
     to compute the minimal required CSR bitmask and render the SIP_BISECT.md table.

Usage:
  python3 scripts/sip_bisect_helper.py plan
  python3 scripts/sip_bisect_helper.py plan --json
  python3 scripts/sip_bisect_helper.py stage --kc-in build/work/vma2_arm64_e.img --out-dir /tmp/sip-bisect --dry-run
  python3 scripts/sip_bisect_helper.py summarize --results results.json
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
XLATE_DIR = REPO_ROOT / "core/kernel"
if str(XLATE_DIR) not in sys.path:
    sys.path.insert(0, str(XLATE_DIR))

import inject_el1_shim as shim  # noqa: E402

CSR_CONST_NAMES: dict[int, str] = {
    shim.CSR_ALLOW_UNTRUSTED_KEXTS: "CSR_ALLOW_UNTRUSTED_KEXTS",
    shim.CSR_ALLOW_UNRESTRICTED_FS: "CSR_ALLOW_UNRESTRICTED_FS",
    shim.CSR_ALLOW_TASK_FOR_PID: "CSR_ALLOW_TASK_FOR_PID",
    shim.CSR_ALLOW_KERNEL_DEBUGGER: "CSR_ALLOW_KERNEL_DEBUGGER",
    shim.CSR_ALLOW_APPLE_INTERNAL: "CSR_ALLOW_APPLE_INTERNAL",
    shim.CSR_ALLOW_UNRESTRICTED_DTRACE: "CSR_ALLOW_UNRESTRICTED_DTRACE",
    shim.CSR_ALLOW_UNRESTRICTED_NVRAM: "CSR_ALLOW_UNRESTRICTED_NVRAM",
    shim.CSR_ALLOW_DEVICE_CONFIGURATION: "CSR_ALLOW_DEVICE_CONFIGURATION",
    shim.CSR_ALLOW_ANY_RECOVERY_OS: "CSR_ALLOW_ANY_RECOVERY_OS",
    shim.CSR_ALLOW_UNAPPROVED_KEXTS: "CSR_ALLOW_UNAPPROVED_KEXTS",
    shim.CSR_ALLOW_EXECUTABLE_POLICY_OVERRIDE: "CSR_ALLOW_EXECUTABLE_POLICY_OVERRIDE",
    shim.CSR_ALLOW_UNAUTHENTICATED_ROOT: "CSR_ALLOW_UNAUTHENTICATED_ROOT",
    shim.CSR_ALLOW_RESEARCH_GUESTS: "CSR_ALLOW_RESEARCH_GUESTS",
}

REQUIRED_GATES = ("boot", "desktop", "wifi", "gpu_plugin", "udf")


def testable_bits() -> list[tuple[int, int, str, str]]:
    """Return ordered list of (bit_index, mask, short_name, const_name) excluding forbidden 0x8."""
    items: list[tuple[int, int, str, str]] = []
    for short_name, mask in sorted(shim.CSR_BITS.items(), key=lambda kv: kv[1]):
        if mask & shim.CSR_FORBIDDEN_MASK:
            continue
        bit_index = mask.bit_length() - 1
        items.append((bit_index, mask, short_name, CSR_CONST_NAMES[mask]))
    return items


def build_bisect_plan() -> list[dict[str, Any]]:
    """Build the ordered Round 3 Phase 1.D CSR bisect plan."""
    steps: list[dict[str, Any]] = [
        {
            "step": 1,
            "phase": "preset",
            "label": "strict_0x0000",
            "csr_mask": shim.CSR_STRICT,
            "csr_hex": f"0x{shim.CSR_STRICT:04x}",
            "cleared_bit": None,
            "purpose": "Test SIP fully ON (0x0000) to record every failing subsystem",
        },
        {
            "step": 2,
            "phase": "preset",
            "label": "minimal_0x0802",
            "csr_mask": shim.CSR_MINIMAL_CANDIDATE,
            "csr_hex": f"0x{shim.CSR_MINIMAL_CANDIDATE:04x}",
            "cleared_bit": None,
            "purpose": "Test primary minimal candidate (unrestricted_fs | unauthenticated_root)",
        },
        {
            "step": 3,
            "phase": "isolation",
            "label": "only_fs_0x0002",
            "csr_mask": shim.CSR_ALLOW_UNRESTRICTED_FS,
            "csr_hex": f"0x{shim.CSR_ALLOW_UNRESTRICTED_FS:04x}",
            "cleared_bit": "unauthenticated_root",
            "purpose": "Verify whether CSR_ALLOW_UNAUTHENTICATED_ROOT (0x0800) is required",
        },
        {
            "step": 4,
            "phase": "isolation",
            "label": "only_root_0x0800",
            "csr_mask": shim.CSR_ALLOW_UNAUTHENTICATED_ROOT,
            "csr_hex": f"0x{shim.CSR_ALLOW_UNAUTHENTICATED_ROOT:04x}",
            "cleared_bit": "unrestricted_fs",
            "purpose": "Verify whether CSR_ALLOW_UNRESTRICTED_FS (0x0002) is required",
        },
    ]
    next_step = len(steps) + 1
    for bit_idx, mask, short_name, const_name in testable_bits():
        candidate = shim.CSR_BASELINE & ~mask
        steps.append(
            {
                "step": next_step,
                "phase": "single_bit_clear",
                "label": f"clear_b{bit_idx:02d}_{short_name}",
                "csr_mask": candidate,
                "csr_hex": f"0x{candidate:04x}",
                "cleared_bit": short_name,
                "cleared_bit_index": bit_idx,
                "cleared_bit_mask": f"0x{mask:04x}",
                "cleared_const": const_name,
                "purpose": f"Clear only bit {bit_idx} ({const_name}) from baseline 0x1ff7",
            }
        )
        next_step += 1
    return steps


def evaluate_run(entry: dict[str, Any]) -> dict[str, Any]:
    """Evaluate a single pi_bench result entry against Phase 1.D SIP gates."""
    mask = shim.parse_csr_config(str(entry["csr_mask"]))
    panics = int(entry.get("panics", 0))
    failures: list[str] = []
    for gate in REQUIRED_GATES:
        if not bool(entry.get(gate, False)):
            failures.append(f"{gate}=FAIL")
    if panics > 0:
        failures.append(f"panics={panics}")
    if entry.get("failure_detail"):
        failures.append(str(entry["failure_detail"]))
    return {
        "csr_mask": mask,
        "csr_hex": f"0x{mask:04x}",
        "run_id": entry.get("run_id", "UNRECORDED"),
        "passed": len(failures) == 0,
        "panics": panics,
        "failures": failures,
        "cleared_bit": entry.get("cleared_bit"),
    }


def summarize_results(entries: list[dict[str, Any]]) -> dict[str, Any]:
    """Compute per-bit necessity table and minimal proven CSR mask from Pi bench results."""
    evaluated = [evaluate_run(e) for e in entries]
    by_cleared: dict[str, dict[str, Any]] = {}
    for ev in evaluated:
        if ev["cleared_bit"]:
            by_cleared[str(ev["cleared_bit"])] = ev

    bit_rows: list[dict[str, Any]] = []
    required_mask = 0

    for short_name, mask in sorted(shim.CSR_BITS.items(), key=lambda kv: kv[1]):
        bit_idx = mask.bit_length() - 1
        const_name = CSR_CONST_NAMES[mask]
        if mask & shim.CSR_FORBIDDEN_MASK:
            bit_rows.append(
                {
                    "bit": bit_idx,
                    "mask": f"0x{mask:04x}",
                    "const": const_name,
                    "short_name": short_name,
                    "status": "FORBIDDEN",
                    "what_breaks": "Boot hang with debug=0x14e (confirmed OFF, PR #12)",
                    "run_id": "PR#12",
                }
            )
            continue

        ev = by_cleared.get(short_name)
        if ev is None:
            # Also check if a single-bit-clear mask (0x1ff7 & ~mask) was recorded without cleared_bit
            target = shim.CSR_BASELINE & ~mask
            ev = next((x for x in evaluated if x["csr_mask"] == target), None)

        if ev is None:
            bit_rows.append(
                {
                    "bit": bit_idx,
                    "mask": f"0x{mask:04x}",
                    "const": const_name,
                    "short_name": short_name,
                    "status": "PENDING",
                    "what_breaks": "Not yet benched on Pi 5",
                    "run_id": "PENDING",
                }
            )
        elif ev["passed"]:
            bit_rows.append(
                {
                    "bit": bit_idx,
                    "mask": f"0x{mask:04x}",
                    "const": const_name,
                    "short_name": short_name,
                    "status": "CAN_CLEAR",
                    "what_breaks": "None (boot, desktop, Wi-Fi, GPU plug-in, UDF all pass)",
                    "run_id": ev["run_id"],
                }
            )
        else:
            required_mask |= mask
            bit_rows.append(
                {
                    "bit": bit_idx,
                    "mask": f"0x{mask:04x}",
                    "const": const_name,
                    "short_name": short_name,
                    "status": "REQUIRED",
                    "what_breaks": "; ".join(ev["failures"]),
                    "run_id": ev["run_id"],
                }
            )

    passing_masks = [ev for ev in evaluated if ev["passed"]]
    smallest_passing = min(passing_masks, key=lambda x: (x["csr_mask"].bit_count(), x["csr_mask"])) if passing_masks else None

    return {
        "bit_rows": bit_rows,
        "evaluated_runs": evaluated,
        "inferred_required_mask": required_mask,
        "inferred_required_hex": f"0x{required_mask:04x}",
        "inferred_required_flags": shim.format_csr_flags(required_mask),
        "smallest_passing_mask": smallest_passing["csr_hex"] if smallest_passing else None,
        "smallest_passing_run_id": smallest_passing["run_id"] if smallest_passing else None,
    }


def format_bisect_markdown(summary: dict[str, Any]) -> str:
    """Render the SIP_BISECT.md bit-by-bit table and minimal mask summary."""
    lines = [
        "| Bit | Mask | XNU Constant | Status | What Breaks When Cleared | Run ID |",
        "|---:|---|---|---|---|---|",
    ]
    for row in summary["bit_rows"]:
        lines.append(
            f"| {row['bit']} | `{row['mask']}` | `{row['const']}` | **{row['status']}** | {row['what_breaks']} | `{row['run_id']}` |"
        )
    lines.append("")
    lines.append(
        f"- Inferred required mask from single-bit failures: `{summary['inferred_required_hex']}` "
        f"(`{summary['inferred_required_flags']}`)"
    )
    if summary["smallest_passing_mask"] is not None:
        lines.append(
            f"- Smallest passing combined mask verified: `{summary['smallest_passing_mask']}` "
            f"(run `{summary['smallest_passing_run_id']}`)"
        )
    else:
        lines.append("- Smallest passing combined mask verified: *PENDING Pi bench*")
    return "\n".join(lines)


def stage_candidates(kc_in: Path, out_dir: Path, masks: list[str], dry_run: bool) -> list[dict[str, Any]]:
    """Stage per-mask reinjected kernelcache copies using inject_el1_shim.py --reinject."""
    if not dry_run:
        out_dir.mkdir(parents=True, exist_ok=True)
    staged: list[dict[str, Any]] = []
    for raw in masks:
        val = shim.parse_csr_config(raw)
        hex_str = f"0x{val:04x}"
        kc_out = out_dir / f"vma2_arm64_e.csr_{val:04x}.img"
        if kc_out.resolve() == kc_in.resolve():
            raise ValueError(f"refusing to overwrite baseline kernelcache in place: {kc_in}")
        cmd = [
            sys.executable,
            str(XLATE_DIR / "inject_el1_shim.py"),
            "--reinject",
            "--kc-in",
            str(kc_in),
            "--kc-out",
            str(kc_out),
            "--csr-config",
            hex_str,
        ]
        if not dry_run:
            subprocess.run(cmd, check=True)
        staged.append(
            {
                "csr_mask": val,
                "csr_hex": hex_str,
                "flags": shim.format_csr_flags(val),
                "kc_out": str(kc_out),
                "reinject_cmd": " ".join(cmd),
                "pack_hint": f"python3 boards/raspberry-pi-5/boot/malum_pack.py --kc {kc_out} --out {out_dir}/kernel_2712.malum_csr_{val:04x}.img",
                "bench_hint": f"scripts/pi_bench.sh {out_dir}/kernel_2712.malum_csr_{val:04x}.img --label sip_{val:04x}",
            }
        )
    return staged


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Round 3 Phase 1.D SIP bisect helper.")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_plan = sub.add_parser("plan", help="Print the ordered CSR bisect plan")
    p_plan.add_argument("--json", action="store_true", dest="as_json")

    p_stage = sub.add_parser("stage", help="Stage per-mask reinjected kernelcaches (never in-place)")
    p_stage.add_argument("--kc-in", type=Path, required=True, help="Baseline already-injected kernelcache")
    p_stage.add_argument("--out-dir", type=Path, required=True, help="Output directory for per-mask images")
    p_stage.add_argument(
        "--masks",
        default="strict,minimal,0x0002,0x0800",
        help="Comma-separated CSR masks/presets, or 'all-single-bit'",
    )
    p_stage.add_argument("--dry-run", action="store_true", help="Print commands without executing reinject")
    p_stage.add_argument("--json", action="store_true", dest="as_json")

    p_sum = sub.add_parser("summarize", help="Summarize pi_bench JSON results into SIP_BISECT.md table")
    p_sum.add_argument("--results", type=Path, required=True, help="JSON list of per-mask pi_bench results")
    p_sum.add_argument("--json", action="store_true", dest="as_json")

    args = parser.parse_args(argv)

    if args.cmd == "plan":
        plan = build_bisect_plan()
        if args.as_json:
            print(json.dumps(plan, indent=2))
        else:
            print("| Step | Phase | Label | CSR Mask | Purpose |")
            print("|---:|---|---|---|---|")
            for st in plan:
                print(f"| {st['step']} | `{st['phase']}` | `{st['label']}` | `{st['csr_hex']}` | {st['purpose']} |")
        return 0

    if args.cmd == "stage":
        if args.masks == "all-single-bit":
            mask_list = [f"0x{shim.CSR_BASELINE & ~m:04x}" for _, m, _, _ in testable_bits()]
        else:
            mask_list = [m.strip() for m in args.masks.split(",") if m.strip()]
        staged = stage_candidates(args.kc_in, args.out_dir, mask_list, dry_run=args.dry_run)
        if args.as_json:
            print(json.dumps(staged, indent=2))
        else:
            for item in staged:
                print(f"[{item['csr_hex']}] {item['flags']}")
                print(f"  reinject: {item['reinject_cmd']}")
                print(f"  pack:     {item['pack_hint']}")
                print(f"  bench:    {item['bench_hint']}")
        return 0

    if args.cmd == "summarize":
        entries = json.loads(args.results.read_text(encoding="utf-8"))
        summary = summarize_results(entries)
        if args.as_json:
            print(json.dumps(summary, indent=2))
        else:
            print(format_bisect_markdown(summary))
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
