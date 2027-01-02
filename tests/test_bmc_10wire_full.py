"""Comprehensive host-side unit tests for the 10-wire malum-bmc firmware and host CLI.

Uses stand-ins for machine, rp2, network, uselect, and uasyncio — never touches COM6 or real hardware.
"""

import asyncio
import importlib.util
import json
import os
import struct
import sys
import tempfile
import time
import types
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parents[1]
FW_DIR = REPO_ROOT / "malum-bmc" / "firmware"
HOST_DIR = REPO_ROOT / "malum-bmc" / "host"

if str(FW_DIR) not in sys.path:
    sys.path.insert(0, str(FW_DIR))
if str(HOST_DIR) not in sys.path:
    sys.path.insert(0, str(HOST_DIR))


def _crc16_ccitt_false(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if (crc & 0x8000) else ((crc << 1) & 0xFFFF)
    return crc


def _build_link_frame(ftype, seq, payload):
    body = struct.pack("<BBH", ftype, seq, len(payload)) + payload
    crc = _crc16_ccitt_false(body)
    return b"\xa5\x5a" + body + struct.pack("<H", crc)


def _build_wol_packet(mac_hex):
    raw = bytes.fromhex(mac_hex.replace(":", "").replace("-", ""))
    return b"\xff" * 6 + raw * 16


class FakeMem32(dict):
    def __getitem__(self, key):
        return super().get(key, 0)

    def __setitem__(self, key, value):
        if key in (0x50200008, 0x50300008):
            # RP2040 PIO FDEBUG is Write-1-to-Clear.
            super().__setitem__(key, self.get(key, 0) & ~int(value))
        else:
            super().__setitem__(key, int(value))


class FakePin:
    IN = 0
    OUT = 1
    PULL_DOWN = 2
    PULL_UP = 3
    by_id = {}

    def __init__(self, pin_id, mode=None, pull=None, value=None):
        self.pin_id = pin_id
        self.mode = mode
        self.pull = pull
        self._value = 0 if value is None else int(value)
        self.history = [("init", mode, pull, value)]
        FakePin.by_id[pin_id] = self

    def init(self, mode, pull=None, value=None):
        self.mode = mode
        if pull is not None:
            self.pull = pull
        if value is not None:
            self._value = int(value)
        self.history.append(("reinit", mode, pull, value))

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
        self.rx = bytearray()
        self.tx = bytearray()

    def any(self):
        return len(self.rx)

    def readinto(self, mv):
        n = min(len(mv), len(self.rx))
        mv[:n] = self.rx[:n]
        del self.rx[:n]
        return n

    def write(self, data):
        self.tx.extend(data)
        return len(data)


class FakeSM:
    def __init__(self, sm_id, prog, freq=None, in_base=None, jmp_pin=None):
        self.sm_id = sm_id
        self.prog = prog
        self.freq = freq
        self.in_base = in_base
        self.is_active = False
        self.restarts = 0

    def active(self, v=None):
        if v is None:
            return self.is_active
        self.is_active = bool(v)

    def restart(self):
        self.restarts += 1

    def put(self, val):
        pass

    def exec(self, instr):
        pass

    def rx_fifo(self):
        return 0


class FakeDMA:
    instances = []

    def __init__(self):
        self.buf = None
        self.count = 0
        self._active = False
        self.closed = False
        self.ctrl = 0
        FakeDMA.instances.append(self)

    def pack_ctrl(self, **kwargs):
        return kwargs

    def unpack_ctrl(self, ctrl):
        return {}

    def config(self, read=None, write=None, count=0, ctrl=None, trigger=False):
        self.buf = write
        self.count = count
        self.ctrl = ctrl
        self._active = bool(trigger)

    def active(self, v=None):
        if v is None:
            return self._active
        self._active = bool(v)

    def close(self):
        self._active = False
        self.closed = True

    def push_bytes(self, data):
        """Simulate RP2040 DMA writing bytes from PIO RX FIFO into ring buffer."""
        start = 0x0FFFFFFF - self.count
        for i, b in enumerate(data):
            self.buf[(start + i) % len(self.buf)] = b
        n = len(data)
        self.count -= n
        return n


class FakeClock:
    def __init__(self, start=1000):
        self.now = start

    def ticks_ms(self):
        return self.now

    def advance(self, ms):
        self.now += ms


def _install_stubs(clock, claimed_sms=()):
    FakePin.by_id.clear()
    FakeDMA.instances.clear()
    saved = {}
    names = [
        "machine", "rp2", "uselect", "uasyncio", "network", "ubinascii", "uhashlib",
        "config", "power_state", "link_rx", "blackbox", "wifi_web", "updater",
        "expansion", "trace_capture", "textfilter", "bmc_fw_main_10w",
    ]
    for n in names:
        if n in sys.modules:
            saved[n] = sys.modules[n]
            sys.modules.pop(n, None)

    mem32 = FakeMem32()
    reset_calls = []

    machine_mod = types.ModuleType("machine")
    machine_mod.Pin = FakePin
    machine_mod.UART = FakeUART
    machine_mod.mem32 = mem32
    machine_mod.freq = lambda: 125000000
    machine_mod.reset = lambda: reset_calls.append(clock.now)
    sys.modules["machine"] = machine_mod

    rp2_mod = types.ModuleType("rp2")
    rp2_mod.bootsel_button = lambda: 0

    class _PIO:
        SHIFT_LEFT = 0
        SHIFT_RIGHT = 1
        JOIN_RX = 2
        JOIN_NONE = 0

        def __init__(self, idx):
            self.idx = idx

        def remove_program(self, prog):
            pass

    rp2_mod.PIO = _PIO
    rp2_mod.asm_pio = lambda **kw: (lambda fn: fn)

    def _make_sm(sm_id, prog, freq=None, in_base=None, jmp_pin=None):
        if sm_id in claimed_sms:
            raise ValueError("StateMachine claimed by external resource")
        return FakeSM(sm_id, prog, freq=freq, in_base=in_base)

    rp2_mod.StateMachine = _make_sm
    rp2_mod.DMA = FakeDMA
    sys.modules["rp2"] = rp2_mod

    uselect_mod = types.ModuleType("uselect")
    uselect_mod.POLLIN = 1
    sys.modules["uselect"] = uselect_mod

    uasyncio_mod = types.ModuleType("uasyncio")
    uasyncio_mod.Lock = asyncio.Lock
    uasyncio_mod.wait_for = asyncio.wait_for
    uasyncio_mod.create_task = asyncio.create_task
    uasyncio_mod.sleep = asyncio.sleep
    uasyncio_mod.sleep_ms_calls = []

    async def _sleep_ms(ms):
        uasyncio_mod.sleep_ms_calls.append(ms)
        clock.advance(ms)
        await asyncio.sleep(0)

    uasyncio_mod.sleep_ms = _sleep_ms
    sys.modules["uasyncio"] = uasyncio_mod

    network_mod = types.ModuleType("network")
    network_mod.STA_IF = 0
    sys.modules["network"] = network_mod

    import binascii
    import hashlib
    sys.modules["ubinascii"] = binascii
    sys.modules["uhashlib"] = hashlib

    orig_ticks = (
        getattr(time, "ticks_ms", None),
        getattr(time, "ticks_diff", None),
        getattr(time, "ticks_add", None),
        getattr(os, "uname", None),
    )
    time.ticks_ms = clock.ticks_ms
    time.ticks_diff = lambda a, b: a - b
    time.ticks_add = lambda a, b: a + b
    os.uname = lambda: types.SimpleNamespace(machine="Raspberry Pi Pico W with RP2040")

    def _load(mod_name, path):
        spec = importlib.util.spec_from_file_location(mod_name, path)
        mod = importlib.util.module_from_spec(spec)
        sys.modules[mod_name] = mod
        spec.loader.exec_module(mod)
        return mod

    cfg = _load("config", FW_DIR / "config.py")
    _load("power_state", FW_DIR / "power_state.py")
    _load("link_rx", FW_DIR / "link_rx.py")
    _load("blackbox", FW_DIR / "blackbox.py")
    _load("wifi_web", FW_DIR / "wifi_web.py")
    _load("updater", FW_DIR / "updater.py")
    _load("trace_capture", FW_DIR / "trace_capture.py")
    _load("expansion", FW_DIR / "expansion.py")
    main_mod = _load("bmc_fw_main_10w", FW_DIR / "main.py")

    env = {
        "saved": saved,
        "orig_ticks": orig_ticks,
        "mem32": mem32,
        "reset_calls": reset_calls,
        "uasyncio": uasyncio_mod,
        "cfg": cfg,
        "main": main_mod,
    }
    return env


def _teardown_stubs(env):
    for n, mod in env["saved"].items():
        sys.modules[n] = mod
    for n in [
        "machine", "rp2", "uselect", "uasyncio", "network", "ubinascii", "uhashlib",
        "config", "power_state", "link_rx", "blackbox", "wifi_web", "updater",
        "expansion", "trace_capture", "textfilter", "bmc_fw_main_10w",
    ]:
        if n not in env["saved"]:
            sys.modules.pop(n, None)
    t_ms, t_diff, t_add, u_fn = env["orig_ticks"]
    if t_ms is not None:
        time.ticks_ms = t_ms
    if t_diff is not None:
        time.ticks_diff = t_diff
    if t_add is not None:
        time.ticks_add = t_add
    if u_fn is not None:
        os.uname = u_fn
    elif hasattr(os, "uname"):
        try:
            delattr(os, "uname")
        except Exception:
            pass


class TestPowerStateAndTimeline(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock(1000)
        self.env = _install_stubs(self.clock)
        self.tmp = tempfile.TemporaryDirectory()
        self.bmc = self.env["main"].PicoBMC(
            blackbox_dir=os.path.join(self.tmp.name, "bb"),
            wifi_settings_path=os.path.join(self.tmp.name, "wifi.json"),
            state_path=os.path.join(self.tmp.name, "boot_state.json"),
        )

    def tearDown(self):
        self.tmp.cleanup()
        _teardown_stubs(self.env)

    def _set_gp1(self, level):
        if level:
            self.env["mem32"][0xD0000004] |= (1 << 1)
        else:
            self.env["mem32"][0xD0000004] &= ~(1 << 1)

    def test_gp1_pulldown_configured_without_taking_pin_from_uart(self):
        pad_gp1 = self.env["mem32"][0x4001C008]
        self.assertTrue(pad_gp1 & 0x04)   # PDE set
        self.assertFalse(pad_gp1 & 0x08)  # PUE clear
        self.assertTrue(pad_gp1 & 0x40)   # IE set

    def _beats(self, hb, count=6):
        for i in range(count):
            self.clock.advance(250)
            hb._value = 1 - hb._value
            self.bmc.refresh_pi_state(self.clock.now)

    def _quiet(self, ms, look=None):
        """Time passes without a beat while the monitor keeps looking, as its loop does."""
        look = look or self.bmc.refresh_pi_state
        for _ in range(ms // 100):
            self.clock.advance(100)
            look(self.clock.now)

    def test_all_contract_states_and_transitions(self):
        # 1. GP1 low < 1 s -> unknown
        self._set_gp1(0)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "unknown")
        self.assertEqual(ev, "gp1_low_under_1s")

        # 2. GP1 low >= 1 s without data -> off
        self.clock.advance(1100)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "off")
        self.assertEqual(ev, "gp1_low_no_data_1s")

        # 3. Power comes on (GP1 high, H never toggled) -> starting
        self._set_gp1(1)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "starting")
        self.assertEqual(ev, "gp1_high_no_heartbeat")

        # 4. H toggles -> running
        hb = self.bmc.expansion.heartbeat
        self._beats(hb)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "running")
        self.assertEqual(ev, "heartbeat_active")

        # 5. State frame sleeping light -> asleep
        self.bmc.power_state.on_state_frame(2, self.clock.now)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "asleep")
        self.assertEqual(ev, "state_frame_sleep_light")
        self.assertEqual(self.bmc.power_state.sleep_mode, "light")

        # 6. Wake from light sleep (H toggles again) -> running
        self._beats(hb)
        st, _ = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "running")

        # 7. State frame sleeping deep -> asleep (even if GP1 goes low)
        self.bmc.power_state.on_state_frame(3, self.clock.now)
        self._set_gp1(0)
        self.clock.advance(2000)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "asleep")
        self.assertEqual(ev, "state_frame_sleep_deep")
        self.assertEqual(self.bmc.power_state.sleep_mode, "deep")

        # 8. Running (with hello frame) -> H stops > 5 s with GP1 high, no sleep/shutdown -> frozen
        self._set_gp1(1)
        self.bmc.power_state.on_hello_frame(self.clock.now)
        self._beats(hb)
        self.assertEqual(self.bmc.power_state.pi_state, "running")
        self._quiet(5100)
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "frozen")
        self.assertEqual(ev, "heartbeat_stopped_5s_gp1_high")

        # 9. Panic pin P high -> panicked
        self.bmc.expansion.panic._value = 1
        st, ev = self.bmc.refresh_pi_state(self.clock.now)
        self.assertEqual(st, "panicked")
        self.assertEqual(ev, "panic_pin_high")

    def test_power_on_never_taps_when_running_or_asleep_or_unknown(self):
        # Unknown -> refused, no tap
        self._set_gp1(0)
        res = asyncio.run(self.bmc.pwr.power_on())
        self.assertFalse(res["ok"])
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        # Running -> noop, no tap
        self._set_gp1(1)
        hb = self.bmc.expansion.heartbeat
        hb._value = 0
        self.bmc.refresh_pi_state(self.clock.now)
        hb._value = 1
        self.bmc.refresh_pi_state(self.clock.now)
        hb._value = 0
        self.bmc.refresh_pi_state(self.clock.now)
        res = asyncio.run(self.bmc.pwr.power_on())
        self.assertTrue(res["ok"] and res.get("noop"))
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        # Asleep (light and deep) -> noop, no tap
        self.bmc.power_state.on_state_frame(2, self.clock.now)
        res = asyncio.run(self.bmc.pwr.power_on())
        self.assertTrue(res["ok"] and res.get("noop"))
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        self.bmc.power_state.on_state_frame(3, self.clock.now)
        res = asyncio.run(self.bmc.pwr.power_on())
        self.assertTrue(res["ok"] and res.get("noop"))
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        # Off -> taps 250 ms
        self.bmc.power_state.on_state_frame(1, self.clock.now)
        self._set_gp1(0)
        self.clock.advance(6000)
        self.bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(1100)
        self.bmc.refresh_pi_state(self.clock.now)
        res = asyncio.run(self.bmc.pwr.power_on())
        self.assertTrue(res["ok"])
        self.assertNotIn("noop", res)
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls[0], 250)

    def test_no_wires_at_all_stays_safe(self):
        # All inputs pulled down to 0, no serial, no link frames
        self._set_gp1(0)
        self.bmc.expansion.heartbeat._value = 0
        self.bmc.expansion.panic._value = 0
        self.bmc._tick_monitor(self.clock.now)
        self.clock.advance(1500)
        self.bmc._tick_monitor(self.clock.now)
        st = self.bmc.status_dict()
        self.assertEqual(st["pi_state"], "off")
        self.assertEqual(st["blackbox"]["count"], 0)
        self.assertFalse(st["blackbox"]["pending"])

    def test_startup_timeline_keeps_last_5_starts(self):
        for i in range(7):
            self.clock.advance(100)
            self.bmc.timeline.begin_start(self.clock.now, from_power_tap=True)
            self.clock.advance(50)
            self.bmc.timeline.note_serial(self.clock.now)
            self.clock.advance(100)
            self.bmc.timeline.note_heartbeat(self.clock.now)
            self.bmc.timeline.note_stage(1, 300 + i, self.clock.now)
        starts = self.bmc.status_dict()["starts"]
        self.assertEqual(len(starts), 5)
        self.assertEqual(starts[0]["id"], 3)
        self.assertEqual(starts[-1]["id"], 7)
        self.assertEqual(starts[-1]["power_tap_ms"], 0)
        self.assertEqual(starts[-1]["first_serial_ms"], 50)
        self.assertEqual(starts[-1]["first_heartbeat_ms"], 150)
        self.assertEqual(starts[-1]["stages"][0]["stage"], 1)


