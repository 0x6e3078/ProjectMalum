"""Host unit tests for malum-bmc MicroPython firmware (RingLog and Pi5PowerController)."""

import ast
import asyncio
import importlib.util
import sys
import time
import types
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
FW_DIR = REPO_ROOT / "malum-bmc" / "firmware"


class FakePin:
    IN = 0
    OUT = 1
    PULL_DOWN = 2
    instances = []

    def __init__(self, pin_id, mode=None, pull=None, value=None):
        self.pin_id = pin_id
        self.mode = mode
        self.pull = pull
        self._value = 0 if value is None else int(value)
        self.history = [("init", mode, value)]
        FakePin.instances.append(self)

    def init(self, mode, pull=None, value=None):
        self.mode = mode
        if pull is not None:
            self.pull = pull
        if value is not None:
            self._value = int(value)
        self.history.append(("reinit", mode, value))

    def value(self, val=None):
        if val is None:
            return self._value
        self._value = int(val)
        self.history.append(("value", self._value))
        return self._value


class FakeUART:
    def __init__(self, *args, **kwargs):
        self.args = args
        self.kwargs = kwargs


def _load_firmware_main():
    FakePin.instances.clear()
    saved = {}
    stub_names = ["machine", "rp2", "uselect", "uasyncio", "network", "config"]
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
    uasyncio_mod.sleep_ms_calls = []

    async def _sleep_ms(ms):
        uasyncio_mod.sleep_ms_calls.append(ms)
        await asyncio.sleep(0)

    uasyncio_mod.sleep_ms = _sleep_ms
    sys.modules["uasyncio"] = uasyncio_mod

    network_mod = types.ModuleType("network")
    sys.modules["network"] = network_mod

    if not hasattr(time, "ticks_ms"):
        time.ticks_ms = lambda: int(time.monotonic() * 1000)
    if not hasattr(time, "ticks_diff"):
        time.ticks_diff = lambda a, b: a - b

    cfg_spec = importlib.util.spec_from_file_location("config", FW_DIR / "config.py")
    cfg_mod = importlib.util.module_from_spec(cfg_spec)
    cfg_spec.loader.exec_module(cfg_mod)
    sys.modules["config"] = cfg_mod

    main_spec = importlib.util.spec_from_file_location("bmc_firmware_main", FW_DIR / "main.py")
    main_mod = importlib.util.module_from_spec(main_spec)
    main_spec.loader.exec_module(main_mod)
    return main_mod, cfg_mod, uasyncio_mod, saved


def _restore_modules(saved):
    for name in ["machine", "rp2", "uselect", "uasyncio", "network", "config"]:
        if name in saved:
            sys.modules[name] = saved[name]
        else:
            sys.modules.pop(name, None)


class TestRingLog(unittest.TestCase):
    def setUp(self):
        self.fw, self.cfg, self.uasyncio, self._saved = _load_firmware_main()

    def tearDown(self):
        _restore_modules(self._saved)

    def test_large_read_detects_early_marker(self):
        rl = self.fw.RingLog(2048)
        payload = b"boot ok\npanic(cpu 0): bad\n" + (b"x" * 512)
        rl.write(payload)
        self.assertEqual(rl.panic_count, 1)
        self.assertEqual(rl.last_panic_offset, len(b"boot ok\npanic("))

    def test_multiple_markers_in_single_write(self):
        rl = self.fw.RingLog(2048)
        payload = b"panic(a) " + b"y" * 120 + b"Debugger called: x " + b"z" * 120 + b"Kernel panic"
        rl.write(payload)
        self.assertEqual(rl.panic_count, 3)
        self.assertEqual(rl.last_panic_offset, len(payload))

    def test_straddling_marker_across_writes(self):
        rl = self.fw.RingLog(256)
        rl.write(b"abc Synchronous ")
        self.assertEqual(rl.panic_count, 0)
        rl.write(b"Exception at EL1\n")
        self.assertEqual(rl.panic_count, 1)
        self.assertEqual(rl.last_panic_offset, len(b"abc Synchronous Exception"))
        # Subsequent unrelated write must not re-trigger the carry-over
        rl.write(b"more log output\n")
        self.assertEqual(rl.panic_count, 1)

    def test_clear_preserves_monotonic_counters(self):
        rl = self.fw.RingLog(128)
        rl.write(b"hello panic(1) world")
        self.assertEqual(rl.panic_count, 1)
        prev_total = rl.total
        prev_panic_off = rl.last_panic_offset

        rl.clear()
        self.assertEqual(rl.total, prev_total)
        self.assertEqual(rl.panic_count, 1)
        self.assertEqual(rl.last_panic_offset, prev_panic_off)
        out, nxt, dropped = rl.read_since(0)
        self.assertEqual(out, b"")
        self.assertEqual(nxt, prev_total)
        self.assertEqual(dropped, prev_total)

        rl.write(b"after clear")
        out2, nxt2, dropped2 = rl.read_since(prev_total)
        self.assertEqual(out2, b"after clear")
        self.assertEqual(nxt2, prev_total + len(b"after clear"))
        self.assertEqual(dropped2, 0)

    def test_wrap_and_read_since(self):
        rl = self.fw.RingLog(16)
        rl.write(b"0123456789")
        rl.write(b"abcdefghij")
        out, nxt, dropped = rl.read_since(0)
        self.assertEqual(out, b"456789abcdefghij")
        self.assertEqual(nxt, 20)
        self.assertEqual(dropped, 4)



