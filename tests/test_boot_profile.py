"""Unit tests for scripts/boot_profile.py."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent.parent / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import boot_profile as bp  # noqa: E402
import boot_timeline as bt  # noqa: E402

SAMPLE_UART = """\
 16.35 MESS:00:00:16.353105:0: board: boardrev d04170 otp d04170
 17.32 TFTP_GET: 02:00:00:00:00:01 192.168.1.50 0a1b2c3d/kernel_2712.malum_test.img
 24.59 TFTP: complete 24186959
 27.05 Stopping network
 27.19 MESS:00:00:27.190000:0: Starting OS
pmap_startup() init/release time: 20511 microsec
[RAVYN-PI5] Stage 1: VideoCore Property Mailbox...
[RAVYN-PI5] Stage 2: BCM2712 SDHCI microSD...
[RAVYN-SDHCI] ONLINE! mode=UHS-SDR104 clk=200MHz dma=ADMA2-64 cmd23=1 bench=83MB/s
[RAVYN-PI5] Stage 2b: BCM2712 PCIe1 NVMe 1.4+...
[PI5-PCIE] Link did not train in 100 ms (status=0x0001e08f)
[RAVYN-V3D] TFU 1024x768 BGRA8 HW BLIT PASS! err=0 1f=2153us 8f=17203us (~2925 MB/s)
[RAVYN-V3D] CSD QPU FP32 self-test FAIL: 1d=910us 8d=7272us
[RAVYN-ETH] PHY no link after auto-negotiation wait; continuing
[RAVYN-PI5] Boot timings (ms): total=1420 mbox=40 rtc=10 sd=180 nvme=105 v3d=35 disp=120 eth=165 fan=5 usb=90 wifi=210 pwr=5
[RAVYN-PI5] BCM2712 hardware bring-up complete -> entering IOFindBSDRoot
nx_mount:1508: disk0s3 reloading after unclean unmount, checkpoint xid 100, superblock xid 99
nx_mount:1508: disk3 reloading after unclean unmount, checkpoint xid 100, superblock xid 99
load_init_program: attempting to load /sbin/launchd
"AppleVPKeyStore":pid:179,:1: now: 73870000
"AppleVPKeyStore":pid:179,:14003: operation failed (sel: 17 ret: e00002f0, -1)
AMFI: Launch Constraint Violation (not enforcing)
"""


class BootProfileTests(unittest.TestCase):
    def test_waterfall_and_stalls_single_report(self) -> None:
        rep = bt.parse_uart_text(SAMPLE_UART, name="desk-uart-test.log")
        rep["bench"] = {
            "multi_image": "kernel_2712.malum_test.img",
            "boot2_s": 245.4,
            "finished": True,
            "hook_duration_s": 146,
            "hook_start_line": "16:01:09 start; up_sec=69; load averages: 26.39 6.13 2.21",
            "hook_end_line": "16:03:35 end; up_sec=215; load averages: 476.97 181.24 72.29",
        }
        wf = bp.build_waterfall(rep)
        stage_names = [s["stage"] for s in wf]
        self.assertIn("firmware_eeprom_dhcp", stage_names)
        self.assertIn("firmware_tftp_kernel", stage_names)
        self.assertIn("early_xnu_and_kext", stage_names)
        self.assertIn("apfs_launchd_loginwindow", stage_names)
        self.assertIn("desktop_settle_and_hook", stage_names)

        kext_stage = next(s for s in wf if s["stage"] == "early_xnu_and_kext")
        self.assertAlmostEqual(kext_stage["duration_s"], 1.42, places=2)
        self.assertEqual(kext_stage["source"], "kext_timings_ms")

        stalls = bp.extract_stalls(rep)
        self.assertGreaterEqual(len(stalls), 6)
        self.assertEqual(stalls[0]["phase"], "desktop")
        self.assertAlmostEqual(stalls[0]["duration_s"], 146.0)
        durations = [s["duration_s"] for s in stalls]
        self.assertEqual(durations, sorted(durations, reverse=True))

    def test_group_median_and_under_200s_flag(self) -> None:
        r1 = bt.parse_uart_text(SAMPLE_UART, name="r1.log")
        r1["bench"] = {"boot2_s": 198.0, "hook_duration_s": 96}
        r2 = bt.parse_uart_text(SAMPLE_UART, name="r2.log")
        r2["bench"] = {"boot2_s": 192.5, "hook_duration_s": 91}
        r3 = bt.parse_uart_text(SAMPLE_UART, name="r3.log")
        r3["bench"] = {"boot2_s": 205.0, "hook_duration_s": 104}

        summary = bp.summarize_group("perf/boot-200s", [r1, r2, r3])
        self.assertEqual(summary["runs"], 3)
        self.assertEqual(summary["boot2_median_s"], 198.0)
        self.assertEqual(summary["boot2_min_s"], 192.5)
        self.assertEqual(summary["boot2_max_s"], 205.0)
        self.assertTrue(summary["under_200s"])

        md = bp.format_groups_markdown([summary])
        self.assertIn("`perf/boot-200s`", md)
        self.assertIn("PASS", md)

    def test_cli_group_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            for idx, boot2 in enumerate((250.0, 240.0, 245.0), 1):
                stamp = f"20261216-14000{idx}"
                (d / f"desk-uart-{stamp}.log").write_text(SAMPLE_UART, encoding="utf-8")
                (d / f"desk-result-{stamp}.json").write_text(
                    json.dumps({"boot2_s": boot2, "finished": True, "multi_image": "test.img"}),
                    encoding="utf-8",
                )
            p1 = d / "desk-uart-20261216-140001.log"
            p2 = d / "desk-uart-20261216-140002.log"
            p3 = d / "desk-uart-20261216-140003.log"
            rc = bp.main(["--group", f"test={p1},{p2},{p3}", "--json"])
            self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