class TestLinkReceiverAndTraceHandoff(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock(5000)
        # Claim SM 4 (simulating CYW43 Wi-Fi taking a PIO SM!) to prove coexistence.
        self.env = _install_stubs(self.clock, claimed_sms=(4,))
        self.tmp = tempfile.TemporaryDirectory()
        self.bmc = self.env["main"].PicoBMC(
            blackbox_dir=os.path.join(self.tmp.name, "bb"),
            wifi_settings_path=os.path.join(self.tmp.name, "wifi.json"),
            state_path=os.path.join(self.tmp.name, "boot_state.json"),
        )

    def tearDown(self):
        self.tmp.cleanup()
        _teardown_stubs(self.env)

    def test_coexists_with_claimed_pio_sm_and_parses_all_frame_types(self):
        link = self.bmc.link
        self.assertTrue(link.active)
        self.assertEqual(link.sm_id, 5)  # skipped claimed SM 4

        dma = link.dma
        # 01 hello, 02 stage, 03 state, 04 numbers, 05 panic text, 07 end of text, 99 unknown
        hello = _build_link_frame(0x01, 1, b"\x01malum-27.2.1-pi5")
        stage = _build_link_frame(0x02, 2, struct.pack("<BI", 3, 4200))
        nums = _build_link_frame(0x04, 3, struct.pack("<HHHHI", 512, 2400, 4850, 3200, 6144))
        ptxt = b"panic(cpu 0): test\n"
        import binascii
        p_crc = binascii.crc32(ptxt) & 0xFFFFFFFF
        pframe = _build_link_frame(0x05, 4, struct.pack("<I", 0) + ptxt)
        pend = _build_link_frame(0x07, 5, struct.pack("<II", len(ptxt), p_crc))
        unk = _build_link_frame(0x99, 6, b"ignored")

        dma.push_bytes(hello + stage + nums + pframe + pend + unk)
        link.poll(self.clock.now)

        self.assertEqual(link.frames_ok, 6)
        self.assertEqual(link.frames_unknown, 1)
        self.assertEqual(link.hello_build, "malum-27.2.1-pi5")
        self.assertEqual(link.numbers["temp_c"], 51.2)
        self.assertEqual(link.numbers["cpu_mhz"], 2400)
        self.assertEqual(link.numbers["power_mw"], 4850)
        self.assertEqual(link.get_panic_text(), "panic(cpu 0): test\n")
        self.assertTrue(link._panic_crc_ok)

    def test_half_frames_pause_timeout_bad_crc_noise_and_flood(self):
        link = self.bmc.link
        f1 = _build_link_frame(0x03, 1, b"\x01")
        # Cut frame in half across two polls within 5 ms -> succeeds
        link.feed_bytes(f1[:4], self.clock.now)
        self.clock.advance(3)
        link.feed_bytes(f1[4:], self.clock.now)
        self.assertEqual(link.frames_ok, 1)

        # Half a frame and then nothing for more than 30 ms -> timed out, next valid frame parses cleanly
        link.feed_bytes(f1[:4], self.clock.now)
        for _ in range(3):
            self.clock.advance(20)
            link.poll(self.clock.now)
        link.feed_bytes(f1, self.clock.now)
        self.assertEqual(link.frames_timeout, 1)
        self.assertEqual(link.frames_ok, 2)

        # Wrong CRC -> counted and rejected
        bad = bytearray(f1)
        bad[-1] ^= 0xFF
        link.feed_bytes(bytes(bad), self.clock.now)
        self.assertEqual(link.frames_bad_crc, 1)

        # Noise including stray 0xA5 0x5A with bad length (>256) followed by valid frame
        noise = b"\x00\xff\xa5\xa5\x5a\x01\x00\x05\x02" + bytes(range(32)) + f1
        link.feed_bytes(noise, self.clock.now)
        self.assertEqual(link.frames_bad_len, 1)
        self.assertEqual(link.frames_ok, 3)

        # Flood of 300 frames
        flood = b"".join(_build_link_frame(0x03, i & 0xFF, b"\x01") for i in range(300))
        link.feed_bytes(flood, self.clock.now)
        self.assertEqual(link.frames_ok, 303)

    def test_long_crash_log_arrives_whole_through_the_ring(self):
        """4 KB in frames, looked at every 20 ms and once only after 60 ms: more than twice around the ring."""
        import binascii
        link = self.bmc.link
        dma = link.dma
        text = bytes((32 + i % 90) for i in range(4096))
        wire = b""
        for seq, off in enumerate(range(0, len(text), 252)):
            wire += _build_link_frame(0x05, seq, struct.pack("<I", off) + text[off:off + 252])
        wire += _build_link_frame(0x07, 99, struct.pack("<II", len(text), binascii.crc32(text) & 0xFFFFFFFF))
        pos = 0
        looks = 0
        while pos < len(wire):
            wait = 60 if looks == 3 else 20
            self.clock.advance(wait)
            dma.push_bytes(wire[pos:pos + wait * 25])
            pos += wait * 25
            link.poll(self.clock.now)
            looks += 1
        self.assertEqual((link.frames_bad_crc, link.frames_timeout, link.overruns), (0, 0, 0))
        self.assertEqual(link.get_panic_text().encode(), text)
        self.assertTrue(link._panic_crc_ok)

    def test_too_late_for_the_ring_is_counted_and_recovers(self):
        link = self.bmc.link
        link.dma.push_bytes(b"\xa5\x5a" * 1500)
        link.poll(self.clock.now)
        self.assertEqual(link.overruns, 1)
        link.dma.push_bytes(_build_link_frame(0x03, 1, b"\x01"))
        link.poll(self.clock.now)
        self.assertEqual(link.frames_ok, 1)

    def test_unknown_numbers_stay_unknown(self):
        link = self.bmc.link
        link.feed_bytes(_build_link_frame(0x04, 1, struct.pack("<HHHHI", 0xFFFF, 0, 0xFFFF, 0, 0)), self.clock.now)
        self.assertIsNone(link.numbers["temp_c"])
        self.assertIsNone(link.numbers["free_mem_mb"])

    def test_full_flash_is_not_tried_for_ever(self):
        box = self.bmc.blackbox
        self.assertIsNotNone(box)
        box.arm("panic", 0)
        box.base_dir = "/no/such/place"
        for i in range(3):
            self.assertTrue(box.should_write_now(100000 * (i + 1), 5000))
            with self.assertRaises(Exception):
                box.write_snapshot(100000 * (i + 1), "panic", "panicked", "p", self.bmc.log)
        self.assertFalse(box.should_write_now(900000, 5000))
        self.assertEqual(box.write_errors, 3)

    def test_crash_text_is_saved_in_pieces_and_read_back(self):
        text = ("panic(cpu 1): \u00e9 test " * 200).encode()[:4000]
        box = self.bmc.blackbox
        self.bmc.log.write(b"last serial line\n")
        box.arm("panic", 1000)
        meta = box.write_snapshot(4000, "panic", "panicked", "p", self.bmc.log, panic_data=memoryview(text), panic_crc_ok=True)
        self.assertEqual(meta["panic_bytes"], 4000)
        got = b""
        while True:
            r = box.read_record(meta["id"], offset=len(got), max_bytes=1024)
            self.assertTrue(r["ok"])
            got += r["serial_chunk"].encode("latin1")
            if r["eof"]:
                break
        self.assertEqual(got[meta["serial_bytes"]:], text)
        self.assertTrue(got[:meta["serial_bytes"]].endswith(b"last serial line\n"))
        self.assertEqual(box.list_records()["records"][-1]["panic_text_len"], 4000)

    def test_trace_capture_borrows_gp7_gp8_and_returns_to_link(self):
        link = self.bmc.link
        self.assertTrue(link.active)
        trace = self.bmc.expansion.trace
        self.assertIsNotNone(trace)
        self.assertIsNone(trace.buf)  # lazy 8 KB allocation saves idle RAM

        # Run a quick immediate trace capture; FakeDMA completes when active becomes False
        orig_config = FakeDMA.config

        def _instant_dma_config(dma_self, **kw):
            orig_config(dma_self, **kw)
            dma_self.count = 0
            dma_self._active = False

        with mock.patch.object(FakeDMA, "config", _instant_dma_config):
            res = asyncio.run(trace.capture({"words": 16, "trigger": "immediate", "timeout_ms": 500}))
        self.assertTrue(res["ok"])
        # Link receiver was automatically resumed after trace finished!
        self.assertTrue(link.active)
        self.assertFalse(link.paused)


class TestBlackBoxAndAutoRestart(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock(10000)
        self.env = _install_stubs(self.clock)
        self.tmp = tempfile.TemporaryDirectory()
        self.bb_dir = os.path.join(self.tmp.name, "bb")
        self.bmc = self.env["main"].PicoBMC(
            blackbox_dir=self.bb_dir,
            wifi_settings_path=os.path.join(self.tmp.name, "wifi.json"),
            state_path=os.path.join(self.tmp.name, "boot_state.json"),
        )
        self.env["mem32"][0xD0000004] |= (1 << 1)  # GP1 high

    def tearDown(self):
        self.tmp.cleanup()
        _teardown_stubs(self.env)

    def test_blackbox_delayed_write_ring8_and_power_loss_recovery(self):
        # Normal running never writes flash
        self.bmc.log.write(b"normal boot log\n")
        self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 0)

        # Trigger panic pin -> armed, but serial just arrived (0 ms silent) -> must NOT write yet
        self.bmc.expansion.panic._value = 1
        self.bmc._tick_monitor(self.clock.now)
        self.assertTrue(self.bmc.blackbox.is_pending())
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 0)

        # Keep serial busy for 19 s -> still must NOT write
        for _ in range(19):
            self.clock.advance(1000)
            self.bmc.log.write(b"trace line\n")
            self.bmc._tick_monitor(self.clock.now)
        self.assertEqual(self.bmc.blackbox.list_records()["count"], 0)

        # At 20 s after panic -> writes even if serial wasn't silent for 2 s
        self.clock.advance(1000)
        self.bmc._tick_monitor(self.clock.now)
        lst = self.bmc.blackbox.list_records()
        self.assertEqual(lst["count"], 1)

        # Simulate power loss mid-write by dropping a stale .tmp_000099 file
        Path(self.bb_dir, ".tmp_000099").write_bytes(b"corrupt partial write")
        bb2 = sys.modules["blackbox"].BlackBox(base_dir=self.bb_dir)
        self.assertEqual(bb2.list_records()["count"], 1)
        self.assertFalse(Path(self.bb_dir, ".tmp_000099").exists())

        # Write 10 records total -> only last 8 kept
        for _ in range(10):
            bb2.write_snapshot(self.clock.now, "panic", "panicked", "panic_pin_high", self.bmc.log)
        recs = bb2.list_records()["records"]
        self.assertEqual(len(recs), 8)
        self.assertEqual(recs[-1]["id"], 11)
        self.assertEqual(recs[0]["id"], 4)

        # Read and clear via RPC
        rd = asyncio.run(self.bmc.handle_command({"cmd": "blackbox_read", "id": 11}, local=True))
        self.assertTrue(rd["ok"])
        self.assertIn("normal boot log", rd["serial_chunk"])
        clr = asyncio.run(self.bmc.handle_command({"cmd": "blackbox_clear"}, local=True))
        self.assertTrue(clr["ok"] and clr["deleted"] == 8)

    def test_auto_restart_rules(self):
        # OFF by default
        self.assertFalse(self.bmc.auto_restart.enabled)
        # Switching requires explicit bool
        bad = asyncio.run(self.bmc.handle_command({"cmd": "auto_restart_set"}, local=True))
        self.assertFalse(bad["ok"])
        ok = asyncio.run(self.bmc.handle_command({"cmd": "auto_restart_set", "enabled": True, "wait_ms": 5000}, local=True))
        self.assertTrue(ok["ok"] and ok["enabled"])

        # Never restarts while sleep was announced
        self.assertFalse(self.bmc.auto_restart.check(self.clock.now, "frozen", 2, True))
        self.assertFalse(self.bmc.auto_restart.check(self.clock.now, "frozen", 3, True))

        # Never restarts before blackbox is written
        self.assertFalse(self.bmc.auto_restart.check(self.clock.now, "panicked", None, False))
        self.clock.advance(6000)
        self.assertFalse(self.bmc.auto_restart.check(self.clock.now, "panicked", None, False))

        # Once blackbox is written and wait_ms elapsed -> allowed, max 3 per hour
        for _ in range(3):
            self.bmc.auto_restart.reset_incident()
            self.bmc.auto_restart.check(self.clock.now, "panicked", None, True)
            self.clock.advance(5000)
            self.assertTrue(self.bmc.auto_restart.check(self.clock.now, "panicked", None, True))
            self.bmc.auto_restart.record_restart(self.clock.now)
        # 4th within same hour -> blocked!
        self.bmc.auto_restart.reset_incident()
        self.bmc.auto_restart.check(self.clock.now, "panicked", None, True)
        self.clock.advance(5000)
        self.assertFalse(self.bmc.auto_restart.check(self.clock.now, "panicked", None, True))


