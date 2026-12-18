#!/usr/bin/env python3
"""Parse Project Malum Raspberry Pi 5 UART boot logs into a per-stage timeline.

Extracts firmware/TFTP timings, relocator/EL2/XNU milestones, malum-kext stage
timings and waits (SD benchmark, PCIe1/NVMe, V3D self-tests, Ethernet PHY
auto-negotiation), APFS mount / unclean-unmount counts, and userspace milestones
(launchd, libignition, loginwindow, WindowServer/IOMFB, AppleVPKeyStore).

Usage:
  python3 scripts/boot_timeline.py desk-uart-20261215-160508.log
  python3 scripts/boot_timeline.py --json desk-uart-20261215-160508.log
  python3 scripts/boot_timeline.py before.log after.log
"""

from __future__ import annotations

import argparse
import json
import re
from pathlib import Path
from typing import Any

RE_FW_LINE = re.compile(r"^\s*(\d+\.\d+)\s+(.*)$")
RE_TFTP_COMPLETE = re.compile(r"TFTP:\s*complete\s+(\d+)")
RE_PMAP_US = re.compile(r"pmap_startup\(\)\s+init/release time:\s*(\d+)\s+microsec")
RE_SD_ONLINE = re.compile(r"\[RAVYN-SDHCI\]\s+ONLINE!.*mode=(\S+).*clk=(\d+)MHz.*bench=(\d+)MB/s")
RE_V3D_TFU = re.compile(r"\[RAVYN-V3D\]\s+TFU.*1f=(\d+)us\s+8f=(\d+)us")
RE_V3D_CSD = re.compile(r"\[RAVYN-V3D\]\s+CSD.*1d=(\d+)us\s+8d=(\d+)us")
RE_BOOT_TIMINGS = re.compile(r"\[RAVYN-PI5\]\s+Boot timings \(ms\):\s*(.+)$")
RE_KV_INT = re.compile(r"([a-z_]+)=(\d+)")
RE_STAGE_HEADER = re.compile(r"\[RAVYN-PI5\]\s+Stage\s+([0-9a-z]+):\s*(.+)$")
RE_VPKS_NOW = re.compile(r'"AppleVPKeyStore":.*\bnow:\s*(\d+)')
RE_IOMFB_WINDOW = re.compile(r"\[MALUM-IOMFB\]\s+(\d+)\s+swaps in\s+(\d+)\s+ms")
RE_MOUNT_COMPLETE = re.compile(r"mount-complete volume\s+(.+?),\s+requested by:")
RE_UPTIME_STAMP = re.compile(r"^(\d{2}):(\d{2}):(\d{2})\s+(start|end);")


def _hms_to_sec(h: int, m: int, s: int) -> int:
    return h * 3600 + m * 60 + s


