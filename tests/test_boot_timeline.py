"""Unit tests for scripts/boot_timeline.py UART boot timeline parser."""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
SCRIPT_PATH = REPO_ROOT / "scripts" / "boot_timeline.py"


def _load_mod():
    spec = importlib.util.spec_from_file_location("boot_timeline", SCRIPT_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


SAMPLE_BEFORE_LOG = """ 16.63 MESS:00:00:16.637680:0: board: boardrev d04170 otp d04170
 17.60 TFTP_GET: 02:00:00:00:00:01 192.168.1.50 0a1b2c3d/kernel_2712.malum_main6_multi.img
 24.71 TFTP: complete 24213963
 27.18 Stopping network
 27.32 RP1_NET rx dropped : 0
[PI5-SILICON-M27] Stage-1 Relocator Online on BCM2712!
pmap_startup() init/release time: 20481 microsec
[RAVYN-PI5] Stage 1: VideoCore Property Mailbox...
[RAVYN-PI5] Stage 1b: DA9091 PMIC Hardware RTC (IORTC)...
[RAVYN-PI5] Stage 2: BCM2712 SDHCI microSD...
[RAVYN-SDHCI] ONLINE! mode=UHS-SDR104 clk=200MHz dma=ADMA2-64 cmd23=1 bench=83MB/s RCA=0x59b4
[RAVYN-PI5] Stage 2b: BCM2712 PCIe1 NVMe 1.4+...
nx_mount:1508: disk0s5 reloading after unclean unmount, checkpoint xid 511, superblock xid 509
nx_mount:1508: disk0s3 reloading after unclean unmount, checkpoint xid 99721, superblock xid 99456
[PI5-PCIE] Link did not train (status=0x0001e08f)
[RAVYN-PI5] Stage 3: Broadcom VideoCore VII V3D 7.1.7...
[RAVYN-V3D] TFU 1024x768 BGRA8 HW BLIT PASS! err=0 1f=2079us 8f=16590us (~3033 MB/s)
[RAVYN-V3D] CSD QPU FP32 self-test FAIL: 1d=910us 8d=7269us 295.4 GFLOPS
[RAVYN-PI5] Stage 4: BCM2712 HDMI Display (IOBootFramebuffer)...
[RAVYN-PI5] Stage 5: RP1 Cadence GEM Gigabit Ethernet (en0)...
[RAVYN-ETH] PHY no link after auto-negotiation wait; continuing
[RAVYN-PI5] Stage 5b: Pi 5 fan (RP1 PWM1)...
[RAVYN-PI5] Stage 6: RP1 USB 3.0 xHCI Host & Native HID...
[RAVYN-PI5] Stage 7: BCM2712 SDIO2 + CYW43455 Wi-Fi (en1)...
[RAVYN-PI5] Stage 8: Pi 5 power button (HID Consumer Power)...
[RAVYN-PI5] BCM2712 hardware bring-up complete -> entering IOFindBSDRoot
[RAVYN-ETH] Link UP: 1000 Mbps full-duplex (BCM54213PE RGMII-ID)
apfs_log_op_with_proc:3290: disk3s1 mount-complete volume Macintosh HD, requested by: kernel_task (pid 0)
load_init_program: attempting to load /sbin/launchd
"AppleVPKeyStore":pid:175,sel:31:8596: unexpected session uid: -1 requested by: loginwindow (175)
[MALUM-IOMFB] swap #0 updates=0x7 layer0=<ptr> cursor=0 @0,0 powered=0
"AppleVPKeyStore":pid:340,msgid:0,msgno:0:13398: now: 72233750, deadline: -1 -> -1
"AppleVPKeyStore":pid:0,msgid:0,msgno:0:13398: now: 87569248, deadline: 87567171 -> -1
[MALUM-IOMFB] 454 swaps in 10074 ms (453 full frames), compose avg 4720 us, vsync=clock
[MALUM-IOMFB] 600 swaps in 10000 ms (600 full frames), compose avg 3543 us, vsync=clock
AMFI: Launch Constraint Violation (not enforcing), error info: c[6]p[2]m[3]e[255]
"AppleVPKeyStore":pid:171,:14003: operation failed (sel: 17 ret: e00002f0, -1)
"""

SAMPLE_AFTER_LOG = """ 16.50 MESS:00:00:16.500000:0: board: boardrev d04170 otp d04170
 27.10 RP1_NET rx dropped : 0
[PI5-SILICON-M27] Stage-1 Relocator Online on BCM2712!
[RAVYN-SDHCI] ONLINE! mode=UHS-SDR104 clk=200MHz dma=ADMA2-64 cmd23=1 bench=0MB/s RCA=0x59b4
[RAVYN-PI5] Boot timings (ms): total=612 mbox=8 rtc=3 sd=110 nvme=205 v3d=28 disp=42 eth=165 fan=1 usb=12 wifi=36 pwr=2
[RAVYN-PI5] BCM2712 hardware bring-up complete -> entering IOFindBSDRoot
"AppleVPKeyStore":pid:340,msgid:0,msgno:0:13398: now: 70500000, deadline: -1 -> -1
"""


class TestBootTimeline(unittest.TestCase):
    def test_parse_before_log(self):
        mod = _load_mod()
        rep = mod.parse_uart_text(SAMPLE_BEFORE_LOG, name="before.log")
        self.assertEqual(rep["firmware"]["first_s"], 16.63)
        self.assertEqual(rep["firmware"]["tftp_kernel_s"], 7.11)
        self.assertEqual(rep["firmware"]["tftp_kernel_bytes"], 24213963)
        self.assertAlmostEqual(rep["firmware"]["tftp_mbps"], 3.25, places=2)
        self.assertEqual(rep["firmware"]["stop_net_s"], 27.18)
        self.assertEqual(rep["kernel"]["pmap_startup_us"], 20481)

        kx = rep["kext"]
        self.assertEqual(kx["stages_seen"], ["1", "1b", "2", "2b", "3", "4", "5", "5b", "6", "7", "8"])
        self.assertEqual(kx["sd_mode"], "UHS-SDR104")
        self.assertEqual(kx["sd_clk_mhz"], 200)
        self.assertEqual(kx["sd_bench_mbps"], 83)
        self.assertTrue(kx["pcie1_no_link"])
        self.assertEqual(kx["v3d_tfu_us"], 2079 + 16590)
        self.assertEqual(kx["v3d_csd_us"], 910 + 7269)
        self.assertTrue(kx["eth_autoneg_timeout"])
        self.assertIsNotNone(kx["eth_link_up_line"])
        self.assertGreater(kx["eth_link_up_line"], kx["kext_done_line"])

        self.assertEqual(rep["apfs"]["unclean_reloads"], 2)
        self.assertEqual(rep["apfs"]["volumes_mounted"], ["Macintosh HD"])

        us = rep["userspace"]
        self.assertIsNotNone(us["launchd_line"])
        self.assertIsNotNone(us["loginwindow_line"])
        self.assertIsNotNone(us["first_swap_line"])
        self.assertEqual(us["vpks_first_uptime_s"], 72.23)
        self.assertEqual(us["vpks_last_uptime_s"], 87.57)
        self.assertEqual(us["iomfb_window_count"], 2)
        self.assertEqual(us["iomfb_active_s"], 20.1)
        self.assertEqual(us["amfi_lcv_count"], 1)
        self.assertEqual(us["vpks_fail_count"], 1)

    def test_parse_boot_timings_and_compare(self):
        mod = _load_mod()
        before = mod.parse_uart_text(SAMPLE_BEFORE_LOG, name="before.log")
        after = mod.parse_uart_text(SAMPLE_AFTER_LOG, name="after.log")
        self.assertEqual(after["kext"]["sd_bench_mbps"], 0)
        self.assertFalse(after["kext"]["eth_autoneg_timeout"])
        self.assertEqual(after["kext"]["timings_ms"]["total"], 612)
        self.assertEqual(after["kext"]["timings_ms"]["eth"], 165)
        self.assertEqual(after["kext"]["timings_ms"]["sd"], 110)

        cmp_text = mod.format_comparison(before, after)
        self.assertIn("userspace.vpks_first", cmp_text)
        self.assertIn("-1.73s", cmp_text)

    def test_paired_bench_metadata_and_json_cli(self):
        mod = _load_mod()
        with tempfile.TemporaryDirectory() as td:
            d = Path(td)
            uart = d / "desk-uart-20261215-160508.log"
            uart.write_text(SAMPLE_BEFORE_LOG, encoding="utf-8")
            (d / "desk-result-20261215-160508.json").write_text(
                json.dumps({"boot2_s": 336.5, "finished": True, "multi_image": "test.img"}),
                encoding="utf-8",
            )
            (d / "desk-20261215-160508-m0_start.txt").write_text(
                "16:01:08 start; 16:01  up 1 min, 0 users, load averages: 7.33 1.76 0.64\n",
                encoding="utf-8",
            )
            (d / "desk-20261215-160508-m1_end.txt").write_text(
                "16:05:07 end; 16:05  up 5 mins, 2 users, load averages: 586.48 303.19 131.25\n",
                encoding="utf-8",
            )
            rep = mod.parse_uart_text(uart.read_text(encoding="utf-8"), name=uart.name)
            mod.attach_paired_bench_metadata(rep, uart)
            self.assertEqual(rep["bench"]["boot2_s"], 336.5)
            self.assertEqual(rep["bench"]["hook_duration_s"], 239)
            summary = mod.format_report(rep)
            self.assertIn("boot2_s=336.5", summary)
            self.assertIn("hook_s=239", summary)


if __name__ == "__main__":
    unittest.main()