class TestWiFiWoLAndHTTPAuth(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock(20000)
        self.env = _install_stubs(self.clock)
        self.tmp = tempfile.TemporaryDirectory()
        self.bmc = self.env["main"].PicoBMC(
            blackbox_dir=os.path.join(self.tmp.name, "bb"),
            wifi_settings_path=os.path.join(self.tmp.name, "wifi.json"),
            state_path=os.path.join(self.tmp.name, "boot_state.json"),
        )
        self.mac = "2c:cf:67:aa:bb:cc"
        self.secret_pw = "SuperSecretWiFiPass99!"
        res = asyncio.run(self.bmc.handle_command({
            "cmd": "wifi_set",
            "ssid": "BenchNet",
            "password": self.secret_pw,
            "wol_macs": [self.mac],
        }, local=True))
        self.assertTrue(res["ok"])
        self.token = res["token"]

    def tearDown(self):
        self.tmp.cleanup()
        _teardown_stubs(self.env)

    def _http_call(self, method, path, headers=None, body=b""):
        hdrs = headers or {}
        raw_req = f"{method} {path} HTTP/1.1\r\nContent-Length: {len(body)}\r\n"
        for k, v in hdrs.items():
            raw_req += f"{k}: {v}\r\n"
        raw_req += "\r\n"
        lines = raw_req.encode("latin1").splitlines(keepends=True)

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
                self.buf = bytearray()

            def write(self, data):
                self.buf.extend(data)

            async def drain(self):
                pass

            async def aclose(self):
                pass

        w = _W()
        asyncio.run(self.bmc._http_handle(_R(), w))
        return w.buf.decode("utf-8", errors="ignore")

    def test_mobile_page_readonly_no_secret_leak_and_token_auth(self):
        # GET / works without token and never leaks password or token
        page = self._http_call("GET", "/")
        self.assertTrue(page.startswith("HTTP/1.1 200 OK"))
        self.assertIn("Pi 5 BMC", page)
        self.assertNotIn(self.secret_pw, page)
        self.assertNotIn(self.token, page)

        # status & wifi_status never leak password or token
        st_json = json.dumps(self.bmc.status_dict())
        self.assertNotIn(self.secret_pw, st_json)
        self.assertNotIn(self.token, st_json)

        # Mutating POST without token -> 401
        r401 = self._http_call("POST", "/power/off")
        self.assertTrue(r401.startswith("HTTP/1.1 401 Unauthorized"))

        # Mutating POST with wrong token -> 401
        r401_bad = self._http_call("POST", "/power/off", headers={"X-API-Token": "0" * 32})
        self.assertTrue(r401_bad.startswith("HTTP/1.1 401 Unauthorized"))

        # Mutating POST with correct token -> 200
        r200 = self._http_call("POST", "/power/off", headers={"X-API-Token": self.token})
        self.assertTrue(r200.startswith("HTTP/1.1 200 OK"))
        self.assertNotIn(self.token, r200)

    def test_wol_magic_packet_in_every_state(self):
        wm = self.bmc._get_wifi()
        pkt = _build_wol_packet(self.mac)
        mem32 = self.env["mem32"]

        # 1. Off -> 250 ms tap on PW
        mem32[0xD0000004] &= ~(1 << 1)
        self.bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(1200)
        self.bmc.refresh_pi_state(self.clock.now)
        r = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r["action"], "pw_tap_250ms")

        # 2. Deep sleep -> 250 ms tap on PW (after 30 s WoL cooldown)
        self.clock.advance(31000)
        self.bmc.power_state.on_state_frame(3, self.clock.now)
        r = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r["action"], "pw_tap_250ms")

        # 3. Light sleep -> D low 200 ms (open-drain, never driven high!)
        self.clock.advance(31000)
        self.bmc.power_state.on_state_frame(2, self.clock.now)
        self.env["uasyncio"].sleep_ms_calls.clear()
        r = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r["action"], "d_low_200ms")
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [200])
        d_pin = self.bmc.expansion.request
        self.assertEqual(d_pin.mode, FakePin.IN)
        for ev in d_pin.history:
            if ev[0] == "reinit" and ev[1] == FakePin.OUT:
                self.assertEqual(ev[3], 0)

        # 4. Running -> do nothing
        self.clock.advance(31000)
        mem32[0xD0000004] |= (1 << 1)
        hb = self.bmc.expansion.heartbeat
        for _ in range(7):
            self.clock.advance(250)
            hb._value = 1 - hb._value
            self.bmc.refresh_pi_state(self.clock.now)
        self.env["uasyncio"].sleep_ms_calls.clear()
        r = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r["action"], "ignored")
        self.assertEqual(self.env["uasyncio"].sleep_ms_calls, [])

        # 5. Starting -> do nothing
        self.bmc.power_state._reset_power_off()
        mem32[0xD0000004] |= (1 << 1)
        self.bmc.refresh_pi_state(self.clock.now)
        r = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r["action"], "ignored")
        self.assertEqual(r["pi_state"], "starting")

        # 6. Unknown -> do nothing
        mem32[0xD0000004] &= ~(1 << 1)
        self.bmc.power_state._gp1_low_since_ms = self.clock.now
        self.bmc.refresh_pi_state(self.clock.now)
        r = asyncio.run(wm.handle_wol_packet(pkt))
        self.assertEqual(r["action"], "ignored")
        self.assertEqual(r["pi_state"], "unknown")

    def test_first_wifi_set_works_without_restarting_the_pico(self):
        main = self.env["main"]
        bmc = main.PicoBMC(
            blackbox_dir=os.path.join(self.tmp.name, "bb2"),
            wifi_settings_path=os.path.join(self.tmp.name, "wifi-new.json"),
            state_path=os.path.join(self.tmp.name, "boot_state2.json"),
        )
        started, sleeps = [], []

        class FakeWifi:
            async def run(self):
                started.append(True)

        async def fake_sleep(ms):
            sleeps.append(ms)
            if len(sleeps) == 3:
                Path(bmc._wifi_settings_path).write_text("{}", encoding="utf-8")
            if len(sleeps) > 10:
                raise AssertionError("Wi-Fi never started")

        bmc._get_wifi = FakeWifi
        with mock.patch.object(main.asyncio, "sleep_ms", fake_sleep), mock.patch.object(
            main.config, "WIFI_SSID", ""
        ):
            asyncio.run(bmc.wifi_task())
        self.assertEqual(started, [True])
        self.assertEqual(len(sleeps), 3)


