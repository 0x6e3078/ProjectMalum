#!/usr/bin/env python3
"""Generate boot-time waterfall, top stalls, and 3-boot median tables for Project Malum.

Builds on scripts/boot_timeline.py to produce Round 3 Phase 1.E (Boot < 200 s)
profiles from Raspberry Pi 5 UART logs and paired bench metadata.

Usage:
  python3 scripts/boot_profile.py desk-uart-20261216-141649.log
  python3 scripts/boot_profile.py --json desk-uart-20261216-141649.log
  python3 scripts/boot_profile.py --group baseline=a.log,b.log,c.log --group stacked=d.log,e.log,f.log
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
import sys
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import boot_timeline as bt  # noqa: E402

RE_UP_SEC = re.compile(r"\bup_sec=(\d+)\b")
RE_LOAD_AVG = re.compile(r"load averages:\s*([0-9.]+)\s+([0-9.]+)\s+([0-9.]+)")


def _parse_hook_line(line: str | None) -> dict[str, Any]:
    if not line:
        return {}
    out: dict[str, Any] = {}
    m_up = RE_UP_SEC.search(line)
    if m_up:
        out["up_sec"] = int(m_up.group(1))
    m_load = RE_LOAD_AVG.search(line)
    if m_load:
        out["load_1m"] = float(m_load.group(1))
        out["load_5m"] = float(m_load.group(2))
        out["load_15m"] = float(m_load.group(3))
    return out


def build_waterfall(report: dict[str, Any]) -> list[dict[str, Any]]:
    """Compute phase-by-phase boot waterfall from a boot_timeline report."""
    fw = report["firmware"]
    kx = report["kext"]
    us = report["userspace"]
    bn = report.get("bench", {})

    fw_first = fw.get("first_s")
    tftp_s = fw.get("tftp_kernel_s")
    fw_last = fw.get("last_s")
    kext_total_ms = kx.get("timings_ms", {}).get("total")
    start_meta = _parse_hook_line(bn.get("hook_start_line"))
    end_meta = _parse_hook_line(bn.get("hook_end_line"))

    boot2_s = bn.get("boot2_s")
    hook_s = bn.get("hook_duration_s")
    up_start = start_meta.get("up_sec")
    vpks_first = us.get("vpks_first_uptime_s")

    stages: list[dict[str, Any]] = []

    if fw_first is not None:
        stages.append(
            {
                "stage": "firmware_eeprom_dhcp",
                "label": "Pi 5 EEPROM + DHCP/TFTP discovery",
                "duration_s": round(fw_first, 2),
                "source": "uart_fw_ts",
            }
        )
    if tftp_s is not None:
        stages.append(
            {
                "stage": "firmware_tftp_kernel",
                "label": "TFTP kernel image transfer",
                "duration_s": round(tftp_s, 2),
                "source": "uart_fw_ts",
            }
        )
    if fw_last is not None and fw_first is not None:
        tftp_part = tftp_s or 0.0
        fw_other = max(0.0, round(fw_last - fw_first - tftp_part, 2))
        stages.append(
            {
                "stage": "firmware_dtb_teardown",
                "label": "Firmware config/DTB/EDID + net teardown",
                "duration_s": fw_other,
                "source": "uart_fw_ts",
            }
        )

    if kext_total_ms is not None:
        kext_s = round(kext_total_ms / 1000.0, 3)
        kext_src = "kext_timings_ms"
    else:
        est_ms = 1200.0
        if kx.get("eth_autoneg_timeout"):
            est_ms += 1000.0
        if kx.get("pcie1_no_link"):
            est_ms += 200.0
        if (kx.get("sd_bench_mbps") or 0) > 0:
            est_ms += 96.0
        kext_s = round(est_ms / 1000.0, 2)
        kext_src = "estimated_from_uart"

    stages.append(
        {
            "stage": "early_xnu_and_kext",
            "label": "Relocator + EL2 + early XNU + malum-kext",
            "duration_s": kext_s,
            "source": kext_src,
        }
    )

    kernel_to_desktop_anchor = vpks_first if vpks_first is not None else up_start
    if kernel_to_desktop_anchor is not None:
        userspace_boot_s = max(0.0, round(float(kernel_to_desktop_anchor) - kext_s, 2))
        stages.append(
            {
                "stage": "apfs_launchd_loginwindow",
                "label": "IOFindBSDRoot + APFS + launchd -> loginwindow/WindowServer",
                "duration_s": userspace_boot_s,
                "source": "vpks_uptime" if vpks_first is not None else "m0_up_sec",
            }
        )

    if hook_s is not None:
        stages.append(
            {
                "stage": "desktop_settle_and_hook",
                "label": "Desktop startup + daemon contention + bench hook",
                "duration_s": round(float(hook_s), 2),
                "source": "m0_m1_delta",
                "load_1m_end": end_meta.get("load_1m"),
            }
        )
    elif boot2_s is not None and fw_last is not None and kernel_to_desktop_anchor is not None:
        rem = max(0.0, round(float(boot2_s) - fw_last - float(kernel_to_desktop_anchor), 2))
        stages.append(
            {
                "stage": "desktop_settle_and_hook",
                "label": "Post-loginwindow desktop settle -> boot2 completion",
                "duration_s": rem,
                "source": "boot2_residual",
            }
        )

    total_ref = float(boot2_s) if boot2_s else sum(s["duration_s"] for s in stages)
    for st in stages:
        st["pct_of_boot2"] = round((st["duration_s"] / total_ref) * 100.0, 1) if total_ref > 0 else 0.0
    return stages


def extract_stalls(report: dict[str, Any]) -> list[dict[str, Any]]:
    """Identify and rank measurable stalls from a single boot timeline report."""
    fw = report["firmware"]
    kx = report["kext"]
    ap = report["apfs"]
    us = report["userspace"]
    bn = report.get("bench", {})
    end_meta = _parse_hook_line(bn.get("hook_end_line"))

    stalls: list[dict[str, Any]] = []

    if bn.get("hook_duration_s") is not None:
        load_note = f" (load_1m={end_meta['load_1m']})" if "load_1m" in end_meta else ""
        stalls.append(
            {
                "name": "Userspace desktop/daemon contention & bench hook window",
                "duration_s": round(float(bn["hook_duration_s"]), 2),
                "phase": "desktop",
                "evidence": f"m0_start->m1_end={bn['hook_duration_s']}s{load_note}",
            }
        )

    if fw.get("first_s") is not None:
        stalls.append(
            {
                "name": "Pi 5 EEPROM + DHCP/TFTP discovery",
                "duration_s": round(float(fw["first_s"]), 2),
                "phase": "firmware",
                "evidence": f"first firmware timestamp={fw['first_s']}s",
            }
        )

    if fw.get("tftp_kernel_s") is not None:
        stalls.append(
            {
                "name": "TFTP 24 MiB kernel transfer",
                "duration_s": round(float(fw["tftp_kernel_s"]), 2),
                "phase": "firmware",
                "evidence": f"{fw['tftp_kernel_s']}s @ {fw.get('tftp_mbps')} MiB/s",
            }
        )

    if fw.get("last_s") is not None and fw.get("tftp_kernel_end_s") is not None:
        teardown = round(float(fw["last_s"]) - float(fw["tftp_kernel_end_s"]), 2)
        if teardown > 0:
            stalls.append(
                {
                    "name": "Firmware post-TFTP network teardown & handoff",
                    "duration_s": teardown,
                    "phase": "firmware",
                    "evidence": f"tftp_end={fw['tftp_kernel_end_s']}s -> last={fw['last_s']}s",
                }
            )

    if kx.get("eth_autoneg_timeout"):
        stalls.append(
            {
                "name": "Ethernet PHY synchronous auto-negotiation timeout spin",
                "duration_s": 1.00,
                "phase": "kext",
                "evidence": "PHY no link after auto-negotiation wait",
            }
        )

    if kx.get("pcie1_no_link"):
        nvme_ms = kx.get("timings_ms", {}).get("nvme")
        dur = round(nvme_ms / 1000.0, 3) if nvme_ms is not None else 0.20
        stalls.append(
            {
                "name": "PCIe1 empty-slot link training wait",
                "duration_s": dur,
                "phase": "kext",
                "evidence": "PCIe1 Link did not train",
            }
        )

    if (kx.get("sd_bench_mbps") or 0) > 0:
        dur = round(8.0 / float(kx["sd_bench_mbps"]), 3)
        stalls.append(
            {
                "name": "SDHCI 8 MiB boot read self-benchmark",
                "duration_s": dur,
                "phase": "kext",
                "evidence": f"bench={kx['sd_bench_mbps']}MB/s",
            }
        )

    if ap.get("unclean_reloads", 0) > 0:
        stalls.append(
            {
                "name": "APFS unclean-unmount journal replays",
                "duration_s": round(ap["unclean_reloads"] * 0.5, 2),
                "phase": "apfs",
                "evidence": f"{ap['unclean_reloads']} unclean reloads across containers",
            }
        )

    if kx.get("v3d_tfu_us") or kx.get("v3d_csd_us"):
        v3d_s = round(((kx.get("v3d_tfu_us") or 0) + (kx.get("v3d_csd_us") or 0)) / 1_000_000.0, 4)
        stalls.append(
            {
                "name": "V3D TFU + CSD boot self-tests",
                "duration_s": v3d_s,
                "phase": "kext",
                "evidence": f"tfu={kx.get('v3d_tfu_us')}us csd={kx.get('v3d_csd_us')}us",
            }
        )

    if us.get("amfi_lcv_count", 0) > 0 or us.get("vpks_fail_count", 0) > 0:
        stalls.append(
            {
                "name": "Serial UART log churn (AMFI LCV + VPKS unsupported)",
                "duration_s": round((us.get("amfi_lcv_count", 0) + us.get("vpks_fail_count", 0)) * 0.002, 2),
                "phase": "userspace",
                "evidence": f"amfi_lcv={us.get('amfi_lcv_count', 0)} vpks_fail={us.get('vpks_fail_count', 0)}",
            }
        )

    stalls.sort(key=lambda item: item["duration_s"], reverse=True)
    return stalls


def summarize_group(label: str, reports: list[dict[str, Any]]) -> dict[str, Any]:
    """Compute median boot metrics across a group of runs (e.g. 3 boots per branch)."""
    boot2_vals = [float(r["bench"]["boot2_s"]) for r in reports if r.get("bench", {}).get("boot2_s") is not None]
    hook_vals = [
        float(r["bench"]["hook_duration_s"])
        for r in reports
        if r.get("bench", {}).get("hook_duration_s") is not None
    ]
    fw_vals = [float(r["firmware"]["last_s"]) for r in reports if r["firmware"].get("last_s") is not None]
    vpks_vals = [
        float(r["userspace"]["vpks_first_uptime_s"])
        for r in reports
        if r["userspace"].get("vpks_first_uptime_s") is not None
    ]
    apfs_vals = [int(r["apfs"]["unclean_reloads"]) for r in reports]

    def _med(vals: list[float]) -> float | None:
        return round(statistics.median(vals), 2) if vals else None

    return {
        "label": label,
        "runs": len(reports),
        "logs": [r["log"] for r in reports],
        "boot2_values_s": boot2_vals,
        "boot2_median_s": _med(boot2_vals),
        "boot2_min_s": round(min(boot2_vals), 2) if boot2_vals else None,
        "boot2_max_s": round(max(boot2_vals), 2) if boot2_vals else None,
        "hook_median_s": _med(hook_vals),
        "fw_last_median_s": _med(fw_vals),
        "vpks_first_median_s": _med(vpks_vals),
        "apfs_unclean_median": _med([float(v) for v in apfs_vals]),
        "under_200s": bool(boot2_vals and statistics.median(boot2_vals) < 200.0),
    }


def format_waterfall_markdown(report: dict[str, Any], waterfall: list[dict[str, Any]], stalls: list[dict[str, Any]]) -> str:
    """Render a Markdown waterfall and stall table for a single boot log."""
    bn = report.get("bench", {})
    lines = [
        f"### Boot Waterfall: `{report['log']}`",
        "",
        f"- Image: `{bn.get('multi_image')}` | `boot2_s`: `{bn.get('boot2_s')}` | finished: `{bn.get('finished')}`",
        "",
        "| Stage | Duration (s) | % of boot2 | Source |",
        "|---|---:|---:|---|",
    ]
    for st in waterfall:
        lines.append(f"| {st['label']} | {st['duration_s']:.2f} | {st['pct_of_boot2']:.1f}% | `{st['source']}` |")
    lines.extend(["", "| Rank | Stall | Est/Measured (s) | Phase | Evidence |", "|---:|---|---:|---|---|"])
    for idx, stall in enumerate(stalls, 1):
        lines.append(
            f"| {idx} | {stall['name']} | {stall['duration_s']:.2f} | `{stall['phase']}` | {stall['evidence']} |"
        )
    return "\n".join(lines)


def format_groups_markdown(groups: list[dict[str, Any]]) -> str:
    """Render a Markdown 3-boot median comparison table across branches."""
    lines = [
        "| Branch / Stack | Runs | boot2_s values | Median boot2_s | FW last (s) | VPKS first (s) | Hook (s) | < 200 s |",
        "|---|---:|---|---:|---:|---:|---:|---|",
    ]
    for g in groups:
        vals = ", ".join(f"{v:.1f}" for v in g["boot2_values_s"]) or "N/A"
        med = f"{g['boot2_median_s']:.1f}" if g["boot2_median_s"] is not None else "N/A"
        fw = f"{g['fw_last_median_s']:.2f}" if g["fw_last_median_s"] is not None else "N/A"
        vp = f"{g['vpks_first_median_s']:.2f}" if g["vpks_first_median_s"] is not None else "N/A"
        hk = f"{g['hook_median_s']:.1f}" if g["hook_median_s"] is not None else "N/A"
        ok = "PASS" if g["under_200s"] else "NO"
        lines.append(f"| `{g['label']}` | {g['runs']} | {vals} | {med} | {fw} | {vp} | {hk} | {ok} |")
    return "\n".join(lines)


def _load_report(path: Path) -> dict[str, Any]:
    rep = bt.parse_uart_text(path.read_text(encoding="utf-8", errors="replace"), name=path.name)
    bt.attach_paired_bench_metadata(rep, path)
    return rep


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Analyze Project Malum boot waterfall and 3-boot medians.")
    parser.add_argument("logs", nargs="*", type=Path, help="UART log files to profile individually")
    parser.add_argument(
        "--group",
        action="append",
        default=[],
        help="Named boot group for median summary: LABEL=log1,log2,log3",
    )
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    args = parser.parse_args(argv)

    if not args.logs and not args.group:
        parser.error("provide at least one UART log path or --group LABEL=log1,log2,...")

    singles: list[dict[str, Any]] = []
    for path in args.logs:
        rep = _load_report(path)
        singles.append(
            {
                "report": rep,
                "waterfall": build_waterfall(rep),
                "stalls": extract_stalls(rep),
            }
        )

    groups: list[dict[str, Any]] = []
    for spec in args.group:
        if "=" not in spec:
            parser.error(f"invalid --group '{spec}': expected LABEL=path1,path2,...")
        label, paths_csv = spec.split("=", 1)
        reps = [_load_report(Path(p.strip())) for p in paths_csv.split(",") if p.strip()]
        if not reps:
            parser.error(f"group '{label}' has no log paths")
        groups.append(summarize_group(label.strip(), reps))

    if args.as_json:
        print(json.dumps({"profiles": singles, "groups": groups}, indent=2))
        return 0

    parts: list[str] = []
    for item in singles:
        parts.append(format_waterfall_markdown(item["report"], item["waterfall"], item["stalls"]))
    if groups:
        parts.append(format_groups_markdown(groups))
    print("\n\n".join(parts))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
