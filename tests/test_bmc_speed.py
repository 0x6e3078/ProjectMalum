"""The BMC has to read the serial log faster than the Pi writes it (115200 baud, 11,520 bytes/s)."""
import importlib.util
import json
import os
import shutil
import subprocess
import types
import unittest
from pathlib import Path
from unittest import mock

BMC = Path(__file__).resolve().parents[1] / "malum-bmc"
MICROPYTHON = os.environ.get("MICROPYTHON") or shutil.which("micropython")


def load_host():
    spec = importlib.util.spec_from_file_location("bmc_speed_host", BMC / "host" / "pico_pi5_bmc.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class FakeSerial:
    """Delivers the reply in USB packets of 64 bytes and counts the calls."""

    def __init__(self, data):
        self.data = bytearray(data)
        self.reads = 0

    @property
    def in_waiting(self):
        return len(self.data)

    def write(self, data):
        pass

    def flush(self):
        pass

    def read(self, size):
        self.reads += 1
        out = bytes(self.data[:size])
        del self.data[:size]
        return out


class TestHost(unittest.TestCase):
    def setUp(self):
        self.mod = load_host()

    def client(self, data):
        cli = self.mod.BMCClient(timeout=1)
        cli._ser = FakeSerial(data)
        return cli

    def test_reply_is_read_in_bulk(self):
        reply = json.dumps({"id": 1, "ok": True, "data": "x" * 2048}).encode() + b"\n"
        cli = self.client(reply)
        self.assertEqual(len(cli.rpc({"cmd": "uart_read"})["data"]), 2048)
        self.assertLessEqual(cli._ser.reads, 2)

    def test_second_line_is_kept_for_the_next_request(self):
        cli = self.client(b'{"id": 9, "stale": true}\n{"id": 1, "ok": true}\n{"id": 2, "ok": true, "n": 2}\n')
        self.assertTrue(cli.rpc({"cmd": "ping"})["ok"])
        self.assertEqual(cli.rpc({"cmd": "ping"})["n"], 2)

    def test_boot_test_waits_only_without_a_backlog(self):
        clock = [0.0]
        sleeps = []

        def tick():
            clock[0] += 0.01
            return clock[0]

        self.mod.time = types.SimpleNamespace(monotonic=tick, sleep=sleeps.append)
        args = types.SimpleNamespace(tftp_src=None, tftp_dst=None, timeout=5, wait="READY", stop_on_panic=True,
                                     quiet=True, log_out=None, poll_interval=0.25, check_ping=False)
        end = 20480

        def rpc(req):
            if req["cmd"] == "status":
                return {"ok": True, "power_job": {}, "uart_rx_total": 0}
            if req["cmd"] == "power_start":
                return {"ok": True, "state": "pending", "job_id": 1}
            if req["cmd"] == "power_status":
                return {"ok": True, "state": "complete", "job_id": 1}
            since = req["since"]
            if since >= end:
                return {"ok": True, "next": since + 5, "total": since + 5, "data": "READY", "panic_count": 0}
            return {"ok": True, "next": since + 2048, "total": end, "data": "x" * 2048, "panic_count": 0}

        client = mock.Mock()
        client.rpc.side_effect = rpc
        res = self.mod.cmd_boot_test(client, args, {})
        self.assertTrue(res["ok"])
        self.assertEqual(sleeps, [0.25])  # once, after the last byte of the backlog


@unittest.skipUnless(MICROPYTHON, "needs micropython (set MICROPYTHON)")
class TestOnMicroPython(unittest.TestCase):
    def test_compiled_filter_equals_the_plain_one(self):
        code = """
import sys
sys.path.insert(0, %r)
from textfilter import replace_unprintable
buf = bytearray(bytes(range(256)) * 3)
want = bytes(b if (32 <= b <= 126 or b in (9, 10, 13)) else 63 for b in buf)
n = 600
replace_unprintable(buf, n)
assert bytes(buf[:n]) == want[:n]
assert bytes(buf[n:]) == (bytes(range(256)) * 3)[n:], "wrote past n"
replace_unprintable(buf, 0)
print("same")
""" % str(BMC / "firmware")
        out = subprocess.run([MICROPYTHON, "-c", code], capture_output=True, text=True, timeout=20)
        self.assertEqual(out.stdout.strip(), "same", out.stderr)


if __name__ == "__main__":
    unittest.main()
