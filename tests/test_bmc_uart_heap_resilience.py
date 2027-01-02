"""Unit, fault-injection, soak, and mpy-cross tests for BMC UART heap resilience (Task FB)."""

import asyncio
import hashlib
import importlib.util
import json
import subprocess
import sys
import tempfile
import time
import tracemalloc
import types
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[1]
FW_DIR = REPO_ROOT / "malum-bmc" / "firmware"
HOST_DIR = REPO_ROOT / "malum-bmc" / "host"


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


def _load_firmware():
    saved = {}
    stub_names = ["machine", "rp2", "uselect", "uasyncio", "network", "config", "expansion", "trace_capture"]
    for name in stub_names:
        if name in sys.modules:
            saved[name] = sys.modules[name]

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

    async def _sleep_ms(_ms):
        await asyncio.sleep(0)

    uasyncio_mod.sleep_ms = _sleep_ms
    sys.modules["uasyncio"] = uasyncio_mod

    network_mod = types.ModuleType("network")
    sys.modules["network"] = network_mod

    if not hasattr(time, "ticks_ms"):
        time.ticks_ms = lambda: int(time.monotonic() * 1000)
    if not hasattr(time, "ticks_diff"):
        time.ticks_diff = lambda a, b: a - b
    if not hasattr(time, "ticks_add"):
        time.ticks_add = lambda a, b: a + b

    cfg_spec = importlib.util.spec_from_file_location("config", FW_DIR / "config.py")
    cfg_mod = importlib.util.module_from_spec(cfg_spec)
    cfg_spec.loader.exec_module(cfg_mod)
    sys.modules["config"] = cfg_mod

    exp_spec = importlib.util.spec_from_file_location("expansion", FW_DIR / "expansion.py")
    exp_mod = importlib.util.module_from_spec(exp_spec)
    exp_spec.loader.exec_module(exp_mod)
    sys.modules["expansion"] = exp_mod

    main_spec = importlib.util.spec_from_file_location("bmc_fw_main_fb", FW_DIR / "main.py")
    main_mod = importlib.util.module_from_spec(main_spec)
    main_spec.loader.exec_module(main_mod)
    return main_mod, cfg_mod, saved


def _restore_modules(saved):
    for name in ["machine", "rp2", "uselect", "uasyncio", "network", "config", "expansion", "trace_capture"]:
        if name in saved:
            sys.modules[name] = saved[name]
        else:
            sys.modules.pop(name, None)


