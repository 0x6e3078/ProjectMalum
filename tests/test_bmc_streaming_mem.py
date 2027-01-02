"""Streaming answer, <= 512 B allocation guard, 10,000-call soak, and OOM safety tests."""

import asyncio
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

import test_bmc_10wire_full as t10  # noqa: E402


def _make_alloc_guard(real_dumps, limit=512):
    """Wrap json.dumps so any single serialized piece > limit raises MemoryError."""
    def guarded_dumps(obj, *args, **kwargs):
        out = real_dumps(obj, *args, **kwargs)
        if len(out) > limit:
            raise MemoryError("memory allocation failed, allocating %d bytes" % len(out))
        return out

    return guarded_dumps


def _http_call_streaming(bmc, method, path, body=b"", headers=None):
    hdrs = headers or {}
    lines = [f"{method} {path} HTTP/1.1\r\n".encode("ascii")]
    if body:
        lines.append(f"Content-Length: {len(body)}\r\n".encode("ascii"))
    for k, v in hdrs.items():
        lines.append(f"{k}: {v}\r\n".encode("ascii"))
    lines.append(b"\r\n")

    class _R:
        def __init__(self):
            self.i = 0

        async def readline(self):
            if self.i < len(lines):
                out = lines[self.i]
                self.i += 1
                return out
            return b""

        async def readexactly(self, n):
            return body[:n]

    class _W:
        def __init__(self):
            self.chunks = []
            self.closed = False

        def write(self, data):
            if len(data) > 512:
                raise MemoryError("memory allocation failed, allocating %d bytes" % len(data))
            self.chunks.append(bytes(data))

        async def drain(self):
            pass

        async def aclose(self):
            self.closed = True

    w = _W()
    asyncio.run(bmc._http_handle(_R(), w))
    return b"".join(w.chunks), w.chunks


