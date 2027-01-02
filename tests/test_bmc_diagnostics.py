"""Host tests of GPIO directions, liveness, finite trace capture, and decoding."""
import asyncio
import copy
import json
import subprocess
import tempfile
import importlib.util
import sys
import types
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1] / "malum-bmc"


def load(folder, name):
    spec = importlib.util.spec_from_file_location(name, ROOT / folder / (name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class Pin:
    IN, OUT, PULL_DOWN = 0, 1, 2
    instances = []

    def __init__(self, gp, mode, pull=None):
        self.gp, self.val = gp, 0
        self.history = [(mode, None)]
        self.instances.append(self)

    def init(self, mode, value=None):
        self.history.append((mode, value))
        if value is not None:
            self.val = value

    def value(self):
        return self.val


class DiagnosticsTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        Pin.instances.clear()
        self.now = 0
        self.clock = types.SimpleNamespace(ticks_ms=lambda: self.now, ticks_diff=lambda a, b: a - b)
        self.cfg = types.SimpleNamespace(UART_TX_PIN=0, UART_RX_PIN=1, PWR_BTN_PIN=2, PWR_SENSE_PIN=3,
                                         EXPANSION_ENABLED=True, EXPANSION_REQUEST_ENABLED=True, WIFI_SSID="")
        with mock.patch.dict(sys.modules, {"machine": types.SimpleNamespace(Pin=Pin), "uasyncio": asyncio}):
            self.mod = load("firmware", "expansion")
        self.mod.time = self.clock

    def active(self):
        e = self.mod.Expansion(self.cfg)
        for now, v in [(0, 0), (500, 1), (1000, 0)]:
            self.now = now
            e.heartbeat.val = v
            e.sample(now)
        e.request.val = 1
        return e

    async def test_disabled_never_touches_pins(self):
        self.cfg.EXPANSION_ENABLED = False
        e = self.mod.Expansion(self.cfg)
        self.assertEqual(Pin.instances, [])
        self.assertEqual(e.status(), {"schema": 1, "enabled": False})
        self.assertFalse((await e.dispatch({"cmd": "diag_request", "confirm": True}, True))["ok"])

    async def test_pin_conflict_fails_before_claims(self):
        self.cfg.UART_TX_PIN = 4
        with self.assertRaisesRegex(ValueError, "pin_conflict"):
            self.mod.Expansion(self.cfg)
        self.assertEqual(Pin.instances, [])

    async def test_active_is_not_power_and_stale_recovers(self):
        e = self.active()
        self.assertEqual(e.status()["heartbeat"], "active")
        self.assertNotIn("pi_power_on", e.status())
        self.now += 2001
        e.sample(self.now)
        self.assertEqual(e.status()["heartbeat"], "unknown")
        for v in (1, 0):
            self.now += 500
            e.heartbeat.val = v
            e.sample(self.now)
        self.assertEqual(e.status()["heartbeat"], "active")
        for _ in range(5):
            self.now += 500
            e.sample(self.now)
        self.assertEqual(e.status()["heartbeat"], "stale")

    async def test_panic_marker_latched_and_clear_requires_local(self):
        e = self.active()
        e.panic.val = 1
        e.sample(self.now)
        e.panic.val = 0
        self.assertTrue(e.status()["panic_marker_seen"])
        self.assertFalse((await e.dispatch({"cmd": "diag_panic_clear"}))["ok"])
        self.assertFalse((await e.dispatch({"cmd": "diag_panic_clear"}, True))["panic_marker_seen"])

    async def test_request_open_drain_only_and_cancellation(self):
        e = self.active()
        self.assertFalse((await e.dispatch({"cmd": "diag_request", "confirm": True}))["ok"])
        self.assertFalse((await e.dispatch({"cmd": "diag_request"}, True))["ok"])
        self.assertEqual(e.request.history, [(Pin.IN, None)])
        with mock.patch.object(self.mod.asyncio, "sleep_ms", new=mock.AsyncMock(), create=True):
            ret = await e.dispatch({"cmd": "diag_request", "confirm": True}, True)
        self.assertTrue(ret["ok"])
        self.assertFalse(ret["target_acknowledged"])
        self.assertEqual(e.request.history[-2:], [(Pin.OUT, 0), (Pin.IN, None)])
        e.request.val = 1
        with mock.patch.object(self.mod.asyncio, "sleep_ms", new=mock.AsyncMock(side_effect=asyncio.CancelledError),
                               create=True):
            with self.assertRaises(asyncio.CancelledError):
                await e.dispatch({"cmd": "diag_request", "confirm": True}, True)
        self.assertEqual(e.request.history[-1], (Pin.IN, None))
        self.assertFalse(e.request_busy)


class Registers(dict):
    def __setitem__(self, key, value):
        super().__setitem__(key, self.get(key, 0) & ~value)


class FakeSM:
    last = None

    def __init__(self, id_, program, **kw):
        self.id, self.program, self.kw, self.on = id_, program, kw, False
        FakeSM.last = self

    def active(self, value):
        self.on = bool(value)

    def put(self, value):
        self.counter = value


class FakeDMA:
    last = None
    fail = False
    stuck = False
    stall = False
    registers = None
    ctrl = 0

    def __init__(self):
        self.closed = False
        self.on = False
        FakeDMA.last = self

    def pack_ctrl(self, **kw):
        self.kw = kw
        return 0

    def config(self, **kw):
        self.count = kw["count"] if self.stuck else 0
        self.opts = kw
        self.on = self.stuck
        if not self.stuck:
            kw["write"][:kw["count"] * 4] = bytes.fromhex("e4e4e4e4") * kw["count"]
        if self.stall:
            dict.__setitem__(self.registers, 0x50300008, 1)

    def active(self, value=None):
        if value is not None:
            self.on = bool(value)
        return self.on

    def unpack_ctrl(self, ctrl):
        return {"read_err": self.fail}

    def close(self):
        self.closed = True


class TraceTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        regs = Registers()
        FakeDMA.fail = FakeDMA.stuck = FakeDMA.stall = False
        FakeDMA.registers = regs
        rp2 = types.SimpleNamespace(PIO=types.SimpleNamespace(SHIFT_RIGHT=1, JOIN_NONE=0),
                                    asm_pio=lambda **kw: lambda f: f, StateMachine=FakeSM, DMA=FakeDMA)
        machine = types.SimpleNamespace(freq=lambda: 125000000, mem32=regs)
        with mock.patch.dict(sys.modules, {"rp2": rp2, "machine": machine, "ubinascii": __import__("binascii"),
                                          "uasyncio": asyncio}):
            self.mod = load("firmware", "trace_capture")
        self.mod.os = types.SimpleNamespace(uname=lambda: types.SimpleNamespace(machine="Pico W with RP2040"))
        self.now = 0

        async def sleep(ms):
            self.now += ms

        self.mod.time = types.SimpleNamespace(ticks_ms=lambda: self.now, ticks_add=lambda a, b: a + b,
                                              ticks_diff=lambda a, b: a - b)
        self.mod.asyncio = types.SimpleNamespace(sleep_ms=sleep, create_task=asyncio.create_task)
        self.trace = self.mod.TraceCapture(7)

    async def test_paced_dma_and_bounded_reads(self):
        res = await self.trace.capture({"words": 2048, "trigger": "a_rising"})
        self.assertTrue(res["ok"])
        self.assertEqual(res["samples"], 32768)
        self.assertEqual(FakeSM.last.counter, 32767)
        self.assertFalse(FakeSM.last.on)
        d = FakeDMA.last
        self.assertEqual(d.kw["treq_sel"], 12)
        self.assertFalse(d.kw["inc_read"])
        self.assertFalse(d.kw["bswap"])
        self.assertEqual(d.opts["count"], 2048)
        self.assertTrue(d.closed)
        chunk = self.trace.read({"capture_id": res["capture_id"], "offset_words": 2047})
        self.assertEqual(chunk["data_hex"], "e4e4e4e4")
        self.assertEqual(chunk["next_words"], 2048)
        self.assertFalse(self.trace.read({"capture_id": res["capture_id"], "max_words": 129})["ok"])
        self.assertFalse(self.trace.read({"capture_id": -1})["ok"])

    async def test_error_stall_timeout_invalidate_and_release(self):
        for state in ("fail", "stall", "stuck"):
            FakeDMA.fail = FakeDMA.stall = FakeDMA.stuck = False
            setattr(FakeDMA, state, True)
            res = await self.trace.capture({"words": 1, "timeout_ms": 100})
            self.assertFalse(res["ok"])
            self.assertFalse(self.trace.busy)
            self.assertEqual(self.trace.valid_words, 0)
            self.assertTrue(FakeDMA.last.closed)
            self.assertFalse(FakeSM.last.on)

    async def test_external_pio_claim_falls_back(self):
        def claim(id_, program, **kwargs):
            if id_ == 4:
                raise ValueError("StateMachine claimed by external resource")
            return FakeSM(id_, program, **kwargs)
        with mock.patch.object(self.mod.rp2, "StateMachine", side_effect=claim):
            res = await self.trace.capture({"words": 1})
        self.assertTrue(res["ok"])
        self.assertEqual(res["pio_sm"], 5)
        self.assertEqual(FakeDMA.last.kw["treq_sel"], 13)
        self.assertEqual(self.mod.capture_registers(5), (0x50300008, 2, 13))
        self.assertEqual(self.mod.capture_registers(0), (0x50200008, 1, 4))

    async def test_nonblocking_start_and_status(self):
        started = self.trace.start({"words": 3})
        self.assertTrue(started["ok"])
        self.assertEqual(self.trace.status(started)["state"], "pending")
        self.assertFalse(self.trace.start({"words": 3})["ok"])
        await asyncio.sleep(0)
        result = self.trace.status(started)
        self.assertEqual(result["state"], "complete")
        self.assertTrue(result["ok"])
        self.assertEqual(result["samples"], 48)

    async def test_invalid_before_hardware(self):
        prev = FakeDMA.last
        for words in (0, 2049, True, "3"):
            self.assertFalse((await self.trace.capture({"words": words}))["ok"])
        self.assertIs(FakeDMA.last, prev)


class DecodeTests(unittest.TestCase):
    def setUp(self):
        self.mod = load("host", "diagnostics")

    def packet(self, samples, trigger="immediate"):
        data = bytearray(4)
        for i, sample in enumerate(samples):
            data[i // 4] |= sample << (2 * (i % 4))
        return {"words": 1, "samples": 16, "sample_hz_nominal": 1000000,
                "encoding": "2bit-lsb-first-le32", "trigger": trigger, "data_hex": data.hex()}

    def test_qd1_pairs_both_directions(self):
        packet = self.packet([0, 1, 1, 3, 3, 2, 2, 0] + [0] * 8)
        out = self.mod.decode(packet, True)
        self.assertEqual(out["qd1"]["pairs_us_nominal"], [2, 2])
        self.assertTrue(out["qd1"]["valid"])

    def test_fetch_validates_chunks_and_writes_complete_capture(self):
        meta = {"ok": True, "capture_id": 7, "state": "complete", "words": 130, "samples": 2080,
                "sample_hz_nominal": 1000000, "trigger": "immediate", "encoding": "2bit-lsb-first-le32"}
        replies = [{"ok": True, "capture_id": 7, "state": "pending"},
                   {"ok": True, "capture_id": 7, "state": "pending"}, meta,
                   {"ok": True, "capture_id": 7, "offset_words": 0, "next_words": 128,
                    "total_words": 130, "data_hex": "00" * 512},
                   {"ok": True, "capture_id": 7, "offset_words": 128, "next_words": 130,
                    "total_words": 130, "data_hex": "00" * 8}]
        with tempfile.TemporaryDirectory() as tmp:
            args = types.SimpleNamespace(out=Path(tmp) / "result.json", words=130, trigger="immediate",
                                         wait_ms=1000)
            client = mock.Mock()
            client.rpc.side_effect = replies
            with mock.patch.object(self.mod.time, "sleep"):
                self.assertTrue(self.mod.fetch(client, args)["ok"])
            self.assertEqual(len(bytes.fromhex(json.loads(args.out.read_text())["data_hex"])), 520)
            args.out = Path(tmp) / "broken.json"
            client.rpc.side_effect = replies[:-1] + [{**replies[-1], "data_hex": "00"}]
            with mock.patch.object(self.mod.time, "sleep"):
                with self.assertRaises(ValueError):
                    self.mod.fetch(client, args)
            self.assertFalse(args.out.exists())

    def test_trigger_and_ambiguous_pairs(self):
        packet = self.packet([1] * 4 + [3] * 12, "a_rising")
        self.assertEqual(self.mod.decode(packet, True)["qd1"]["pairs_us_nominal"], [4])
        packet = self.packet([0, 3] + [3] * 14)
        self.assertFalse(self.mod.decode(packet, True)["qd1"]["valid"])
        packet["data_hex"] = "00"
        with self.assertRaises(ValueError):
            self.mod.decode(packet)


class BenchmarkGateTests(unittest.TestCase):
    def setUp(self):
        self.mod = load("host", "compare_bench")
        self.rows = []
        for i in range(20):
            run = {"ops": 120000, "errors": 0, "throttled": False, "temp_start_c": 40,
                   "temp_end_c": 50, "throughput_mb_s": 800, "p50_us": 100,
                   "p99_us": 200, "p999_us": 350}
            self.rows.append({"pair": i, "order": "AB" if i % 2 else "BA",
                              "candidate_mode": "monitor_on",
                              "control": {"kernel_sha256": "k", "ssd": "s", "workload": "w",
                                          "clock_config": "c", "benchmark_sha256": "b"},
                              "baseline": run, "candidate": copy.deepcopy(run)})

    def test_noninferiority_accepts_equal_and_rejects_regression(self):
        self.assertTrue(self.mod.compare(self.rows, nboot=200)["ok"])
        for row in self.rows:
            row["candidate"]["p999_us"] *= 1.2
        self.assertFalse(self.mod.compare(self.rows, nboot=200)["ok"])

    def test_mismatched_controls_temperature_and_short_runs_fail(self):
        for field, value in (("temp_end_c", 54), ("ops", 1000), ("errors", 1), ("throttled", True)):
            rows = copy.deepcopy(self.rows)
            rows[-1]["candidate"][field] = value
            with self.assertRaises(ValueError):
                self.mod.compare(rows, nboot=200)
        with self.assertRaises(ValueError):
            self.mod.compare(self.rows[:19], nboot=200)

    def test_cli_offline_decode_no_transport(self):
        with tempfile.TemporaryDirectory() as tmp:
            f = Path(tmp) / "trace.json"
            f.write_text(json.dumps({"words": 1, "samples": 16, "sample_hz_nominal": 1000000,
                                     "encoding": "2bit-lsb-first-le32", "trigger": "immediate",
                                     "data_hex": "00000000"}))
            result = subprocess.run([sys.executable, str(ROOT / "host/pico_pi5_bmc.py"),
                                     "diag", "decode", str(f)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)["events"], [])


class AutonomousEvolutionTests(unittest.IsolatedAsyncioTestCase):
    async def test_trace_cancel_and_pio_cleanup(self):
        regs = Registers()
        FakeDMA.fail = FakeDMA.stall = False
        FakeDMA.stuck = True
        FakeDMA.registers = regs
        removed = []

        class FakePIO:
            SHIFT_RIGHT = 1
            JOIN_NONE = 0

            def __init__(self, idx):
                self.idx = idx

            def remove_program(self, prog):
                removed.append((self.idx, prog))

        rp2 = types.SimpleNamespace(PIO=FakePIO, asm_pio=lambda **kw: lambda f: f,
                                    StateMachine=FakeSM, DMA=FakeDMA)
        machine = types.SimpleNamespace(freq=lambda: 125000000, mem32=regs)
        with mock.patch.dict(sys.modules, {"rp2": rp2, "machine": machine,
                                          "ubinascii": __import__("binascii"), "uasyncio": asyncio}):
            mod = load("firmware", "trace_capture")
        mod.os = types.SimpleNamespace(uname=lambda: types.SimpleNamespace(machine="Pico W with RP2040"))
        now = [0]

        async def sleep(ms):
            now[0] += ms
            await asyncio.sleep(0)

        mod.time = types.SimpleNamespace(ticks_ms=lambda: now[0], ticks_add=lambda a, b: a + b,
                                         ticks_diff=lambda a, b: a - b)
        mod.asyncio = types.SimpleNamespace(sleep_ms=sleep, create_task=asyncio.create_task)
        trace = mod.TraceCapture(7)
        started = trace.start({"words": 2, "timeout_ms": 5000})
        self.assertTrue(started["ok"])
        await asyncio.sleep(0)
        canc = trace.cancel({"capture_id": started["capture_id"]})
        self.assertTrue(canc["ok"])
        self.assertTrue(canc["cancelled"])
        for _ in range(10):
            await asyncio.sleep(0)
            st = trace.status(started)
            if st["state"] == "complete":
                break
        self.assertEqual(st["error"], "trace_cancelled")
        self.assertFalse(trace.busy)
        self.assertEqual(len(removed), 1)

    def test_persistent_config_rpc_id_filtering_and_preflight(self):
        bmc = load("host", "pico_pi5_bmc")
        dhcp = load("host", "pi5_dhcp_server")
        tftp = load("host", "pi5_tftp_server")

        self.assertTrue(dhcp.mac_allowed("2C-CF-67-AA-BB-CC", "2c:cf:67:aa:bb:cc"))
        self.assertFalse(dhcp.mac_allowed("2c:cf:67:00:00:01", "2c:cf:67:aa:bb:cc"))
        self.assertEqual(tftp.parse_bind_ips("192.0.2.10, 192.168.77.1", ["192.168.77.1"]),
                         ["192.0.2.10", "192.168.77.1"])

        with tempfile.TemporaryDirectory() as tmp:
            cfg_file = Path(tmp) / "bmc.json"
            bmc.save_config({"usb": "COM5", "pi_ip": "192.168.77.2", "tftp_ips": ["192.0.2.10"]}, cfg_file)
            loaded, _ = bmc.load_config(cfg_file)
            self.assertEqual(loaded["usb"], "COM5")
            self.assertEqual(loaded["tftp_ips"], ["192.0.2.10"])

            src = Path(tmp) / "k.img"
            dst = Path(tmp) / "tftp" / "kernel_2712.img"
            src.write_bytes(b"malum-kernel-test")
            staged = bmc.stage_file_verified(src, dst)
            self.assertEqual(staged["sha256"], bmc.sha256_file(src))

            # Stale USB serial reply with mismatched id is skipped cleanly.
            cli = bmc.BMCClient()
            fake_ser = mock.Mock(in_waiting=0)
            fake_ser.read.side_effect = [
                b'{"id": 999, "ok": false, "stale": true}\n',
                b'{"id": 1, "ok": true, "pong": true}\n',
            ]
            cli._ser = fake_ser
            resp = cli.rpc({"cmd": "ping"})
            self.assertTrue(resp["ok"])
            self.assertTrue(resp["pong"])

            # Boot preflight refuses when DHCP/TFTP listeners are missing.
            args = types.SimpleNamespace(
                tftp_src=None, tftp_dst=None, kernel=None, timeout=5.0, quiet=True,
                wait="MALUM-", stop_on_panic=True, log_out=None, evidence_out=None,
                poll_interval=0.0, preflight=True, force=False, timestamps=False, check_ping=False,
            )
            with mock.patch.object(bmc, "_probe_host_sockets_and_iface", return_value=([], None)):
                res = bmc.cmd_boot_test(mock.Mock(), args, cfg={"tftp_ips": ["192.0.2.10"]})
            self.assertFalse(res["ok"])
            self.assertEqual(res["exit_code"], 2)
            self.assertEqual(res["error"], "netboot_preflight_failed")

            # Passing --kernel without --tftp-dst or configured tftp_root fails explicitly.
            args_no_dst = types.SimpleNamespace(
                tftp_src=None, tftp_dst=None, kernel=str(src), timeout=5.0, quiet=True,
                wait="MALUM-", stop_on_panic=True, log_out=None, evidence_out=None,
                poll_interval=0.0, preflight=False, force=False, timestamps=False, check_ping=False,
            )
            res_no_dst = bmc.cmd_boot_test(mock.Mock(), args_no_dst, cfg={})
            self.assertFalse(res_no_dst["ok"])
            self.assertEqual(res_no_dst["exit_code"], 2)
            self.assertEqual(res_no_dst["error"], "tftp_destination_missing")

            stage, ready, issues = bmc.infer_stage(
                {"reachable": True},
                {"iface": {"up": True}, "issues": ["tftp_udp69_missing:192.0.2.10"]},
                {"rx_age_ms": None, "panic_count": 0},
                {"enabled": False},
                {"ping_ok": False},
            )
            self.assertEqual(stage, "host_netboot_down")
            self.assertFalse(ready)
            self.assertIn("tftp_udp69_missing:192.0.2.10", issues)

    def test_state_portability_and_tftp_option_safety(self):
        bmc = load("host", "pico_pi5_bmc")
        tftp = load("host", "pi5_tftp_server")

        # Windows PowerShell returning {"udp": [null]} when no listeners exist must not crash.
        fake_proc = types.SimpleNamespace(returncode=0, stdout='{"udp":[null],"iface":null}')
        with mock.patch.object(bmc.sys, "platform", "win32"), mock.patch.object(
            bmc.subprocess, "run", return_value=fake_proc
        ):
            listeners, if_info = bmc._probe_host_sockets_and_iface("Ethernet 2")
        self.assertEqual(listeners, [])
        self.assertIsNone(if_info)

        # cmd_state propagates explicit pico_error into both pico and issues.
        with mock.patch.object(bmc, "_probe_host_sockets_and_iface", return_value=([], None)):
            st = bmc.cmd_state(None, {}, include_tail=False, pico_error="COM5 busy")
        self.assertEqual(st["pico"]["error"], "COM5 busy")
        self.assertIn("pico_unreachable:COM5 busy", st["issues"])

        # Malformed TFTP options send TFTP error 8 and close the transfer socket cleanly.
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "config.txt").write_bytes(b"kernel=kernel_2712.img\n")
            fake_sock = mock.Mock()
            with mock.patch.object(tftp.socket, "socket", return_value=fake_sock):
                tftp.handle_rrq(Path(tmp), ("127.0.0.1", 55555), "config.txt", {"blksize": "notanint"})
            fake_sock.close.assert_called_once()
            sent_pkt = fake_sock.sendto.call_args[0][0]
            self.assertEqual(sent_pkt[:4], b"\x00\x05\x00\x08")