class TestPi5PowerController(unittest.TestCase):
    def setUp(self):
        self.fw, self.cfg, self.uasyncio, self._saved = _load_firmware_main()

    def tearDown(self):
        _restore_modules(self._saved)

    def test_pulse_open_drain_and_clamp(self):
        self.cfg.PWR_BTN_ACTIVE_HIGH_DRIVER = False
        self.cfg.PWR_SENSE_ENABLED = True
        ctl = self.fw.Pi5PowerController()
        ctl._sense._value = 1
        res = asyncio.run(ctl.pulse(10, "short"))
        self.assertTrue(res["ok"])
        self.assertEqual(res["duration_ms"], 50)  # clamped to min 50ms
        self.assertEqual(res["pi_power_on"], True)
        self.assertFalse(ctl.pressed)
        self.assertEqual(ctl._btn.mode, FakePin.IN)
        self.assertEqual(self.uasyncio.sleep_ms_calls, [50])

        res_hi = asyncio.run(ctl.pulse(99999, "long"))
        self.assertEqual(res_hi["duration_ms"], 10000)  # clamped to max 10000ms

    def test_power_on_noop_when_already_on(self):
        self.cfg.PWR_SENSE_ENABLED = True
        ctl = self.fw.Pi5PowerController()
        ctl._sense._value = 1
        res = asyncio.run(ctl.power_on())
        self.assertTrue(res["ok"])
        self.assertTrue(res.get("noop"))
        self.assertEqual(self.uasyncio.sleep_ms_calls, [])

    def test_power_on_unknown_never_presses(self):
        self.cfg.PWR_SENSE_ENABLED = False
        ctl = self.fw.Pi5PowerController()
        result = asyncio.run(ctl.power_on())
        self.assertFalse(result["ok"])
        self.assertIsNone(result["pi_power_on"])
        self.assertEqual(self.uasyncio.sleep_ms_calls, [])
        self.assertEqual(ctl._btn.history, [("init", FakePin.IN, None)])

    def test_power_on_taps_when_off(self):
        self.cfg.PWR_SENSE_ENABLED = True
        ctl = self.fw.Pi5PowerController()
        ctl._sense._value = 0
        res = asyncio.run(ctl.power_on())
        self.assertTrue(res["ok"])
        self.assertNotIn("noop", res)
        self.assertEqual(self.uasyncio.sleep_ms_calls, [self.cfg.PWR_TAP_MS, 300])

    def test_power_cycle_and_active_high_driver(self):
        self.cfg.PWR_BTN_ACTIVE_HIGH_DRIVER = True
        self.cfg.PWR_SENSE_ENABLED = False
        ctl = self.fw.Pi5PowerController()
        self.assertIsNone(ctl.sense_power_on())
        res = asyncio.run(ctl.power_cycle())
        self.assertTrue(res["ok"])
        self.assertEqual(res["action"], "power_cycle")
        self.assertIsNone(res["pi_power_on"])
        self.assertFalse(ctl.pressed)
        self.assertEqual(ctl._btn.value(), 0)
        self.assertEqual(
            self.uasyncio.sleep_ms_calls,
            [self.cfg.PWR_HARD_OFF_MS, self.cfg.PWR_CYCLE_GAP_MS, self.cfg.PWR_TAP_MS, 300],
        )

    def test_soft_and_hard_off(self):
        self.cfg.PWR_SENSE_ENABLED = True
        ctl = self.fw.Pi5PowerController()
        ctl._sense._value = 1
        res_soft = asyncio.run(ctl.power_soft_off())
        self.assertEqual(res_soft["action"], "power_soft_off")
        self.assertEqual(res_soft["duration_ms"], self.cfg.PWR_TAP_MS)
        res_hard = asyncio.run(ctl.power_hard_off())
        self.assertEqual(res_hard["action"], "power_hard_off")
        self.assertEqual(res_hard["duration_ms"], self.cfg.PWR_HARD_OFF_MS)

    def test_rpc_id_echo_rx_age_and_nonblocking_power_job(self):
        self.cfg.PWR_SENSE_ENABLED = False
        self.uasyncio.create_task = asyncio.create_task
        bmc = self.fw.PicoBMC()
        self.assertIsNone(bmc.status_dict()["uart_rx_age_ms"])
        bmc.log.write(b"hello")
        self.assertIsNotNone(bmc.status_dict()["uart_rx_age_ms"])

        async def _exercise():
            r_ping = await bmc.handle_command({"cmd": "ping", "id": 42}, local=True)
            self.assertEqual(r_ping["id"], 42)
            self.assertTrue(r_ping["ok"])

            started = await bmc.handle_command({"cmd": "power_start", "action": "cycle", "id": 43}, local=True)
            self.assertEqual(started["id"], 43)
            self.assertTrue(started["ok"])
            self.assertEqual(started["state"], "pending")
            busy = await bmc.handle_command({"cmd": "power_start", "action": "cycle", "id": 44}, local=True)
            self.assertFalse(busy["ok"])
            self.assertEqual(busy["error"], "power_busy")

            for _ in range(20):
                await asyncio.sleep(0)
                st = await bmc.handle_command({"cmd": "power_status", "job_id": started["job_id"], "id": 45}, local=True)
                if st["state"] == "complete":
                    break
            self.assertEqual(st["id"], 45)
            self.assertEqual(st["state"], "complete")
            self.assertTrue(st["ok"])
            self.assertEqual(st["action"], "power_cycle")

        asyncio.run(_exercise())


