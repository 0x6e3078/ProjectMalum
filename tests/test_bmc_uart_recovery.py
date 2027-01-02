"""Independent review regression & stress tests over Task FB (Task FC)."""

import asyncio
import importlib.util
import json
import sys
import time
import types
import unittest
from pathlib import Path
from unittest import mock

FC_ROOT = Path(__file__).resolve().parents[1]
FW_DIR = FC_ROOT / "malum-bmc" / "firmware"
HOST_DIR = FC_ROOT / "malum-bmc" / "host"


class FakePin:
    IN = 0
    OUT = 1
    PULL_DOWN = 2

    def __init__(self, pin_id, mode=None, pull=None, value=None):
        self.pin_id = pin_id
        self.mode = mode
        self.pull = pull
        self._value = 0 if value is None else int(value)

    def init(self, mode, pull=None, value=None):
        self.mode = mode
        if pull is not None:
            self.pull = pull
        if value is not None:
            self._value = int(value)

    def value(self, val=None):
        if val is None:
            return self._value
        self._value = int(val)
        return self._value


class FakeUART:
    def __init__(self, *args, **kwargs):
        self.rx = bytearray()
        self.tx = bytearray()

    def any(self):
        return len(self.rx)

    def readinto(self, mv):
        n = min(len(self.rx), len(mv))
        mv[:n] = self.rx[:n]
        del self.rx[:n]
        return n

    def write(self, data):
        self.tx.extend(data)
        return len(data)


def _load_fw():
    saved = {}
    names = ["machine", "rp2", "uselect", "uasyncio", "network", "config", "expansion", "trace_capture"]
    for n in names:
        if n in sys.modules:
            saved[n] = sys.modules[n]

    machine_mod = types.ModuleType("machine")
    machine_mod.Pin = FakePin
    machine_mod.UART = FakeUART
    sys.modules["machine"] = machine_mod

    rp2_mod = types.ModuleType("rp2")
    rp2_mod.bootsel_button = lambda: 0
    sys.modules["rp2"] = rp2_mod

    uselect_mod = types.ModuleType("uselect")
    uselect_mod.POLLIN = 1
    sys.modules["uselect"] = uselect_mod

    uasyncio_mod = types.ModuleType("uasyncio")
    uasyncio_mod.Lock = asyncio.Lock
    uasyncio_mod.create_task = asyncio.create_task
    uasyncio_mod.wait_for = asyncio.wait_for

    async def _sleep_ms(_ms):
        await asyncio.sleep(0)

    uasyncio_mod.sleep_ms = _sleep_ms
    sys.modules["uasyncio"] = uasyncio_mod

    sys.modules["network"] = types.ModuleType("network")

    if not hasattr(time, "ticks_ms"):
        time.ticks_ms = lambda: int(time.monotonic() * 1000)
    if not hasattr(time, "ticks_diff"):
        time.ticks_diff = lambda a, b: a - b
    if not hasattr(time, "ticks_add"):
        time.ticks_add = lambda a, b: a + b

    for n in ("config", "expansion"):
        sp = importlib.util.spec_from_file_location(n, FW_DIR / f"{n}.py")
        m = importlib.util.module_from_spec(sp)
        sp.loader.exec_module(m)
        sys.modules[n] = m

    sp = importlib.util.spec_from_file_location("bmc_fw_main_fc", FW_DIR / "main.py")
    m = importlib.util.module_from_spec(sp)
    sp.loader.exec_module(m)
    return m, saved


def _restore(saved):
    for n in ["machine", "rp2", "uselect", "uasyncio", "network", "config", "expansion", "trace_capture"]:
        if n in saved:
            sys.modules[n] = saved[n]
        else:
            sys.modules.pop(n, None)


def _load_host():
    sp = importlib.util.spec_from_file_location("bmc_host_fc", HOST_DIR / "pico_pi5_bmc.py")
    m = importlib.util.module_from_spec(sp)
    sp.loader.exec_module(m)
    return m