def parse_uart_text(text: str, name: str = "<memory>") -> dict[str, Any]:
    """Parse raw UART log text into a structured per-stage timeline dictionary."""
    lines = text.splitlines()

    fw_first_s: float | None = None
    fw_last_s: float | None = None
    tftp_kernel_start_s: float | None = None
    tftp_kernel_end_s: float | None = None
    tftp_kernel_bytes: int | None = None
    fw_stop_net_s: float | None = None
    in_kernel_tftp = False

    pmap_us: int | None = None
    stages_seen: list[str] = []
    kext_timings_ms: dict[str, int] = {}

    sd_mode: str | None = None
    sd_clk_mhz: int | None = None
    sd_bench_mbps: int | None = None
    pcie1_no_link = False
    v3d_tfu_us: int | None = None
    v3d_csd_us: int | None = None
    eth_autoneg_timeout = False
    eth_link_up_line: int | None = None
    kext_done_line: int | None = None

    apfs_unclean_reloads = 0
    apfs_volumes_mounted: list[str] = []
    launchd_line: int | None = None
    loginwindow_line: int | None = None
    first_swap_line: int | None = None
    iomfb_windows_ms: list[int] = []
    vpks_uptime_s: list[float] = []
    amfi_lcv_count = 0
    vpks_fail_count = 0
    purge_lines = 0

    for lineno, line in enumerate(lines, 1):
        # Firmware / TFTP phase (only before Stage-1 Relocator)
        if kext_done_line is None and "[PI5-SILICON-M27]" not in line:
            m_fw = RE_FW_LINE.match(line)
            if m_fw and lineno < 250:
                t_s = float(m_fw.group(1))
                msg = m_fw.group(2)
                if fw_first_s is None:
                    fw_first_s = t_s
                fw_last_s = t_s
                if "TFTP_GET:" in msg and "kernel_" in msg:
                    tftp_kernel_start_s = t_s
                    in_kernel_tftp = True
                elif in_kernel_tftp:
                    m_tc = RE_TFTP_COMPLETE.search(msg)
                    if m_tc:
                        tftp_kernel_end_s = t_s
                        tftp_kernel_bytes = int(m_tc.group(1))
                        in_kernel_tftp = False
                if "Stopping network" in msg:
                    fw_stop_net_s = t_s

        if pmap_us is None:
            m_pmap = RE_PMAP_US.search(line)
            if m_pmap:
                pmap_us = int(m_pmap.group(1))

        m_st = RE_STAGE_HEADER.search(line)
        if m_st:
            stages_seen.append(m_st.group(1))

        m_bt = RE_BOOT_TIMINGS.search(line)
        if m_bt:
            for k, v in RE_KV_INT.findall(m_bt.group(1)):
                kext_timings_ms[k] = int(v)

        m_sd = RE_SD_ONLINE.search(line)
        if m_sd:
            sd_mode = m_sd.group(1)
            sd_clk_mhz = int(m_sd.group(2))
            sd_bench_mbps = int(m_sd.group(3))

        if "[PI5-PCIE] Link did not train" in line:
            pcie1_no_link = True

        m_tfu = RE_V3D_TFU.search(line)
        if m_tfu:
            v3d_tfu_us = int(m_tfu.group(1)) + int(m_tfu.group(2))

        m_csd = RE_V3D_CSD.search(line)
        if m_csd:
            v3d_csd_us = int(m_csd.group(1)) + int(m_csd.group(2))

        if "[RAVYN-ETH] PHY no link after auto-negotiation wait" in line:
            eth_autoneg_timeout = True
        if eth_link_up_line is None and "[RAVYN-ETH] Link UP:" in line:
            eth_link_up_line = lineno
        if kext_done_line is None and "BCM2712 hardware bring-up complete" in line:
            kext_done_line = lineno

        if "reloading after unclean unmount" in line:
            apfs_unclean_reloads += 1

        m_mc = RE_MOUNT_COMPLETE.search(line)
        if m_mc:
            apfs_volumes_mounted.append(m_mc.group(1))

        if launchd_line is None and "load_init_program: attempting to load /sbin/launchd" in line:
            launchd_line = lineno
        if loginwindow_line is None and "loginwindow (" in line:
            loginwindow_line = lineno
        if first_swap_line is None and "[MALUM-IOMFB] swap #0" in line:
            first_swap_line = lineno

        m_win = RE_IOMFB_WINDOW.search(line)
        if m_win:
            iomfb_windows_ms.append(int(m_win.group(2)))

        m_now = RE_VPKS_NOW.search(line)
        if m_now:
            val = int(m_now.group(1))
            # Monotonic AppleVPKeyStore timestamps are in microseconds (~7e7 = 70s),
            # distinct from Unix epoch (~1.79e9) or boot-start 1..10 values.
            if 1_000_000 <= val < 1_000_000_000:
                vpks_uptime_s.append(round(val / 1_000_000.0, 2))

        if "Launch Constraint Violation" in line:
            amfi_lcv_count += 1
        if '"AppleVPKeyStore":' in line and "operation failed" in line:
            vpks_fail_count += 1
        if "purge_files_with_ino:" in line:
            purge_lines += 1

    tftp_kernel_s: float | None = None
    tftp_mbps: float | None = None
    if tftp_kernel_start_s is not None and tftp_kernel_end_s is not None:
        tftp_kernel_s = round(tftp_kernel_end_s - tftp_kernel_start_s, 2)
        if tftp_kernel_s > 0 and tftp_kernel_bytes:
            tftp_mbps = round((tftp_kernel_bytes / (1024 * 1024)) / tftp_kernel_s, 2)

    return {
        "log": name,
        "lines": len(lines),
        "firmware": {
            "first_s": fw_first_s,
            "tftp_kernel_start_s": tftp_kernel_start_s,
            "tftp_kernel_end_s": tftp_kernel_end_s,
            "tftp_kernel_s": tftp_kernel_s,
            "tftp_kernel_bytes": tftp_kernel_bytes,
            "tftp_mbps": tftp_mbps,
            "stop_net_s": fw_stop_net_s,
            "last_s": fw_last_s,
        },
        "kernel": {
            "pmap_startup_us": pmap_us,
        },
        "kext": {
            "stages_seen": stages_seen,
            "timings_ms": kext_timings_ms,
            "sd_mode": sd_mode,
            "sd_clk_mhz": sd_clk_mhz,
            "sd_bench_mbps": sd_bench_mbps,
            "pcie1_no_link": pcie1_no_link,
            "v3d_tfu_us": v3d_tfu_us,
            "v3d_csd_us": v3d_csd_us,
            "eth_autoneg_timeout": eth_autoneg_timeout,
            "eth_link_up_line": eth_link_up_line,
            "kext_done_line": kext_done_line,
        },
        "apfs": {
            "unclean_reloads": apfs_unclean_reloads,
            "volumes_mounted": apfs_volumes_mounted,
        },
        "userspace": {
            "launchd_line": launchd_line,
            "loginwindow_line": loginwindow_line,
            "first_swap_line": first_swap_line,
            "vpks_first_uptime_s": vpks_uptime_s[0] if vpks_uptime_s else None,
            "vpks_last_uptime_s": vpks_uptime_s[-1] if vpks_uptime_s else None,
            "iomfb_window_count": len(iomfb_windows_ms),
            "iomfb_active_s": round(sum(iomfb_windows_ms) / 1000.0, 1),
            "amfi_lcv_count": amfi_lcv_count,
            "vpks_fail_count": vpks_fail_count,
            "purge_lines": purge_lines,
        },
        "bench": {},
    }