class TestSafeUpdatesAndSafetyInvariants(unittest.TestCase):
    def setUp(self):
        self.clock = FakeClock(30000)
        self.env = _install_stubs(self.clock)
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()
        _teardown_stubs(self.env)

    def test_update_that_crashes_at_once_rolls_back_and_gp2_gp5_stay_hiz(self):
        import boot_loader
        root = Path(self.tmp.name)
        (root / "slot_a").mkdir()
        (root / "slot_b").mkdir()
        state_path = str(root / "boot_state.json")

        # slot_a is good fallback, slot_b crashes immediately on import
        (root / "slot_a" / "main.py").write_text(
            "RAN = []\ndef run_app(is_pending=False, state_path=''): RAN.append(('slot_a', is_pending))\n",
            encoding="utf-8",
        )
        (root / "slot_b" / "main.py").write_text("raise RuntimeError('broken update')\n", encoding="utf-8")
        boot_loader.save_boot_state({
            "active": "slot_a", "pending": "slot_b", "fallback": "slot_a",
            "boot_attempts": 0, "confirmed": False,
        }, state_path)

        FakePin.by_id.clear()
        orig_path = list(sys.path)
        try:
            boot_loader.boot(root=str(root), state_path=state_path)
            st = boot_loader.load_boot_state(state_path)
            self.assertEqual(st["active"], "slot_a")
            self.assertIsNone(st["pending"])
            self.assertTrue(st["confirmed"])
            # boot_loader itself never touched GP2 or GP5
            self.assertNotIn(2, FakePin.by_id)
            self.assertNotIn(5, FakePin.by_id)
        finally:
            sys.path[:] = orig_path
            sys.modules.pop("main", None)

    def test_unconfirmed_update_rolls_back_after_90s(self):
        import boot_loader
        state_path = os.path.join(self.tmp.name, "boot_state.json")
        boot_loader.save_boot_state({
            "active": "slot_a", "pending": "slot_b", "fallback": "slot_a",
            "boot_attempts": 1, "confirmed": False,
        }, state_path)
        bmc = self.env["main"].PicoBMC(
            is_pending_update=True,
            state_path=state_path,
            blackbox_dir=os.path.join(self.tmp.name, "bb"),
            wifi_settings_path=os.path.join(self.tmp.name, "wifi.json"),
        )
        asyncio.run(bmc.update_confirm_task())
        st = boot_loader.load_boot_state(state_path)
        self.assertEqual(st["active"], "slot_a")
        self.assertIsNone(st["pending"])
        self.assertEqual(len(self.env["reset_calls"]), 1)

    def test_no_path_presses_pw_over_1s_except_hard_off_and_power_cycle(self):
        bmc = self.env["main"].PicoBMC(
            blackbox_dir=os.path.join(self.tmp.name, "bb"),
            wifi_settings_path=os.path.join(self.tmp.name, "wifi.json"),
            state_path=os.path.join(self.tmp.name, "boot_state.json"),
        )
        recorded = []
        orig_pulse = bmc.pwr.pulse

        async def _spy_pulse(duration_ms, label="pulse"):
            recorded.append((label, duration_ms))
            return await orig_pulse(duration_ms, label)

        bmc.pwr.pulse = _spy_pulse

        # Try every non-hard-off, non-power-cycle path including hostile large ms values!
        self.env["mem32"][0xD0000004] &= ~(1 << 1)
        bmc.refresh_pi_state(self.clock.now)
        self.clock.advance(1200)
        bmc.refresh_pi_state(self.clock.now)

        asyncio.run(bmc.handle_command({"cmd": "power_on"}, local=True))
        asyncio.run(bmc.handle_command({"cmd": "power_off"}, local=True))
        asyncio.run(bmc.handle_command({"cmd": "power_press", "ms": 9999}, local=True))

        async def _run_job_press():
            bmc.pwr.start_job("press", 8000)
            for _ in range(10):
                await asyncio.sleep(0)

        asyncio.run(_run_job_press())

        wm = bmc._get_wifi()
        wm.configure(ssid="X", password="Y", wol_macs=["2c:cf:67:11:22:33"])
        self.clock.advance(1200)
        bmc.refresh_pi_state(self.clock.now)
        asyncio.run(wm.handle_wol_packet(_build_wol_packet("2c:cf:67:11:22:33")))

        self.assertGreater(len(recorded), 0)
        for label, dur in recorded:
            self.assertLessEqual(dur, 1000, f"Path {label} pressed PW for {dur} ms (> 1000 ms)!")

    def test_host_cli_new_commands_and_wifi_getpass(self):
        import pico_pi5_bmc as cli
        p = cli.build_parser()
        for argv in (
            ["watch", "--count", "1", "--json"],
            ["timeline", "--json"],
            ["blackbox", "list", "--json"],
            ["blackbox", "read", "--id", "1", "--json"],
            ["blackbox", "clear", "--json"],
            ["report", "--json"],
            ["wifi", "set", "--ssid", "Lab", "--mac", "2c:cf:67:aa:bb:cc"],
            ["update", "--no-compile", "--json"],
            ["rollback", "--json"],
            ["auto-restart", "on", "--wait-ms", "15000", "--json"],
        ):
            args = p.parse_args(argv)
            self.assertIsNotNone(args)

        # Verify wifi set uses getpass and sends password over USB without printing it
        sent = []

        class _FakeClient:
            usb_port = "FAKE_USB"
            _allow_local_test = True

            def rpc(self, payload):
                sent.append(payload)
                return {"ok": True, "ssid": payload["ssid"], "token": "tok123"}

        r = cli.cmd_wifi_set(
            _FakeClient(),
            input_fn=lambda _: "MySSID",
            getpass_fn=lambda _: "MySecret!",
        )
        self.assertTrue(r["ok"])
        self.assertEqual(sent[0]["password"], "MySecret!")
        self.assertNotIn("MySecret!", json.dumps(r))

    def test_installer_dry_run_mpy_cross_bundle(self):
        import install_pico
        try:
            install_pico.find_mpy_cross()
        except RuntimeError:
            self.skipTest("mpy-cross isn't installed here")
        with tempfile.TemporaryDirectory() as td:
            bundle = install_pico.build_firmware_bundle(FW_DIR, td, compile_mpy=True)
            self.assertTrue(bundle["ok"])
            self.assertLess(bundle["bundle_total_bytes"], bundle["py_total_bytes"])
            self.assertIn("main.mpy", bundle["slot_files"])
            self.assertIn("link_rx.mpy", bundle["slot_files"])
            self.assertIn("power_state.mpy", bundle["slot_files"])
            self.assertIn("blackbox.mpy", bundle["slot_files"])
            self.assertIn("wifi_web.mpy", bundle["slot_files"])
            self.assertIn("updater.mpy", bundle["slot_files"])


if __name__ == "__main__":
    unittest.main()