class TestFCIndependentReview(unittest.TestCase):
    def setUp(self):
        self.fw, self._saved = _load_fw()
        self.host = _load_host()

    def tearDown(self):
        _restore(self._saved)

    def test_sustained_ring_wrap_exact_offsets_drops_and_clear(self):
        ring_sz = 256
        rl = self.fw.RingLog(ring_sz)
        stream = bytearray()
        dst = bytearray(128)
        mv = memoryview(dst)

        # Write 50 prime-sized chunks (50 * 73 = 3650 bytes, >14x ring capacity) with non-ASCII & markers
        for i in range(50):
            chunk = f"#{i:02d}:".encode("ascii") + bytes(((i * 17 + j) & 0xFF) for j in range(69))
            if i == 25:
                chunk = chunk[:30] + b"Kernel panic" + chunk[42:]
            rl.write(chunk)
            stream.extend(chunk)

        self.assertEqual(rl.total, len(stream))
        self.assertGreaterEqual(rl.panic_count, 1)

        # Read from offset 0 -> must report exact dropped count and exact tail bytes
        expected_oldest = len(stream) - ring_sz
        cursor = 0
        recovered = bytearray()
        total_dropped = 0
        while cursor < rl.total:
            n, nxt, dropped = rl.read_into(cursor, mv, 53)
            self.assertEqual(nxt - cursor, dropped + n)
            total_dropped += dropped
            recovered.extend(dst[:n])
            cursor = nxt

        self.assertEqual(total_dropped, expected_oldest)
        self.assertEqual(bytes(recovered), bytes(stream[-ring_sz:]))

        # Clear preserves monotonic total & reports exact drops for pre-clear cursors
        pre_clear_total = rl.total
        rl.clear()
        n, nxt, dropped = rl.read_into(pre_clear_total - 10, mv, 64)
        self.assertEqual(n, 0)
        self.assertEqual(nxt, pre_clear_total)
        self.assertEqual(dropped, 10)

    def test_defect1_recover_uart_ring_detects_counter_regression_on_pico_reboot(self):
        class RebootedPico:
            def rpc(self, req):
                if req["cmd"] == "status":
                    return {"ok": True, "uart_rx_total": 1000}
                raise AssertionError("should not issue uart_read on counter regression")

        rec = self.host.recover_uart_ring(RebootedPico(), since_offset=685824177)
        self.assertFalse(rec["ok"])
        self.assertFalse(rec["complete"])
        self.assertTrue(rec["offset_mismatch"])
        self.assertFalse(rec["data_loss_proven_zero"])
        self.assertIn("offset_regression", rec["error"])
        verdict = self.host.assess_halt_from_uart_recovery(rec, heartbeat_state="stale", network_alive=False)
        self.assertFalse(verdict["safe_to_wake"])
        self.assertEqual(verdict["action"], "hold_rpc_failure")

    def test_defect2_recover_uart_ring_reports_explicit_truncation_errors(self):
        class SlowPico:
            def rpc(self, req):
                if req["cmd"] == "status":
                    return {"ok": True, "uart_rx_total": 10000}
                s = req["since"]
                return {"ok": True, "since": s, "next": s + 64, "dropped": 0, "total": 10000, "data": "A" * 64}

        rec_chunks = self.host.recover_uart_ring(SlowPico(), since_offset=0, max_bytes=64, max_chunks=5)
        self.assertFalse(rec_chunks["ok"])
        self.assertIn("max_chunks_exceeded", rec_chunks["error"])

        rec_bytes = self.host.recover_uart_ring(SlowPico(), since_offset=0, max_bytes=64, max_chunks=50, max_total_bytes=200)
        self.assertFalse(rec_bytes["ok"])
        self.assertIn("max_total_bytes_exceeded", rec_bytes["error"])

    def test_defect3_recover_uart_ring_respects_explicit_target_offset(self):
        class GrowingPico:
            def __init__(self):
                self.total = 500

            def rpc(self, req):
                self.total += 100
                s = req["since"]
                take = min(req["max_bytes"], self.total - s)
                return {"ok": True, "since": s, "next": s + take, "dropped": 0, "total": self.total, "data": "B" * take}

        rec = self.host.recover_uart_ring(GrowingPico(), since_offset=0, target_offset=500, max_bytes=200, max_chunks=20)
        self.assertTrue(rec["ok"])
        self.assertTrue(rec["complete"])
        self.assertEqual(rec["bytes_recovered"], 500)
        self.assertEqual(rec["end_offset"], 500)
        self.assertEqual(rec["target_offset"], 500)

    def test_defect4_serialize_releases_data_before_gc_and_short_avail_steps_fast(self):
        bmc = self.fw.PicoBMC()
        bmc.log.write(b"Z" * 2048)
        resp_obj = bmc._uart_read_response(0, 2048)
        seen_len_at_gc = []
        orig_gc = self.fw.gc.collect
        orig_dumps = self.fw.json.dumps

        def spy_gc():
            seen_len_at_gc.append(len(resp_obj.get("data", "")))
            return orig_gc()

        def fail_gt_1024(obj):
            if isinstance(obj, dict) and len(obj.get("data", "")) > 1024:
                raise MemoryError("oom")
            return orig_dumps(obj)

        with mock.patch.object(self.fw.gc, "collect", side_effect=spy_gc), mock.patch.object(
            self.fw.json, "dumps", side_effect=fail_gt_1024
        ):
            out = bmc._serialize_rpc_response({"cmd": "uart_read"}, resp_obj, 42)
        self.assertEqual(seen_len_at_gc[0], 0)
        self.assertEqual(len(json.loads(out)["data"]), 1024)

        # Short available data (100 bytes) with request 2048: OOM > 64 should step straight to 64 (1 retry, not 5)
        bmc2 = self.fw.PicoBMC()
        bmc2.log.write(b"Q" * 100)
        orig_san = self.fw._sanitize_ascii_to_str
        calls = []

        def fail_gt_64(buf, mv, n):
            calls.append(n)
            if n > 64:
                raise MemoryError("oom")
            return orig_san(buf, mv, n)

        with mock.patch.object(self.fw, "_sanitize_ascii_to_str", side_effect=fail_gt_64):
            r = bmc2._uart_read_response(0, 2048)
        self.assertEqual(len(r["data"]), 64)
        self.assertEqual(calls, [100, 64])

    def test_defect5_http_handle_returns_500_json_with_id_on_memoryerror(self):
        bmc = self.fw.PicoBMC()
        bmc.log.write(b"hello\r\n")
        body = json.dumps({"cmd": "uart_read", "since": 0, "max_bytes": 2048, "id": 321}).encode("utf-8")
        lines = [
            b"POST /rpc HTTP/1.1\r\n",
            f"Content-Length: {len(body)}\r\n".encode("ascii"),
            b"\r\n",
        ]

        class FakeReader:
            def __init__(self):
                self._i = 0

            async def readline(self):
                if self._i < len(lines):
                    out = lines[self._i]
                    self._i += 1
                    return out
                return b""

            async def readexactly(self, n):
                return body[:n]

        class FakeWriter:
            def __init__(self):
                self.buf = bytearray()
                self.closed = False

            def write(self, data):
                self.buf.extend(data)

            async def drain(self):
                pass

            async def aclose(self):
                self.closed = True

        writer = FakeWriter()
        with mock.patch.object(self.fw, "_sanitize_ascii_to_str", side_effect=MemoryError("oom")):
            asyncio.run(bmc._http_handle(FakeReader(), writer))

        raw = bytes(writer.buf).decode("ascii")
        self.assertTrue(raw.startswith("HTTP/1.1 500 Internal Server Error\r\n"))
        payload = json.loads(raw.split("\r\n\r\n", 1)[1])
        self.assertFalse(payload["ok"])
        self.assertEqual(payload["id"], 321)
        self.assertIn("MemoryError", payload["error"])
        self.assertTrue(writer.closed)

    def test_defect6_oom_json_line_preserves_int_and_string_ids(self):
        p_int = json.loads(self.fw._oom_json_line(77))
        self.assertEqual(p_int["id"], 77)
        self.assertFalse(p_int["ok"])

        p_str = json.loads(self.fw._oom_json_line('req-"42"'))
        self.assertEqual(p_str["id"], 'req-"42"')
        self.assertFalse(p_str["ok"])

        p_bool = json.loads(self.fw._oom_json_line(True))
        self.assertNotIn("id", p_bool)


if __name__ == "__main__":
    unittest.main()
