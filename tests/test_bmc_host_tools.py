"""Host unit tests for malum-bmc/host CLI endpoints and O(n) boot-test scanning."""

import importlib.util
import os
import tempfile
import types
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[1]
HOST_DIR = REPO_ROOT / "malum-bmc" / "host"


def _load(name: str):
    spec = importlib.util.spec_from_file_location(f"bmc_host_{name}", HOST_DIR / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class FakeClient:
    def __init__(self, reads, start_total=100, start_panics=0):
        self.reads = list(reads)
        self.start_total = start_total
        self.start_panics = start_panics
        self.calls = []

    def rpc(self, payload):
        self.calls.append(payload)
        cmd = payload["cmd"]
        if cmd == "status":
            return {"ok": True, "uart_rx_total": self.start_total, "panic_count": self.start_panics}
        if cmd == "power_cycle":
            return {"ok": True, "action": "power_cycle"}
        if cmd == "uart_read":
            if self.reads:
                return self.reads.pop(0)
            return {"ok": True, "data": "", "next": payload["since"], "panic_count": self.start_panics}
        raise AssertionError(f"unexpected cmd {cmd}")


class TestBenchHostEndpoints(unittest.TestCase):
    def test_pi5_exec_defaults_and_overrides(self):
        mod = _load("pi5_exec")
        with mock.patch.dict(os.environ, {}, clear=True):
            args = mod.build_parser().parse_args(["uptime"])
            self.assertEqual(args.host, "192.168.77.2")
            self.assertEqual(args.port, 2324)
            self.assertEqual(args.cmd, "uptime")
        with mock.patch.dict(os.environ, {"PI5_HOST": "10.0.0.5", "PI5_CTRL_PORT": "3000"}, clear=True):
            args = mod.build_parser().parse_args([])
            self.assertEqual(args.host, "10.0.0.5")
            self.assertEqual(args.port, 3000)
            args2 = mod.build_parser().parse_args(["--host", "10.0.0.9", "--port", "4000", "ls"])
            self.assertEqual(args2.host, "10.0.0.9")
            self.assertEqual(args2.port, 4000)
            self.assertEqual(args2.cmd, "ls")

    def test_screenshot_and_hid_defaults_and_env(self):
        ss = _load("pi5_grab_screenshot")
        hid = _load("pi5_hid_send")
        with mock.patch.dict(os.environ, {}, clear=True):
            a = ss.build_parser().parse_args(["--out", "shot.png"])
            self.assertEqual(a.host, "192.168.77.2")
            self.assertEqual(a.bind, "192.168.77.1")
            self.assertEqual(a.port, 9999)
            h = hid.build_parser().parse_args([])
            self.assertEqual(h.host, "192.168.77.2")
            self.assertEqual(h.port, 9999)
        with mock.patch.dict(
            os.environ, {"PI5_HOST": "10.1.1.2", "PI5_BIND": "10.1.1.1", "PI5_UDP_PORT": "8888"}, clear=True
        ):
            a = ss.build_parser().parse_args(["--out", "shot.png"])
            self.assertEqual(a.host, "10.1.1.2")
            self.assertEqual(a.bind, "10.1.1.1")
            self.assertEqual(a.port, 8888)
            h = hid.build_parser().parse_args([])
            self.assertEqual(h.host, "10.1.1.2")
            self.assertEqual(h.port, 8888)

    def test_dhcp_and_tftp_defaults_and_env(self):
        dhcp = _load("pi5_dhcp_server")
        tftp = _load("pi5_tftp_server")
        with mock.patch.dict(os.environ, {}, clear=True):
            d = dhcp.build_parser().parse_args([])
            self.assertEqual(d.server_ip, "192.168.77.1")
            self.assertEqual(d.client_ip, "192.168.77.2")
            self.assertEqual(d.port, 67)
            t = tftp.build_parser().parse_args(["--root", "/tmp"])
            self.assertEqual(t.bind, "0.0.0.0")
            self.assertEqual(t.port, 69)
        with mock.patch.dict(
            os.environ,
            {
                "PI5_BIND": "10.2.2.1",
                "PI5_HOST": "10.2.2.2",
                "PI5_DHCP_PORT": "1067",
                "PI5_TFTP_BIND": "10.2.2.1",
                "PI5_TFTP_PORT": "1069",
            },
            clear=True,
        ):
            d = dhcp.build_parser().parse_args([])
            self.assertEqual(d.server_ip, "10.2.2.1")
            self.assertEqual(d.client_ip, "10.2.2.2")
            self.assertEqual(d.port, 1067)
            t = tftp.build_parser().parse_args(["--root", "/tmp"])
            self.assertEqual(t.bind, "10.2.2.1")
            self.assertEqual(t.port, 1069)


class TestPicoBootTestScan(unittest.TestCase):
    def test_straddling_wait_and_log_out_without_quadratic_join(self):
        mod = _load("pico_pi5_bmc")
        client = FakeClient(
            [
                {"ok": True, "data": "booting... DESK_", "next": 116, "panic_count": 0},
                {"ok": True, "data": "READY\n", "next": 122, "panic_count": 0},
            ]
        )
        with tempfile.TemporaryDirectory() as td:
            log_path = Path(td) / "boot.log"
            args = types.SimpleNamespace(
                tftp_src=None,
                tftp_dst=None,
                timeout=5.0,
                quiet=True,
                wait="DESK_READY",
                stop_on_panic=True,
                log_out=str(log_path),
                poll_interval=0.0,
            )
            res = mod.cmd_boot_test(client, args)
            self.assertTrue(res["ok"])
            self.assertTrue(res["matched"])
            self.assertFalse(res["panic_detected"])
            self.assertEqual(log_path.read_text(encoding="utf-8"), "booting... DESK_READY\n")

    def test_straddling_panic_stops_early(self):
        mod = _load("pico_pi5_bmc")
        client = FakeClient(
            [
                {"ok": True, "data": "hello pan", "next": 109, "panic_count": 0},
                {"ok": True, "data": "ic(cpu 0): boom", "next": 124, "panic_count": 0},
            ]
        )
        args = types.SimpleNamespace(
            tftp_src=None,
            tftp_dst=None,
            timeout=5.0,
            quiet=True,
            wait="NEVER",
            stop_on_panic=True,
            log_out=None,
            poll_interval=0.0,
        )
        res = mod.cmd_boot_test(client, args)
        self.assertFalse(res["ok"])
        self.assertTrue(res["panic_detected"])
        self.assertFalse(res["matched"])


if __name__ == "__main__":
    unittest.main()