class TestMicroPythonCompatibility(unittest.TestCase):
    """Guard malum-bmc/firmware/*.py against CPython-only syntax that breaks MicroPython 1.24."""

    def test_firmware_avoids_cpython_only_syntax(self):
        fw_files = sorted(FW_DIR.glob("*.py"))
        self.assertGreater(len(fw_files), 0)
        violations = []
        for path in fw_files:
            src = path.read_text(encoding="utf-8")
            compile(src, str(path), "exec")
            tree = ast.parse(src, filename=str(path))
            for node in ast.walk(tree):
                if isinstance(node, ast.Dict) and any(k is None for k in node.keys):
                    violations.append(f"{path.name}:{node.lineno}: dict unpacking {{**d}}")
                elif isinstance(node, (ast.List, ast.Tuple, ast.Set)) and any(
                    isinstance(elt, ast.Starred) for elt in node.elts
                ):
                    violations.append(f"{path.name}:{node.lineno}: starred literal unpacking")
                elif hasattr(ast, "Match") and isinstance(node, ast.Match):
                    violations.append(f"{path.name}:{node.lineno}: match/case statement")
                elif hasattr(ast, "TryStar") and isinstance(node, ast.TryStar):
                    violations.append(f"{path.name}:{node.lineno}: except* group")
                elif hasattr(ast, "TypeAlias") and isinstance(node, ast.TypeAlias):
                    violations.append(f"{path.name}:{node.lineno}: PEP 695 type alias")
                elif isinstance(node, ast.arguments) and getattr(node, "posonlyargs", None):
                    violations.append(f"{path.name}: positional-only parameter '/'")
                elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)) and getattr(
                    node, "type_params", None
                ):
                    violations.append(f"{path.name}:{node.lineno}: PEP 695 type parameters")
                elif isinstance(node, ast.ImportFrom) and node.module == "__future__":
                    violations.append(f"{path.name}:{node.lineno}: __future__ import")
                elif isinstance(node, ast.Attribute) and node.attr in ("removeprefix", "removesuffix"):
                    violations.append(f"{path.name}:{node.lineno}: CPython-only str.{node.attr}")
        self.assertEqual(violations, [], "\n".join(violations))


if __name__ == "__main__":
    unittest.main()