class TestBmcStreamingMemory(unittest.TestCase):
    def setUp(self):
        self.clock = t10.FakeClock()
        self.env = t10._install_stubs(self.clock)
        self.fw = self.env["main"]
        import blackbox as bb_mod
        import wifi_web as web_mod
        self.bb_mod = bb_mod
        self.web_mod = web_mod
        self.td = tempfile.TemporaryDirectory()
        self.bmc = self.fw.PicoBMC(
            blackbox_dir=self.td.name + "/bb",
            wifi_settings_path=self.td.name + "/wifi.json",
        )
        self._populate_full_state()

    def tearDown(self):
        self.td.cleanup()
        t10._teardown_stubs(self.env)

    def _populate_full_state(self):
        for s in range(5):
            base = 100000 + s * 60000
            self.bmc.timeline.begin_start(base, from_power_tap=True)
            self.bmc.timeline.note_serial(base + 500)
            self.bmc.timeline.note_heartbeat(base + 4000)
            self.bmc.timeline.note_hello("malum-2026.12.30-pi5-arm64-" + "x" * 20, base + 5000)
            for st in range(16):
                self.bmc.timeline.note_stage(st, 1000 + st * 200, base + 1000 + st * 200)
        self.bmc.link.numbers = {
            "temp_c": 51.4,
            "temp_01c": 514,
            "cpu_mhz": 2400,
            "power_mw": 6100,
            "fan_rpm": 3100,
            "free_mem_mb": 4096,
        }
        report_bytes = b'line1 "quoted" \\ path\n' * 90 + b"tail-end"
        self.bmc.link._report_buf[:len(report_bytes)] = report_bytes
        self.bmc.link._report_len = len(report_bytes)
        self.bmc.link._report_crc_ok = True

        serial_bytes = b'boot\r\n"msg" \\ \x01\x7f ok\n' * 160
        self.bmc.log.write(serial_bytes)
        for i in range(8):
            self.bmc.blackbox.reset_incident()
            self.bmc.blackbox.write_snapshot(
                500000 + i * 10000,
                "panic",
                "panicked",
                "panic_pin_high",
                self.bmc.log,
                panic_data=b"PANIC-TRACE\n" * 60,
                panic_crc_ok=True,
                stages=self.bmc.timeline.last_start()["stages"],
                numbers=self.bmc.link.numbers,
                clock_known=True,
            )

    def _run_stream_with_guard(self, req_obj, limit=512, piece_max=256):
        real_dumps = json.dumps
        guarded = _make_alloc_guard(real_dumps, limit=limit)
        pieces = []

        def emit(chunk):
            if len(chunk) > limit:
                raise MemoryError("memory allocation failed, allocating %d bytes" % len(chunk))
            self.assertLessEqual(len(chunk), piece_max)
            pieces.append(chunk)

        raw_req = real_dumps(req_obj)
        with mock.patch.object(self.fw.json, "dumps", side_effect=guarded), mock.patch.object(
            self.bb_mod.json, "dumps", side_effect=guarded
        ):
            asyncio.run(self.bmc._stream_rpc_line(raw_req, emit))
        return "".join(pieces), pieces

    def test_gc_threshold_configured_at_startup(self):
        calls = []
        with mock.patch.object(self.fw.gc, "threshold", create=True, side_effect=lambda v: calls.append(v)), \
                mock.patch.object(self.fw.gc, "mem_free", create=True, return_value=180000):
            self.fw._configure_gc()
        self.assertEqual(calls, [self.fw.GC_THRESHOLD_BYTES])

        calls.clear()
        with mock.patch.object(self.fw.gc, "threshold", create=True, side_effect=lambda v: calls.append(v)), \
                mock.patch.object(self.fw.gc, "mem_free", create=True, return_value=32000):
            self.fw._configure_gc()
        self.assertEqual(calls, [8000])

    def test_all_streaming_answers_match_byte_for_byte_under_512b_cap(self):
        # 1. status
        expected_status = json.dumps({**self.bmc.status_dict(), "id": 10})
        got_status, pieces = self._run_stream_with_guard({"cmd": "status", "id": 10})
        self.assertEqual(got_status, expected_status)
        self.assertGreater(len(got_status), 4000)
        self.assertGreater(len(pieces), 20)

        # 2. timeline
        expected_tl = json.dumps({"ok": True, "starts": self.bmc.timeline.summary(), "id": 11})
        got_tl, _ = self._run_stream_with_guard({"cmd": "timeline", "id": 11})
        self.assertEqual(got_tl, expected_tl)
        self.assertGreater(len(got_tl), 3000)

        # 3. uart_read (2048 B)
        expected_uart = json.dumps({**self.bmc._uart_read_response(0, 2048), "id": 12})
        got_uart, _ = self._run_stream_with_guard({"cmd": "uart_read", "since": 0, "max_bytes": 2048, "id": 12})
        self.assertEqual(got_uart, expected_uart)
        self.assertGreater(len(got_uart), 2000)

        # 4. blackbox_list (8 records)
        expected_bbl = json.dumps({**self.bmc.blackbox.list_records(), "id": 13})
        got_bbl, _ = self._run_stream_with_guard({"cmd": "blackbox_list", "id": 13})
        self.assertEqual(got_bbl, expected_bbl)
        self.assertGreater(len(got_bbl), 5000)

        # 5. blackbox_read (2048 B; req["id"] is both record id and RPC id)
        expected_bbr = json.dumps({**self.bmc.blackbox.read_record(rec_id=8, offset=0, max_bytes=2048), "id": 8})
        got_bbr, _ = self._run_stream_with_guard({"cmd": "blackbox_read", "offset": 0, "max_bytes": 2048, "id": 8})
        self.assertEqual(got_bbr, expected_bbr)
        self.assertGreater(len(got_bbr), 2500)

        # 6. report (2048 B text without re-pulsing twice)
        async def _fake_pulse(dur, label="report"):
            return {"ok": True, "pulse_ms_requested": dur, "request_count": 1}

        with mock.patch.object(self.bmc, "pulse_d_wire", side_effect=_fake_pulse):
            orig_clear = self.bmc.link.clear_report_text
            with mock.patch.object(self.bmc.link, "clear_report_text", side_effect=lambda: None):
                got_rep, _ = self._run_stream_with_guard({"cmd": "report", "wait_ms": 100, "id": 15})
                expected_rep = json.dumps({
                    "ok": True,
                    "pulse_ms_requested": 250,
                    "request_count": 1,
                    "report_text": self.bmc.link.get_report_text(),
                    "report_crc_ok": True,
                    "id": 15,
                })
            self.bmc.link.clear_report_text = orig_clear
        self.assertEqual(got_rep, expected_rep)
        self.assertGreater(len(got_rep), 2000)

        # 7. HTTP mobile page GET /
        expected_html = self.web_mod.render_mobile_page(self.bmc.status_dict()).encode("utf-8")
        raw_http, chunks = _http_call_streaming(self.bmc, "GET", "/")
        hdr, body = raw_http.split(b"\r\n\r\n", 1)
        self.assertIn(f"Content-Length: {len(expected_html)}".encode("ascii"), hdr)
        self.assertEqual(body, expected_html)
        self.assertTrue(all(len(c) <= 256 for c in chunks))

        # 8. HTTP GET /status
        raw_st, st_chunks = _http_call_streaming(self.bmc, "GET", "/status")
        st_hdr, st_body = raw_st.split(b"\r\n\r\n", 1)
        expected_http_st = json.dumps(self.bmc.status_dict()).encode("utf-8")
        self.assertIn(f"Content-Length: {len(expected_http_st)}".encode("ascii"), st_hdr)
        self.assertEqual(st_body, expected_http_st)
        self.assertTrue(all(len(c) <= 256 for c in st_chunks))

    def test_10000_status_calls_byte_for_byte_under_512b_cap(self):
        real_dumps = json.dumps
        guarded = _make_alloc_guard(real_dumps, limit=512)
        expected_template = real_dumps(self.bmc.status_dict())
        gc_calls = [0]
        real_collect = self.fw.gc.collect

        def fast_collect():
            gc_calls[0] += 1
            return real_collect(0)

        async def _run_10000():
            for i in range(10000):
                pieces = []

                def emit(chunk):
                    if len(chunk) > 512:
                        raise MemoryError("oom %d" % len(chunk))
                    pieces.append(chunk)

                await self.bmc._stream_rpc_line('{"cmd":"status","id":%d}' % i, emit)
                got = "".join(pieces)
                expected = expected_template[:-1] + ', "id": %d}' % i
                if got != expected:
                    self.fail(f"mismatch at iteration {i}")

        # Verify 10,000 consecutive status calls with changing request ids.
        with mock.patch.object(self.fw.json, "dumps", side_effect=guarded), mock.patch.object(
            self.fw.gc, "collect", side_effect=fast_collect
        ):
            asyncio.run(_run_10000())
        self.assertEqual(gc_calls[0], 10000)

    def test_oom_retries_once_then_returns_short_error_without_touching_pins_or_watcher(self):
        pw_pin = self.bmc.pwr._btn
        req_pin = self.bmc.expansion.request
        pw_before = (pw_pin.mode, pw_pin._value)
        req_before = (req_pin.mode, req_pin._value)

        # 1. Transient MemoryError on attempt 1 -> gc.collect() -> succeeds on attempt 2.
        calls = [0]
        orig_iter_status = self.bmc._iter_status_json

        def flaky_status(req_id=None, snap=None):
            calls[0] += 1
            if calls[0] == 1:
                yield '{"ok": true'
                raise MemoryError("transient")
            for c in orig_iter_status(req_id=req_id, snap=snap):
                yield c

        pieces = []
        with mock.patch.object(self.bmc, "_iter_status_json", side_effect=flaky_status):
            asyncio.run(self.bmc._stream_rpc_line('{"cmd":"status","id":44}', pieces.append))
        lines = [ln for ln in "".join(pieces).split("\n") if ln]
        resp = json.loads(lines[-1])
        self.assertTrue(resp["ok"])
        self.assertEqual(resp["id"], 44)
        self.assertEqual(calls[0], 2)

        # 2. Persistent MemoryError -> short JSON error, keeps running, watcher & pins untouched.
        pieces2 = []
        with mock.patch.object(self.bmc, "_iter_status_json", side_effect=MemoryError("hard oom")):
            asyncio.run(self.bmc._stream_rpc_line('{"cmd":"status","id":45}', pieces2.append))
        err = json.loads("".join(pieces2))
        self.assertFalse(err["ok"])
        self.assertEqual(err["id"], 45)
        self.assertIn("MemoryError", err["error"])

        # Pins were never touched.
        self.assertEqual((pw_pin.mode, pw_pin._value), pw_before)
        self.assertEqual((req_pin.mode, req_pin._value), req_before)

        # Watcher tick still runs cleanly and next RPC call succeeds.
        self.clock.advance(50)
        self.bmc._tick_monitor(self.clock.now)
        ok_pieces = []
        asyncio.run(self.bmc._stream_rpc_line('{"cmd":"ping","id":46}', ok_pieces.append))
        pong = json.loads("".join(ok_pieces))
        self.assertTrue(pong["ok"] and pong["pong"] and pong["id"] == 46)

        # 3. Mutating power_cycle is NEVER retried on MemoryError.
        pwr_calls = []

        async def boom_cycle():
            pwr_calls.append(1)
            raise MemoryError("oom during power")

        self.bmc.pwr.power_cycle = boom_cycle
        p_out = []
        asyncio.run(self.bmc._stream_rpc_line('{"cmd":"power_cycle","id":47}', p_out.append))
        p_err = json.loads("".join(p_out))
        self.assertFalse(p_err["ok"])
        self.assertEqual(p_err["id"], 47)
        self.assertEqual(len(pwr_calls), 1)


if __name__ == "__main__":
    unittest.main()