def attach_paired_bench_metadata(report: dict[str, Any], uart_path: Path) -> None:
    """Attach optional desk-result-<stamp>.json and m0_start/m1_end metadata if present."""
    m = re.match(r"^desk-uart-(.+)\.log$", uart_path.name)
    if not m:
        return
    stamp = m.group(1)
    parent = uart_path.parent
    bench: dict[str, Any] = {}

    res_path = parent / f"desk-result-{stamp}.json"
    if res_path.is_file():
        data = json.loads(res_path.read_text(encoding="utf-8"))
        bench["boot2_s"] = data.get("boot2_s")
        bench["finished"] = data.get("finished")
        bench["multi_image"] = data.get("multi_image")

    times: dict[str, int] = {}
    for label, suffix in (("start", "m0_start.txt"), ("end", "m1_end.txt")):
        p = parent / f"desk-{stamp}-{suffix}"
        if p.is_file():
            first_line = p.read_text(encoding="utf-8", errors="replace").strip().splitlines()[0]
            mt = RE_UPTIME_STAMP.match(first_line)
            if mt:
                times[label] = _hms_to_sec(int(mt.group(1)), int(mt.group(2)), int(mt.group(3)))
                bench[f"hook_{label}_line"] = first_line
    if "start" in times and "end" in times:
        delta = times["end"] - times["start"]
        if delta < 0:
            delta += 86400
        bench["hook_duration_s"] = delta

    if bench:
        report["bench"] = bench