def _load_host_bmc():
    spec = importlib.util.spec_from_file_location("bmc_host_fb", HOST_DIR / "pico_pi5_bmc.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestFirmwareHeapResilience(unittest.TestCase):
    def setUp(self):
        self.fw, self.cfg, self._saved = _load_firmware()

    def tearDown(self):
        _restore_modules(self._saved)

    def test_ringlog_write_and_read_into_exact_offsets_and_drops(self):
        rl = self.fw.RingLog(32)
        rl.write(b"0123456789abcdef")
        rl.write(b"ABCDEFGHIJKLMNOP")
        rl.write(b"qrstuvwx")  # total=40, oldest=8
        dst = bytearray(64)
        mv = memoryview(dst)
        n, nxt, dropped = rl.read_into(0, mv, 12)
        self.assertEqual(dropped, 8)
        self.assertEqual(n, 12)
        self.assertEqual(nxt, 20)
        self.assertEqual(bytes(dst[:n]), b"89abcdefABCD")

        n2, nxt2, dropped2 = rl.read_into(nxt, mv, 64)
        self.assertEqual(dropped2, 0)
        self.assertEqual(n2, 20)
        self.assertEqual(nxt2, 40)
        self.assertEqual(bytes(dst[:n2]), b"EFGHIJKLMNOPqrstuvwx")

    def test_firmware_adaptive_halving_on_fragmented_heap_memoryerror(self):
        bmc = self.fw.PicoBMC()
        payload = b"".join(f"line-{i:04d} ok\r\n".encode("ascii") for i in range(400))
        bmc.log.write(payload)

        orig_sanitize = self.fw._sanitize_ascii_to_str

        def fragmented_sanitize(buf, mv, n):
            if n > 256:
                raise MemoryError("memory allocation failed, allocating 16384 bytes")
            return orig_sanitize(buf, mv, n)

        with mock.patch.object(self.fw, "_sanitize_ascii_to_str", side_effect=fragmented_sanitize):
            raw_out = asyncio.run(
                bmc._handle_rpc_line(json.dumps({"cmd": "uart_read", "since": 0, "max_bytes": 4096, "id": 77}))
            )
        resp = json.loads(raw_out)
        self.assertTrue(resp["ok"])
        self.assertEqual(resp["id"], 77)
        self.assertEqual(resp["since"], 0)
        self.assertEqual(resp["dropped"], 0)
        self.assertEqual(len(resp["data"]), 256)
        self.assertEqual(resp["next"], 256)
        self.assertEqual(resp["data"].encode("ascii"), payload[:256])

    def test_firmware_json_dumps_oom_retries_uart_read_only_and_preserves_id(self):
        bmc = self.fw.PicoBMC()
        payload = b"A" * 2048
        bmc.log.write(payload)

        real_dumps = json.dumps

        def fragmented_dumps(obj):
            if isinstance(obj, dict) and len(obj.get("data", "")) > 256:
                raise MemoryError("memory allocation failed, allocating 16384 bytes")
            return real_dumps(obj)

        with mock.patch.object(self.fw.json, "dumps", side_effect=fragmented_dumps):
            raw_out = asyncio.run(
                bmc._handle_rpc_line(json.dumps({"cmd": "uart_read", "since": 0, "max_bytes": 2048, "id": 91}))
            )
        resp = json.loads(raw_out)
        self.assertTrue(resp["ok"])
        self.assertEqual(resp["id"], 91)
        self.assertEqual(len(resp["data"]), 256)
        self.assertEqual(resp["next"], 256)

    def test_firmware_persistent_oom_still_echoes_request_id(self):
        bmc = self.fw.PicoBMC()
        bmc.log.write(b"hello world\r\n")

        with mock.patch.object(
            self.fw,
            "_sanitize_ascii_to_str",
            side_effect=MemoryError("memory allocation failed, allocating 16384 bytes"),
        ):
            raw_out = asyncio.run(
                bmc._handle_rpc_line(json.dumps({"cmd": "uart_read", "since": 0, "max_bytes": 4096, "id": 1256}))
            )
        resp = json.loads(raw_out)
        self.assertFalse(resp["ok"])
        self.assertEqual(resp["id"], 1256)
        self.assertIn("MemoryError", resp["error"])

    def test_firmware_power_command_never_retried_on_memoryerror(self):
        bmc = self.fw.PicoBMC()
        calls = []

        async def boom_cycle():
            calls.append("cycle")
            raise MemoryError("memory allocation failed, allocating 16384 bytes")

        bmc.pwr.power_cycle = boom_cycle
        raw_out = asyncio.run(
            bmc._handle_rpc_line(json.dumps({"cmd": "power_cycle", "id": 501}))
        )
        resp = json.loads(raw_out)
        self.assertFalse(resp["ok"])
        self.assertEqual(resp["id"], 501)
        self.assertEqual(calls, ["cycle"])

    def test_10_lead_expansion_functions_and_ids_preserved(self):
        self.cfg.EXPANSION_ENABLED = True
        self.cfg.EXPANSION_REQUEST_ENABLED = False
        self.cfg.EXPANSION_TRACE_ENABLED = False
        bmc = self.fw.PicoBMC()

        async def _check():
            r1 = await bmc.handle_command({"cmd": "diag_status", "id": 1001}, local=True)
            r2 = await bmc.handle_command({"cmd": "diag_panic_clear", "id": 1002}, local=True)
            r3 = await bmc.handle_command({"cmd": "diag_request", "confirm": True, "id": 1003}, local=True)
            r4 = await bmc.handle_command({"cmd": "status", "id": 1004}, local=True)
            return r1, r2, r3, r4

        r1, r2, r3, r4 = asyncio.run(_check())
        self.assertTrue(r1["ok"] and r1["enabled"] and r1["id"] == 1001)
        self.assertTrue(r2["ok"] and r2["id"] == 1002)
        self.assertFalse(r3["ok"])
        self.assertEqual(r3["error"], "request_not_armed")
        self.assertEqual(r3["id"], 1003)
        self.assertTrue(r4["ok"] and r4["diagnostics"]["enabled"] and r4["id"] == 1004)

    def test_peak_allocation_reduced_vs_legacy_join_path(self):
        bmc = self.fw.PicoBMC()
        bmc.log.write(b"X" * 4096)

        # Measure legacy pattern: read_since(4096) + "".join(chr(b) ... for b in raw)
        tracemalloc.start()
        raw, _, _ = bmc.log.read_since(0, 4096)
        _legacy = "".join(chr(b) if (32 <= b <= 126 or b in (9, 10, 13)) else "?" for b in raw)
        _, legacy_peak = tracemalloc.get_traced_memory()
        tracemalloc.stop()

        # Measure new pattern: pre-allocated read_into + in-place sanitize (2048 cap)
        tracemalloc.start()
        resp = bmc._uart_read_response(0, 4096)
        _, new_peak = tracemalloc.get_traced_memory()
        tracemalloc.stop()

        self.assertTrue(resp["ok"])
        self.assertEqual(len(resp["data"]), bmc._uart_read_cap)
        self.assertLess(new_peak, legacy_peak // 2)


class _SimulatedLegacyPicoRing:
    """Simulates the exact Task EV Pico v1.24 ring state with fragmented heap OOM > oom_above."""

    def __init__(self, ring_size, start_offset, payload_bytes, oom_above=512, omit_id_on_oom=True):
        self.ring_size = ring_size
        self.start_offset = start_offset
        self.payload = payload_bytes
        self.total = start_offset + len(payload_bytes)
        self.oom_above = oom_above
        self.omit_id_on_oom = omit_id_on_oom
        self.calls = []

    def rpc(self, req):
        self.calls.append(dict(req))
        cmd = req.get("cmd")
        req_id = req.get("id")
        if cmd == "status":
            resp = {"ok": True, "uart_rx_total": self.total, "panic_count": 3, "power_busy": False}
            if req_id is not None:
                resp["id"] = req_id
            return resp
        if cmd == "uart_read":
            since = int(req.get("since", 0))
            max_bytes = int(req.get("max_bytes", 4096))
            if max_bytes > self.oom_above:
                resp = {
                    "ok": False,
                    "error": "MemoryError('memory allocation failed, allocating 16384 bytes',)",
                }
                if not self.omit_id_on_oom and req_id is not None:
                    resp["id"] = req_id
                return resp
            oldest = max(self.start_offset, self.total - self.ring_size)
            dropped = 0
            eff_since = since
            if eff_since < oldest:
                dropped = oldest - eff_since
                eff_since = oldest
            avail = max(0, self.total - eff_since)
            take = min(avail, max_bytes)
            rel = eff_since - self.start_offset
            raw = self.payload[rel:rel + take]
            text = "".join(chr(b) if (32 <= b <= 126 or b in (9, 10, 13)) else "?" for b in raw)
            resp = {
                "ok": True,
                "since": since,
                "next": eff_since + take,
                "dropped": dropped,
                "total": self.total,
                "uart_rx_age_ms": 213335,
                "panic_count": 3,
                "data": text,
            }
            if req_id is not None:
                resp["id"] = req_id
            return resp
        raise AssertionError(f"unexpected cmd {cmd}")


class TestHostRecoveryAndSafety(unittest.TestCase):
    def setUp(self):
        self.host = _load_host_bmc()

    def test_recover_exact_ev_marker_685824177_zero_data_loss(self):
        """Prove full 27,812-byte ring recovery from exact marker 685824177 on fragmented Pico."""
        marker = 685824177
        target = 685851989
        expected_len = target - marker  # 27,812 bytes (< 32,768 RING_BUFFER_BYTES)

        # Build deterministic 27,812-byte shutdown stream containing NVMe + PSCI proof.
        tail_proof = (
            b"\r\n[PI5-NVME] shutdown notification complete\r\n"
            b"[MALUM-QUIESCE] done\r\n"
            b"[EL2] PSCI SYSTEM_OFF\r\n"
        )
        body_chunks = []
        i = 0
        while sum(len(c) for c in body_chunks) < expected_len - len(tail_proof):
            body_chunks.append(f"[shutdown-{i:04d}] syncing buffers and stopping services\r\n".encode("ascii"))
            i += 1
        body = b"".join(body_chunks)[: expected_len - len(tail_proof)]
        full_stream = body + tail_proof
        self.assertEqual(len(full_stream), expected_len)

        pico = _SimulatedLegacyPicoRing(
            ring_size=32768,
            start_offset=marker,
            payload_bytes=full_stream,
            oom_above=512,
            omit_id_on_oom=True,
        )
        rec = self.host.recover_uart_ring(pico, since_offset=marker, max_bytes=4096, min_bytes=64)
        self.assertTrue(rec["ok"])
        self.assertTrue(rec["complete"])
        self.assertFalse(rec["rpc_failed"])
        self.assertFalse(rec["offset_mismatch"])
        self.assertEqual(rec["start_offset"], 685824177)
        self.assertEqual(rec["end_offset"], 685851989)
        self.assertEqual(rec["bytes_recovered"], 27812)
        self.assertEqual(rec["dropped_bytes"], 0)
        self.assertTrue(rec["data_loss_proven_zero"])
        self.assertGreaterEqual(rec["memory_error_retries"], 3)  # 4096->2048->1024->512
        self.assertEqual(
            hashlib.sha256(rec["data"].encode("ascii")).hexdigest(),
            hashlib.sha256(full_stream).hexdigest(),
        )
        # Ensure zero power commands were ever issued during recovery
        self.assertFalse(any(c["cmd"].startswith("power_") for c in pico.calls))

        verdict = self.host.assess_halt_from_uart_recovery(rec, heartbeat_state="stale", network_alive=False)
        self.assertTrue(verdict["halt_verified"])
        self.assertTrue(verdict["safe_to_wake"])
        self.assertEqual(verdict["action"], "wake_press_250ms")

    def test_no_fake_halt_on_persistent_rpc_memoryerror(self):
        marker = 685824177
        pico = _SimulatedLegacyPicoRing(
            ring_size=32768,
            start_offset=marker,
            payload_bytes=b"[PI5-NVME] shutdown notification complete\r\n[EL2] PSCI SYSTEM_OFF\r\n",
            oom_above=0,  # Every uart_read fails even at min_bytes=64
        )
        rec = self.host.recover_uart_ring(pico, since_offset=marker, max_bytes=1024, min_bytes=64)
        self.assertFalse(rec["ok"])
        self.assertFalse(rec["complete"])
        self.assertTrue(rec["rpc_failed"])
        self.assertFalse(rec["data_loss_proven_zero"])
        self.assertIn("MemoryError", rec["error"])

        verdict = self.host.assess_halt_from_uart_recovery(rec, heartbeat_state="stale", network_alive=False)
        self.assertFalse(verdict["halt_verified"])
        self.assertFalse(verdict["safe_to_wake"])
        self.assertEqual(verdict["action"], "hold_rpc_failure")

    def test_no_ambiguous_power_wake_on_zero_or_partial_unread_data(self):
        # Case 1: Zero unread bytes recovered
        zero_rec = {
            "ok": True,
            "complete": True,
            "rpc_failed": False,
            "bytes_recovered": 0,
            "dropped_bytes": 0,
            "data": "",
        }
        v_zero = self.host.assess_halt_from_uart_recovery(zero_rec, heartbeat_state="stale", network_alive=False)
        self.assertFalse(v_zero["halt_verified"])
        self.assertFalse(v_zero["safe_to_wake"])
        self.assertEqual(v_zero["action"], "hold_insufficient_proof")

        # Case 2: Partial / dropped unread data missing PSCI SYSTEM_OFF
        partial_rec = {
            "ok": True,
            "complete": True,
            "rpc_failed": False,
            "bytes_recovered": 512,
            "dropped_bytes": 1024,
            "data": "System going down IMMEDIATELY\r\n[PI5-NVME] shutdown notification complete\r\n",
        }
        v_partial = self.host.assess_halt_from_uart_recovery(partial_rec, heartbeat_state="stale", network_alive=False)
        self.assertFalse(v_partial["halt_verified"])
        self.assertFalse(v_partial["safe_to_wake"])
        self.assertEqual(v_partial["action"], "hold_insufficient_proof")

        # Case 3: Host still running (heartbeat active or ping/ssh alive)
        running_rec = {
            "ok": True,
            "complete": True,
            "rpc_failed": False,
            "bytes_recovered": 128,
            "dropped_bytes": 0,
            "data": "[PI5-NVME] shutdown notification complete\r\n[EL2] PSCI SYSTEM_OFF\r\n",
        }
        v_run = self.host.assess_halt_from_uart_recovery(running_rec, heartbeat_state="active", network_alive=False)
        self.assertFalse(v_run["safe_to_wake"])
        self.assertEqual(v_run["action"], "preserve_running")

    def test_offset_mismatch_blocks_wake(self):
        bad_client = mock.Mock()
        bad_client.rpc.side_effect = [
            {"ok": True, "uart_rx_total": 1000},
            {"ok": True, "since": 900, "next": 999, "dropped": 0, "total": 1000, "data": "short"},
        ]
        rec = self.host.recover_uart_ring(bad_client, since_offset=900, max_bytes=256)
        self.assertFalse(rec["ok"])
        self.assertTrue(rec["offset_mismatch"])
        verdict = self.host.assess_halt_from_uart_recovery(rec, heartbeat_state="stale", network_alive=False)
        self.assertFalse(verdict["safe_to_wake"])
        self.assertEqual(verdict["action"], "hold_rpc_failure")

    def test_uart_read_resilient_does_not_retry_non_memory_errors(self):
        client = mock.Mock()
        client.rpc.return_value = {"ok": False, "error": "unknown_cmd"}
        resp = self.host.uart_read_resilient(client, since=100, max_bytes=2048)
        self.assertFalse(resp["ok"])
        self.assertEqual(client.rpc.call_count, 1)


class TestThroughputSoakAndMpyCross(unittest.TestCase):
    def setUp(self):
        self.fw, self.cfg, self._saved = _load_firmware()
        self.host = _load_host_bmc()

    def tearDown(self):
        _restore_modules(self._saved)

    def test_throughput_soak_2mib_with_periodic_oom_spikes(self):
        """Soak 2 MiB through RingLog + firmware RPC + host adaptive reader with zero byte loss."""
        bmc = self.fw.PicoBMC()
        chunk_state = {"chunk_bytes": 2048, "clean_streak": 0, "memory_error_retries": 0}
        rpc_calls = 0

        class DirectAdapter:
            def rpc(self, req):
                nonlocal rpc_calls
                rpc_calls += 1
                # Inject periodic fragmented-heap OOM whenever chunk > 512 on every 17th call
                if req["cmd"] == "uart_read" and req.get("max_bytes", 0) > 512 and (rpc_calls % 17 == 0):
                    return {"ok": False, "error": "MemoryError('memory allocation failed, allocating 16384 bytes',)"}
                raw = asyncio.run(bmc._handle_rpc_line(json.dumps(req)))
                return json.loads(raw)

        adapter = DirectAdapter()
        total_target = 2 * 1024 * 1024  # 2 MiB
        write_block = bytes((32 + (i % 95)) for i in range(4096))
        expected_hash = hashlib.sha256()
        actual_hash = hashlib.sha256()

        written = 0
        cursor = 0
        dropped_total = 0
        t0 = time.monotonic()

        while written < total_target:
            step = min(len(write_block), total_target - written)
            part = write_block[:step]
            bmc.log.write(part)
            expected_hash.update(part)
            written += step

            while cursor < bmc.log.total:
                r = self.host.uart_read_resilient(
                    adapter,
                    cursor,
                    max_bytes=2048,
                    min_bytes=64,
                    chunk_state=chunk_state,
                )
                self.assertTrue(r["ok"], f"soak read failed at cursor={cursor}: {r}")
                dropped_total += int(r.get("dropped", 0))
                data = r.get("data", "")
                actual_hash.update(data.encode("ascii"))
                cursor = int(r["next"])

        elapsed_s = max(1e-6, time.monotonic() - t0)
        throughput_kbs = (total_target / 1024.0) / elapsed_s
        self.assertEqual(dropped_total, 0)
        self.assertEqual(cursor, total_target)
        self.assertEqual(actual_hash.hexdigest(), expected_hash.hexdigest())
        self.assertGreater(throughput_kbs, 100.0)  # Well above 115200 baud (~11.25 KiB/s)

    def test_mpy_cross_compatibility_all_firmware_modules(self):
        """Compile all firmware/*.py with mpy-cross if installed (default + armv6m RP2040)."""
        try:
            import mpy_cross
        except ImportError:
            self.skipTest("mpy_cross python package not installed in this interpreter")

        fw_files = sorted(FW_DIR.glob("*.py"))
        self.assertGreaterEqual(len(fw_files), 4)
        with tempfile.TemporaryDirectory(prefix="mpy_fb_") as td:
            td_path = Path(td)
            for arch_args in ([], ["-march=armv6m"]):
                for src in fw_files:
                    out = td_path / f"{src.stem}{'_v6m' if arch_args else ''}.mpy"
                    proc = mpy_cross.run(*arch_args, str(src), "-o", str(out), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    stdout, stderr = proc.communicate(timeout=30)
                    self.assertEqual(
                        proc.returncode,
                        0,
                        f"mpy-cross failed on {src.name} ({arch_args}): {stderr.decode(errors='ignore')}",
                    )
                    self.assertTrue(out.is_file() and out.stat().st_size > 0, f"empty .mpy for {src.name}")


if __name__ == "__main__":
    unittest.main()
