"""Boot success must be fenced by the completed power job and bounded ping retries."""
import importlib.util
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

HOST = Path(__file__).resolve().parents[1] / "malum-bmc" / "host"


def load():
    spec = importlib.util.spec_from_file_location("boot_fence_test", HOST / "pico_pi5_bmc.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestBootFence(unittest.TestCase):
    def setUp(self):
        self.mod = load()
        self.args = types.SimpleNamespace(
            tftp_src=None,
            tftp_dst=None,
            timeout=1,
            wait="READY",
            stop_on_panic=True,
            quiet=True,
            log_out=None,
            poll_interval=0,
            check_ping=True,
        )
        self.cfg = {"pi_ip": "192.0.2.1"}
        self.clock = 0.0
        self.mod.time = types.SimpleNamespace(monotonic=self.tick, sleep=lambda _: None)

    def tick(self):
        self.clock += 0.05
        return self.clock

    def test_pending_does_not_read_old_uart_or_ping(self):
        client = mock.Mock()

        def rpc(req):
            if req["cmd"] == "status":
                return {"ok": True, "power_job": {}, "uart_rx_total": 10}
            if req["cmd"] == "power_start":
                return {"ok": True, "state": "pending", "job_id": 1}
            if req["cmd"] == "power_status":
                return {"ok": True, "state": "pending", "job_id": 1}
            self.fail("pending boot should never read old UART")

        client.rpc.side_effect = rpc
        with mock.patch.object(self.mod, "probe_network") as net:
            result = self.mod.cmd_boot_test(client, self.args, self.cfg)
        self.assertFalse(result["ok"])
        self.assertFalse(result["uart_matched"])
        self.assertFalse(result["ping_ok"])
        self.assertTrue(result["timed_out"])
        net.assert_not_called()

    def test_complete_and_fresh_marker_and_ping_required(self):
        for ping in (True, False):
            self.clock = 0.0
            status_count = 0
            client = mock.Mock()

            def rpc(req):
                nonlocal status_count
                if req["cmd"] == "status":
                    status_count += 1
                    return {"ok": True, "power_job": {}, "uart_rx_total": 10 if status_count == 1 else 99}
                if req["cmd"] == "power_start":
                    return {"ok": True, "state": "pending", "job_id": 1}
                if req["cmd"] == "power_status":
                    return {"ok": True, "state": "complete", "job_id": 1}
                self.assertEqual(req["since"], 99)
                return {"ok": True, "next": 104, "data": "READY", "panic_count": 0}

            client.rpc.side_effect = rpc
            with mock.patch.object(self.mod, "probe_network", return_value={"ping_ok": ping}):
                result = self.mod.cmd_boot_test(client, self.args, self.cfg)
            self.assertEqual(result["ok"], ping)
            self.assertTrue(result["uart_matched"])
            self.assertEqual(result["ping_ok"], ping)
            self.assertIn("cycle_done_ms", result["stage_timings_ms"])
            self.assertEqual(result["cycle"]["state"], "complete")

    def test_dying_kernel_pwrbtn_during_hold_does_not_false_match(self):
        """Regression test for Bug 1: [MALUM-PWRBTN] during 6.5s hold must not match MALUM-."""
        self.clock = 0.0
        args = types.SimpleNamespace(
            tftp_src=None,
            tftp_dst=None,
            timeout=30.0,
            wait="MALUM-",
            stop_on_panic=True,
            quiet=True,
            log_out=None,
            poll_interval=0.0,
            check_ping=False,
        )
        # Simulate ring buffer: bytes 10..58 are dying kernel [MALUM-PWRBTN] emitted during hold;
        # bytes 58..82 are the new kernel boot banner emitted after power_cycle completes.
        uart_log = (
            "x" * 10
            + "[MALUM-PWRBTN] hold 6.5s detected, shutting down\n"
            + "[MALUM-BOOT] xnu online\n"
        )
        hold_end_offset = 10 + len("[MALUM-PWRBTN] hold 6.5s detected, shutting down\n")
        power_polls = 0
        uart_reads = []
        client = mock.Mock()

        def rpc(req):
            nonlocal power_polls
            cmd = req["cmd"]
            if cmd == "status":
                # Before cycle finishes, uart_rx_total is 10; after cycle completes, it has advanced past PWRBTN.
                rx_total = 10 if power_polls < 3 else hold_end_offset
                return {"ok": True, "power_job": {}, "uart_rx_total": rx_total, "panic_count": 0}
            if cmd == "power_start":
                return {"ok": True, "state": "pending", "job_id": 7}
            if cmd == "power_status":
                power_polls += 1
                if power_polls < 3:
                    return {"ok": True, "state": "pending", "job_id": 7}
                return {"ok": True, "state": "complete", "job_id": 7}
            if cmd == "uart_read":
                self.assertGreaterEqual(power_polls, 3, "must not read UART while power_job is pending")
                self.assertGreaterEqual(req["since"], hold_end_offset)
                uart_reads.append(req["since"])
                chunk = uart_log[req["since"]:]
                return {"ok": True, "next": len(uart_log), "data": chunk, "panic_count": 0}
            self.fail(f"unexpected cmd {cmd}")

        client.rpc.side_effect = rpc
        result = self.mod.cmd_boot_test(client, args, self.cfg)
        self.assertTrue(result["ok"])
        self.assertEqual(result["exit_code"], 0)
        self.assertTrue(result["matched"])
        self.assertTrue(result["uart_matched"])
        self.assertIsNone(result["ping_ok"])
        self.assertEqual(uart_reads, [hold_end_offset])

    def test_post_fence_pwrbtn_marker_ignored_for_generic_malum_wait(self):
        """Defense-in-depth: [MALUM-PWRBTN] after fence must not satisfy --wait MALUM-."""
        self.clock = 0.0
        args = types.SimpleNamespace(
            tftp_src=None,
            tftp_dst=None,
            timeout=1.0,
            wait="MALUM-",
            stop_on_panic=True,
            quiet=True,
            log_out=None,
            poll_interval=0.0,
            check_ping=False,
        )
        chunks = [
            {"ok": True, "next": 40, "data": "[MALUM-PWRBTN] spurious shutdown line\n", "panic_count": 0},
        ]
        client = mock.Mock()

        def rpc(req):
            cmd = req["cmd"]
            if cmd == "status":
                return {"ok": True, "uart_rx_total": 10, "panic_count": 0}
            if cmd == "power_cycle":
                return {"ok": True, "action": "power_cycle"}
            if cmd == "uart_read":
                if chunks:
                    return chunks.pop(0)
                return {"ok": True, "next": 40, "data": "", "panic_count": 0}
            self.fail(f"unexpected cmd {cmd}")

        client.rpc.side_effect = rpc
        result = self.mod.cmd_boot_test(client, args, self.cfg)
        self.assertFalse(result["ok"])
        self.assertEqual(result["exit_code"], 3)
        self.assertFalse(result["uart_matched"])
        self.assertTrue(result["timed_out"])

    def test_check_ping_retries_until_third_attempt_succeeds(self):
        """Regression test for Bug 2: first 2 pings fail, 3rd succeeds -> boot succeeds."""
        self.clock = 0.0
        sleeps = []

        def fake_sleep(dt):
            sleeps.append(dt)
            self.clock += dt

        self.mod.time = types.SimpleNamespace(monotonic=self.tick, sleep=fake_sleep)
        args = types.SimpleNamespace(
            tftp_src=None,
            tftp_dst=None,
            timeout=60.0,
            wait="MALUM-",
            stop_on_panic=True,
            quiet=True,
            log_out=None,
            poll_interval=0.0,
            check_ping=True,
            ping_timeout=25.0,
        )
        client = mock.Mock()

        def rpc(req):
            cmd = req["cmd"]
            if cmd == "status":
                return {"ok": True, "power_job": {}, "uart_rx_total": 20, "panic_count": 0}
            if cmd == "power_start":
                return {"ok": True, "state": "pending", "job_id": 2}
            if cmd == "power_status":
                return {"ok": True, "state": "complete", "job_id": 2}
            if cmd == "uart_read":
                return {"ok": True, "next": 44, "data": "[MALUM-BOOT] desktop up\n", "panic_count": 0}
            self.fail(f"unexpected cmd {cmd}")

        client.rpc.side_effect = rpc
        ping_responses = [
            {"configured": True, "pi_ip": "192.0.2.1", "ping_ok": False, "rtt_ms": None, "tcp": {}},
            {"configured": True, "pi_ip": "192.0.2.1", "ping_ok": False, "rtt_ms": None, "tcp": {}},
            {"configured": True, "pi_ip": "192.0.2.1", "ping_ok": True, "rtt_ms": 1.4, "tcp": {}},
        ]
        with mock.patch.object(self.mod, "probe_network", side_effect=ping_responses) as net:
            result = self.mod.cmd_boot_test(client, args, self.cfg)

        self.assertTrue(result["ok"])
        self.assertEqual(result["exit_code"], 0)
        self.assertTrue(result["uart_matched"])
        self.assertTrue(result["ping_ok"])
        self.assertFalse(result["timed_out"])
        self.assertEqual(net.call_count, 3)
        self.assertEqual(sleeps, [1.0, 1.0])
        self.assertIn("ping_ok_ms", result["stage_timings_ms"])

    def test_check_ping_timeout_distinguishes_uart_matched_from_ping_ok(self):
        """When UART matches but ping stays down past --ping-timeout, JSON reports uart_matched=True, ping_ok=False."""
        self.clock = 0.0

        def fake_sleep(dt):
            self.clock += dt

        self.mod.time = types.SimpleNamespace(monotonic=self.tick, sleep=fake_sleep)
        args = types.SimpleNamespace(
            tftp_src=None,
            tftp_dst=None,
            timeout=60.0,
            wait="MALUM-",
            stop_on_panic=True,
            quiet=True,
            log_out=None,
            poll_interval=0.0,
            check_ping=True,
            ping_timeout=3.0,
        )
        client = mock.Mock()

        def rpc(req):
            cmd = req["cmd"]
            if cmd == "status":
                return {"ok": True, "power_job": {}, "uart_rx_total": 20, "panic_count": 0}
            if cmd == "power_start":
                return {"ok": True, "state": "pending", "job_id": 3}
            if cmd == "power_status":
                return {"ok": True, "state": "complete", "job_id": 3}
            if cmd == "uart_read":
                return {"ok": True, "next": 44, "data": "[MALUM-BOOT] desktop up\n", "panic_count": 0}
            self.fail(f"unexpected cmd {cmd}")

        client.rpc.side_effect = rpc
        with mock.patch.object(
            self.mod,
            "probe_network",
            return_value={"configured": True, "pi_ip": "192.0.2.1", "ping_ok": False, "rtt_ms": None, "tcp": {}},
        ) as net:
            result = self.mod.cmd_boot_test(client, args, self.cfg)

        self.assertFalse(result["ok"])
        self.assertEqual(result["exit_code"], 3)
        self.assertTrue(result["timed_out"])
        self.assertTrue(result["uart_matched"])
        self.assertFalse(result["ping_ok"])
        self.assertGreaterEqual(net.call_count, 3)
        self.assertLessEqual(net.call_count, 4)

    def test_cli_ping_timeout_default_and_override(self):
        with mock.patch.object(sys, "path", [str(HOST)] + list(sys.path)):
            parser = self.mod.build_parser()
        default_args = parser.parse_args(["boot", "--check-ping"])
        self.assertTrue(default_args.check_ping)
        self.assertEqual(default_args.ping_timeout, 25.0)
        custom_args = parser.parse_args(["boot", "--check-ping", "--ping-timeout", "12.5"])
        self.assertEqual(custom_args.ping_timeout, 12.5)