def format_report(report: dict[str, Any]) -> str:
    """Render a human-readable per-stage timeline summary."""
    fw = report["firmware"]
    kx = report["kext"]
    ap = report["apfs"]
    us = report["userspace"]
    bn = report.get("bench", {})

    out = [f"=== Boot Timeline: {report['log']} ({report['lines']} lines) ==="]
    if bn:
        out.append(
            f"  Bench:      image={bn.get('multi_image')} boot2_s={bn.get('boot2_s')} "
            f"hook_s={bn.get('hook_duration_s')} finished={bn.get('finished')}"
        )
    out.append(
        f"  Firmware:   first={fw['first_s']}s tftp_kernel={fw['tftp_kernel_s']}s "
        f"({fw['tftp_mbps']} MiB/s) stop_net={fw['stop_net_s']}s last={fw['last_s']}s"
    )
    out.append(f"  Early XNU:  pmap_startup={report['kernel']['pmap_startup_us']} us")
    if kx["timings_ms"]:
        parts = " ".join(f"{k}={v}ms" for k, v in kx["timings_ms"].items())
        out.append(f"  Kext (ms):  {parts}")
    out.append(
        f"  Kext hw:    stages={len(kx['stages_seen'])} sd={kx['sd_mode']}@{kx['sd_clk_mhz']}MHz "
        f"bench={kx['sd_bench_mbps']}MB/s pcie1_no_link={kx['pcie1_no_link']} "
        f"eth_autoneg_timeout={kx['eth_autoneg_timeout']}"
    )
    out.append(
        f"  APFS:       unclean_reloads={ap['unclean_reloads']} "
        f"mounted={len(ap['volumes_mounted'])} ({', '.join(ap['volumes_mounted'][:6])})"
    )
    out.append(
        f"  Userspace:  vpks_uptime={us['vpks_first_uptime_s']}s..{us['vpks_last_uptime_s']}s "
        f"iomfb_windows={us['iomfb_window_count']} ({us['iomfb_active_s']}s) "
        f"amfi_lcv={us['amfi_lcv_count']} vpks_fail={us['vpks_fail_count']}"
    )
    return "\n".join(out)


def format_comparison(before: dict[str, Any], after: dict[str, Any]) -> str:
    """Render a concise before-vs-after delta table."""
    lines = ["=== Comparison (after - before) ==="]

    def _add_delta(label: str, a: float | int | None, b: float | int | None, unit: str) -> None:
        if a is not None and b is not None:
            diff = round(b - a, 2)
            sign = "+" if diff > 0 else ""
            lines.append(f"  {label:<24s} {a}{unit} -> {b}{unit} ({sign}{diff}{unit})")

    _add_delta("firmware.last", before["firmware"]["last_s"], after["firmware"]["last_s"], "s")
    _add_delta(
        "kext.total",
        before["kext"]["timings_ms"].get("total"),
        after["kext"]["timings_ms"].get("total"),
        "ms",
    )
    _add_delta(
        "kext.eth",
        before["kext"]["timings_ms"].get("eth"),
        after["kext"]["timings_ms"].get("eth"),
        "ms",
    )
    _add_delta(
        "kext.sd",
        before["kext"]["timings_ms"].get("sd"),
        after["kext"]["timings_ms"].get("sd"),
        "ms",
    )
    _add_delta("apfs.unclean_reloads", before["apfs"]["unclean_reloads"], after["apfs"]["unclean_reloads"], "")
    _add_delta(
        "userspace.vpks_first",
        before["userspace"]["vpks_first_uptime_s"],
        after["userspace"]["vpks_first_uptime_s"],
        "s",
    )
    _add_delta(
        "bench.boot2_s",
        before.get("bench", {}).get("boot2_s"),
        after.get("bench", {}).get("boot2_s"),
        "s",
    )
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Parse Project Malum UART boot logs into a timeline.")
    parser.add_argument("logs", nargs="+", type=Path, help="One or more desk-uart-*.log files")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    args = parser.parse_args(argv)

    reports: list[dict[str, Any]] = []
    for path in args.logs:
        text = path.read_text(encoding="utf-8", errors="replace")
        rep = parse_uart_text(text, name=path.name)
        attach_paired_bench_metadata(rep, path)
        reports.append(rep)

    if args.as_json:
        payload: Any = reports[0] if len(reports) == 1 else reports
        print(json.dumps(payload, indent=2))
    else:
        for idx, rep in enumerate(reports):
            if idx:
                print()
            print(format_report(rep))
        if len(reports) == 2:
            print()
            print(format_comparison(reports[0], reports[1]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
