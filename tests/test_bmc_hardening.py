"""Unit tests for the 10 firmware fixes in malum-bmc/firmware.

Uses stand-ins for machine, rp2, network, uselect, and uasyncio — never touches COM6 or real hardware.
"""

import asyncio
import os
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
FW_DIR = REPO_ROOT / "malum-bmc" / "firmware"
TESTS_DIR = REPO_ROOT / "tests"

if str(FW_DIR) not in sys.path:
    sys.path.insert(0, str(FW_DIR))
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

from test_bmc_10wire_full import (  # noqa: E402
    FakeClock,
    _build_link_frame,
    _build_wol_packet,
    _install_stubs,
    _teardown_stubs,
)


class FakeWDT:
    instances = []

    def __init__(self, id=0, timeout=8000):
        self.id = id
        self.timeout = timeout
        self.feeds = 0
        FakeWDT.instances.append(self)

    def feed(self):
        self.feeds += 1


class TestFirmwareHardening(unittest.TestCase):
    def setUp(self):
        FakeWDT.instances.clear()
        self.clock = FakeClock(10000)
        self.env = _install_stubs(self.clock)
        sys.modules["machine"].WDT = FakeWDT
        self.tmp = tempfile.TemporaryDirectory()
        self.bb_dir = os.path.join(self.tmp.name, "bb")
        self.wifi_path = os.path.join(self.tmp.name, "wifi.json")
        self.state_path = os.path.join(self.tmp.name, "boot_state.json")
        self.bmc = self.env["main"].PicoBMC(
            blackbox_dir=self.bb_dir,
            wifi_settings_path=self.wifi_path,
            state_path=self.state_path,
        )

    def tearDown(self):
        self.tmp.cleanup()
        _teardown_stubs(self.env)

    def _set_gp1(self, level):
        if level:
            self.env["mem32"][0xD0000004] |= (1 << 1)
        else:
            self.env["mem32"][0xD0000004] &= ~(1 << 1)

    def _toggle_hb(self, times=2, step_ms=250):
        hb = self.bmc.expansion.heartbeat
        for _ in range(times):
            hb._value = 0 if hb._value else 1
            self.bmc.refresh_pi_state(self.clock.now)
            self.clock.advance(step_ms)

    def _quiet(self, ms, look=None):
        """Time passes without a beat while the monitor keeps looking, as its loop does."""
        look = look or self.bmc.refresh_pi_state
        for _ in range(ms // 100):
            self.clock.advance(100)
            look(self.clock.now)

    def _make_running(self, with_hello=False):
        self._set_gp1(1)
        self.bmc.expansion.panic._value = 0
        if with_hello:
            hello = _build_link_frame(0x01, 1, b"\x01malum-27.2.1")
            self.bmc.link.feed_bytes(hello, self.clock.now)
        self.bmc.expansion.heartbeat._value = 0
        self.bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(250)
        self._toggle_hb(5, 250)
        st, _ = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "running")

    # 1. Old kernels without hello frame
    def test_01_old_kernel_no_hello_never_freezes_or_autorestarts(self):
        self._make_running(with_hello=False)
        self.bmc.auto_restart.set_config(True, wait_ms=5000)

        # Heartbeat stops > 5 s with GP1 high, no hello frame received.
        self._quiet(5500)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "unknown")
        self.assertEqual(ev, "heartbeat_stopped_old_kernel")

        # Monitor must not arm blackbox or trigger auto-restart.
        triggered = self.bmc._tick_monitor(self.clock.now)
        self.assertFalse(triggered)
        self.assertFalse(self.bmc.blackbox.is_pending())
        self.clock.advance(10000)
        self.assertFalse(self.bmc._tick_monitor(self.clock.now))
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 0)

        # Even if panic pin were high without hello, auto-restart requires hello.
        self.assertFalse(
            self.bmc.auto_restart.check(self.clock.now, "panicked", None, True, hello_seen=False)
        )

        # Now with a hello frame, stopping H > 5 s DOES conclude frozen.
        self._make_running(with_hello=True)
        self._quiet(5500)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "frozen")
        self.assertEqual(ev, "heartbeat_stopped_5s_gp1_high")

    # 2. Unannounced restart banners cut into pieces
    def test_02_unannounced_restart_banners_split_across_chunks(self):
        self._make_running(with_hello=True)
        self.bmc.power_state.on_state_frame(2, self.clock.now)
        starts_before = len(self.bmc.timeline.summary())
        self.assertGreaterEqual(starts_before, 1)

        # Feed RPi: BOOTLOADER split into tiny pieces through UART pump path.
        for chunk in (b"noise\r\nRPi: ", b"BOOT", b"LOADER start\r\n"):
            self.bmc.uart.rx.extend(chunk)
            self.bmc._pump_uart_once()

        self.assertFalse(self.bmc.power_state.hello_seen)
        self.assertIsNone(self.bmc.power_state.announced_state)
        self.assertFalse(self.bmc.power_state._hb_toggled_since_power)
        self.assertEqual(len(self.bmc.timeline.summary()), starts_before + 1)
        st, _ = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "starting")

        # Bring Pi to running + hello again, then restart with split [PI5-SILICON banner.
        self._make_running(with_hello=True)
        starts_mid = len(self.bmc.timeline.summary())
        for chunk in (b"\r\n[PI5-", b"SILICON-M27] Stage-1 Relocator Online\r\n"):
            self.bmc.uart.rx.extend(chunk)
            self.bmc._pump_uart_once()

        self.assertFalse(self.bmc.power_state.hello_seen)
        self.assertIsNone(self.bmc.power_state.announced_state)
        self.assertFalse(self.bmc.power_state._hb_toggled_since_power)
        self.assertEqual(len(self.bmc.timeline.summary()), starts_mid + 1)

        # Subsequent [PI5-SILICON-M27] lines during the same boot must not spam extra entries.
        self.bmc.uart.rx.extend(b"[PI5-SILICON-M27] Relocating kernel...\r\n")
        self.bmc._pump_uart_once()
        self.assertEqual(len(self.bmc.timeline.summary()), starts_mid + 1)

    # 3. Boot loader crash recovery for confirmed slot + Ctrl-C -> REPL
    def test_03_boot_loader_confirmed_crash_retry_fallback_and_ctrl_c(self):
        import boot_loader

        root = Path(self.tmp.name) / "loader_test"
        (root / "slot_a").mkdir(parents=True)
        (root / "slot_b").mkdir(parents=True)
        state_path = str(root / "boot_state.json")
        crash_log = str(root / "last_crash.txt")

        # Confirmed slot_a always crashes with a long (>2KB) error message.
        (root / "slot_a" / "main.py").write_text(
            "def run_app(is_pending=False, state_path=''):\n"
            "    raise RuntimeError('X' * 2500)\n",
            encoding="utf-8",
        )
        # slot_b has a working program that records its run and returns.
        ran_file = str(root / "slot_b_ran.txt")
        (root / "slot_b" / "main.py").write_text(
            f"def run_app(is_pending=False, state_path=''):\n"
            f"    with open({ran_file!r}, 'w') as f:\n"
            f"        f.write('ok')\n",
            encoding="utf-8",
        )
        boot_loader.save_boot_state({
            "active": "slot_a", "pending": None, "fallback": "slot_b",
            "boot_attempts": 0, "confirmed": True,
        }, state_path)

        sleeps = []
        now_s = [100]

        def fake_sleep(sec):
            sleeps.append(sec)
            now_s[0] += sec

        orig_path = list(sys.path)
        try:
            boot_loader.boot(
                root=str(root),
                state_path=state_path,
                crash_log_path=crash_log,
                sleep_fn=fake_sleep,
                time_fn=lambda: now_s[0],
                max_loops=10,
            )
            self.assertTrue(Path(ran_file).is_file())
            self.assertTrue(Path(crash_log).is_file())
            self.assertLessEqual(Path(crash_log).stat().st_size, 1024)
            self.assertEqual(sleeps, [3, 3, 3])
            st = boot_loader.load_boot_state(state_path)
            self.assertEqual(st["active"], "slot_b")

            # Ctrl-C (KeyboardInterrupt) must disable watchdog and propagate to REPL.
            import importlib
            sys.modules.pop("main", None)
            importlib.invalidate_caches()
            self.env["mem32"][0x40058000] = 1 << 30
            (root / "slot_b" / "main.py").write_text(
                "def run_app(is_pending=False, state_path=''):\n"
                "    raise KeyboardInterrupt()\n",
                encoding="utf-8",
            )
            with self.assertRaises(KeyboardInterrupt):
                boot_loader.boot(
                    root=str(root),
                    state_path=state_path,
                    crash_log_path=crash_log,
                    sleep_fn=fake_sleep,
                    time_fn=lambda: now_s[0],
                    max_loops=5,
                )
            self.assertEqual(self.env["mem32"][0x40058000] & (1 << 30), 0)
        finally:
            sys.path[:] = orig_path
            sys.modules.pop("main", None)

    # 4. RP2040 Watchdog (8 s) fed only when UART pump and USB task ran lately
    def test_04_watchdog_fed_only_when_uart_and_usb_fresh_and_ctrl_c_disables(self):
        wdt = self.bmc.init_watchdog()
        self.assertIsNotNone(wdt)
        self.assertEqual(wdt.timeout, 8000)

        # Both fresh -> monitor feeds WDT.
        self.bmc._uart_pump_ms = self.clock.now
        self.bmc._usb_rpc_ms = self.clock.now
        self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(wdt.feeds, 1)

        # UART pump stale (> 3 s) -> monitor does NOT feed WDT.
        self.clock.advance(4000)
        self.bmc._usb_rpc_ms = self.clock.now
        self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(wdt.feeds, 1)

        # USB task stale (> 3 s) -> monitor does NOT feed WDT.
        self.bmc._uart_pump_ms = self.clock.now
        self.bmc._usb_rpc_ms = self.clock.now - 4000
        self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(wdt.feeds, 1)

        # Both fresh again -> feeds again.
        self.bmc._usb_rpc_ms = self.clock.now
        self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(wdt.feeds, 2)

        # disable_watchdog clears RP2040 WATCHDOG CTRL.ENABLE (bit 30).
        self.env["mem32"][0x40058000] = (1 << 30) | 0x07
        self.env["main"].disable_watchdog()
        self.assertEqual(self.env["mem32"][0x40058000] & (1 << 30), 0)
        self.assertEqual(self.env["mem32"][0x40058000] & 0x07, 0x07)

    # 5. Task guard catches exceptions (incl. MemoryError), counts, keeps last error, continues
    def test_05_task_guard_counts_keeps_last_error_and_continues(self):
        attempts = [0]

        async def flaky():
            attempts[0] += 1
            if attempts[0] == 1:
                raise MemoryError("simulated oom")
            if attempts[0] == 2:
                raise ValueError("simulated bad value")
            return

        asyncio.run(self.bmc._guarded_task("demo_task", flaky, pause_ms=5))
        self.assertEqual(attempts[0], 3)
        st = self.bmc.status_dict()
        self.assertIn("task_errors", st)
        self.assertEqual(st["task_errors"]["demo_task"]["count"], 2)
        self.assertIn("ValueError", st["task_errors"]["demo_task"]["last_error"])

    # 6. Wake on LAN 30 s cooldown + lock against duplicate packets in same poll
    def test_06_wol_cooldown_30s_and_lock_against_duplicates(self):
        wm = self.bmc._get_wifi()
        mac = "2c:cf:67:aa:bb:cc"
        wm.configure(ssid="Lab", password="pw", wol_macs=[mac])
        pkt = _build_wol_packet(mac)

        # Put Pi in off state.
        self._set_gp1(0)
        self.bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(1200)
        self.bmc.refresh_pi_state(self.clock.now)

        # Two packets in the same poll (concurrent) -> only one acts.
        async def _two_at_once():
            return await asyncio.gather(wm.handle_wol_packet(pkt), wm.handle_wol_packet(pkt))

        self.env["uasyncio"].sleep_ms_calls.clear()
        r1, r2 = asyncio.run(_two_at_once())
        actions = sorted([r1["action"], r2["action"]])
        self.assertIn("pw_tap_250ms", actions)
        self.assertEqual(actions.count("pw_tap_250ms"), 1)
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [250])

        # Another packet 10 s later -> still within 30 s cooldown -> ignored.
        self.clock.advance(10000)
        self.bmc.refresh_pi_state(self.clock.now)
        r3 = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r3["action"], "ignored_cooldown")
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [250])

        # After 30 s cooldown -> acts again.
        self.clock.advance(25000)
        self.bmc.refresh_pi_state(self.clock.now)
        r4 = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r4["action"], "pw_tap_250ms")

    # 7. power_off must not switch a Pi on when off or deep sleep; power_press unchanged
    def test_07_power_off_noop_when_off_or_deep_sleep_and_power_press_unchanged(self):
        # Off -> power_off does nothing and says so.
        self._set_gp1(0)
        self.bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(1200)
        self.bmc.refresh_pi_state(self.clock.now)
        self.env["uasyncio"].sleep_ms_calls.clear()
        r_off = asyncio.run(self.bmc.handle_command({"cmd": "power_off"}, local=True))
        self.assertTrue(r_off["ok"] and r_off.get("noop"))
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        # Deep sleep -> power_off does nothing and says so.
        self.bmc.power_state.on_state_frame(3, self.clock.now)
        r_deep = asyncio.run(self.bmc.handle_command({"cmd": "power_off"}, local=True))
        self.assertTrue(r_deep["ok"] and r_deep.get("noop"))
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        # power_press still works explicitly when off.
        self.bmc.power_state._reset_power_off()
        self.bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(1200)
        self.bmc.refresh_pi_state(self.clock.now)
        r_press = asyncio.run(self.bmc.handle_command({"cmd": "power_press", "ms": 250}, local=True))
        self.assertTrue(r_press["ok"])
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [250])

    # 8. Black box text arming only when H stopped or P high; never write flash while H toggles
    def test_11_stray_edges_of_a_restart_are_no_heartbeat(self):
        ps = self.bmc.power_state
        self._make_running()
        ps.on_hello_frame(self.clock.now)
        self._quiet(6000)
        self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "frozen")
        for gap in (20, 10, 1800, 250, 30):  # what H does while the Pi restarts
            self._toggle_hb(1, gap)
            self.assertNotEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "running")
        self._toggle_hb(5, 250)
        self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "running")

    def test_13_a_busy_pico_does_not_call_the_pi_frozen(self):
        ps = self.bmc.power_state
        self._make_running(with_hello=True)
        self.clock.advance(9000)  # the Pico took an update and never looked
        self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "running")
        for _ in range(60):  # now it looks, and there really is no beat
            self.clock.advance(100)
            self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(ps.pi_state, "frozen")

    def test_14_an_announced_stop_shows_at_once(self):
        ps = self.bmc.power_state
        for code, words in ((4, "shutdown_announced"), (5, "restarting_announced")):
            self._make_running(with_hello=True)
            ps.on_state_frame(code, self.clock.now)
            self.assertEqual(self.bmc.refresh_pi_state(self.clock.now), ("unknown", words))
            self._quiet(8000)
            self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[1], words)
            self._toggle_hb(5, 250)  # it changed its mind: beats again
            self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "running")
        ps.on_state_frame(4, self.clock.now)
        self._set_gp1(0)
        self._quiet(1500)
        self.assertEqual(ps.pi_state, "off")

    def test_12_waking_up_is_not_a_freeze(self):
        ps = self.bmc.power_state
        self._make_running()
        ps.on_hello_frame(self.clock.now)
        ps.on_state_frame(2, self.clock.now)
        self.clock.advance(600000)
        self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "asleep")
        ps.on_state_frame(1, self.clock.now)
        self.clock.advance(200)
        self.assertEqual(self.bmc.refresh_pi_state(self.clock.now)[0], "running")

    def test_08_blackbox_text_arming_and_never_write_while_h_toggles(self):
        self._make_running(with_hello=True)

        # Harmless log line containing "Debugger called:" while H is toggling and P is low.
        self.bmc.uart.rx.extend(b"old log: Debugger called: from yesterday\r\n")
        self.bmc._pump_uart_once()
        self.bmc._tick_monitor(self.clock.now)
        self.assertFalse(self.bmc.blackbox.is_pending())

        # Keep H toggling for 3 s (serial silent > 2 s) -> must NEVER write flash.
        for _ in range(12):
            self._toggle_hb(1, 250)
            self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 0)

        # Even if manually armed while H toggles, never write flash while H toggles.
        self.bmc.blackbox.arm("panic", self.clock.now)
        self.clock.advance(3000)
        self._toggle_hb(1, 0)
        self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 0)

        # Now P goes high and H stops -> arms and writes after 2 s silence.
        self.bmc.expansion.panic._value = 1
        self.bmc._tick_monitor(self.clock.now)
        self.assertTrue(self.bmc.blackbox.is_pending())
        self._quiet(5500, self.bmc._tick_monitor)
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 1)

    # 9. crc16 uses table (16 or 256 entries) and matches CCITT-FALSE reference
    def test_09_crc16_table_and_correctness(self):
        import link_rx

        self.assertTrue(hasattr(link_rx, "_CRC16_TABLE"))
        self.assertIn(len(link_rx._CRC16_TABLE), (16, 256))
        self.assertEqual(link_rx.crc16_ccitt_false(b"123456789"), 0x29B1)
        self.assertEqual(link_rx.crc16_ccitt_false(b""), 0xFFFF)
        sample = bytes((i * 37 + 13) & 0xFF for i in range(260))
        self.assertEqual(link_rx.crc16_ccitt_false(sample), link_rx.crc16_ccitt_false(bytearray(sample), 260))
        self.assertEqual(link_rx.crc16_ccitt_false(memoryview(sample), 100), link_rx.crc16_ccitt_false(sample[:100]))

    # 10. Web page: plain words, dark/light mode, 5 s refresh, no outside files, date only if clock known
    def test_10_mobile_page_plain_words_modes_refresh_and_clock(self):
        import wifi_web

        base_status = {
            "pi_state": "running",
            "power_evidence": "heartbeat_active",
            "uptime_ms": 65000,
            "link": {"numbers": {"temp_c": 54.2, "cpu_mhz": 2400, "power_mw": 4500}},
            "starts": [{"id": 1, "t0_ms": 20000, "first_serial_ms": 800, "first_heartbeat_ms": 3200, "stages": []}],
            "blackbox": {
                "last_crash": {
                    "id": 1, "reason": "panic", "pi_state": "panicked",
                    "uptime_ms": 15000, "serial_bytes": 1200, "timestamp": None,
                }
            },
        }
        html_no_clock = wifi_web.render_mobile_page(base_status)
        self.assertIn("prefers-color-scheme: dark", html_no_clock)
        self.assertIn("http-equiv=refresh", html_no_clock.lower().replace('"', "").replace("'", ""))
        self.assertIn("content=5", html_no_clock.lower().replace('"', "").replace("'", ""))
        self.assertIn("viewport", html_no_clock.lower())
        self.assertNotIn("http://", html_no_clock.lower())
        self.assertNotIn("https://", html_no_clock.lower())
        self.assertNotIn("heartbeat_active", html_no_clock)
        self.assertIn("Running", html_no_clock)
        self.assertIn("54.2", html_no_clock)
        self.assertIn("2400 MHz", html_no_clock)
        self.assertIn("4.5 W", html_no_clock)
        self.assertIn("45 s", html_no_clock)
        # No bogus date when clock is unknown.
        self.assertNotIn("1970-", html_no_clock)
        self.assertNotIn("2021-", html_no_clock)
        self.assertNotIn("2026-", html_no_clock)

        # When clock IS known (timestamp present), crash date is shown.
        base_status["blackbox"]["last_crash"]["timestamp"] = "2026-12-30 22:00"
        html_with_clock = wifi_web.render_mobile_page(base_status)
        self.assertIn("2026-12-30 22:00", html_with_clock)


if __name__ == "__main__":
    unittest.main()
