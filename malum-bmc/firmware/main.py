"""malum-pico-bmc: Bare-metal BMC firmware for Raspberry Pi Pico WH -> Raspberry Pi 5.

Provides:
  1. Interrupt-buffered UART0 bridge (GP0/GP1) to Pi 5 debug UART (J14 or GPIO14/15)
     with a 32 KiB circular log buffer, monotonic byte offsets, and panic/milestone detection.
  2. Hardware-safe Pi 5 J2 power button controller (GP2 open-drain or NPN/MOSFET driver):
     power_on, power_off (soft), power_hard_off (6.5s PMIC cut), power_cycle, custom pulse.
  3. Optional Pi 5 3.3V rail sense (GP3); this is not OS liveness.
  4. Dual control plane:
       - USB CDC JSON-RPC over stdin/stdout (works immediately over micro-USB, zero Wi-Fi needed)
       - Wi-Fi HTTP REST API (when WIFI_SSID is configured in config.py)
  5. Onboard LED status + Morse transmitter, and runtime BOOTSEL button handler
     (short tap: blink status Morse, double tap: soft press J2, 3s hold: hard power-cycle Pi 5).
"""

import gc
import json
import sys
import time
import uselect
import uasyncio as asyncio
from machine import Pin, UART

try:
    import rp2
except ImportError:
    rp2 = None

try:
    import network
except ImportError:
    network = None

import config


MORSE_TABLE = {
    "A": ".-", "B": "-...", "C": "-.-.", "D": "-..", "E": ".", "F": "..-.",
    "G": "--.", "H": "....", "I": "..", "J": ".---", "K": "-.-", "L": ".-..",
    "M": "--", "N": "-.", "O": "---", "P": ".--.", "Q": "--.-", "R": ".-.",
    "S": "...", "T": "-", "U": "..-", "V": "...-", "W": ".--", "X": "-..-",
    "Y": "-.--", "Z": "--..",
    "0": "-----", "1": ".----", "2": "..---", "3": "...--", "4": "....-",
    "5": ".....", "6": "-....", "7": "--...", "8": "---..", "9": "----.",
    ".": ".-.-.-", "-": "-....-", "/": "-..-.",
}

FIRMWARE_VERSION = "2026.12.30"
GC_THRESHOLD_BYTES = 16384  # Sweep every 16 KiB so temp objects don't fragment the ~180 KiB RP2040 heap.
_JSON_STR_SLICE = 40  # 40 chars * max 6-byte \uXXXX escape + 2 quotes <= 242 bytes.
USB_IDLE_MS = 2  # longest wait before the next request is noticed
MAX_SOFT_PRESS_MS = 1000  # No path except power_hard_off/power_cycle may press PW > 1 s.
UPDATE_CONFIRM_TIMEOUT_MS = 90000
WATCHDOG_CTRL_ADDR = 0x40058000
WATCHDOG_CTRL_ENABLE = 1 << 30
WDT_TIMEOUT_MS = 8000
WDT_TASK_MAX_AGE_MS = 3000

try:
    import machine as _machine_mod
except ImportError:
    _machine_mod = None


def disable_watchdog():
    """Clear RP2040 WATCHDOG CTRL.ENABLE (bit 30) so Ctrl-C/mpremote works cleanly."""
    mod = sys.modules.get("machine") or _machine_mod
    if mod is None or not hasattr(mod, "mem32"):
        return False
    try:
        mod.mem32[WATCHDOG_CTRL_ADDR] &= ~WATCHDOG_CTRL_ENABLE
        return True
    except Exception:
        return False

try:
    from power_state import (
        AutoRestartPolicy,
        PowerStateTracker,
        StartupTimeline,
        read_gpio_in,
    )
except ImportError:
    AutoRestartPolicy = None
    PowerStateTracker = None
    StartupTimeline = None
    read_gpio_in = None

try:
    from link_rx import LinkReceiver
except ImportError:
    LinkReceiver = None

try:
    from blackbox import BlackBox
except ImportError:
    BlackBox = None

PANIC_MARKERS = (
    b"panic(",
    b"Debugger called:",
    b"Kernel panic",
    b"Synchronous Exception",
)

# First lines printed by Pi 5 EEPROM bootloader and Malum stage-1 / EL2 loader.
BOOT_MARKERS = (
    b"RPi: BOOTLOADER",
    b"[PI5-SILICON",
    b"[PI5-M27-EL2]",
)


def _replace_unprintable(buf, n):
    for i in range(n):
        b = buf[i]
        if not (32 <= b <= 126 or b == 10 or b == 13 or b == 9):
            buf[i] = 63  # '?'


try:
    from textfilter import replace_unprintable
    TEXT_FILTER = "viper"
except ImportError:  # not copied to the Pico, or running under CPython
    replace_unprintable = _replace_unprintable
    TEXT_FILTER = "python"


def _sanitize_ascii_to_str(buf, mv, n):
    """Sanitize buf[:n] in-place to printable ASCII/TAB/LF/CR and return a single str."""
    n = min(n, len(buf))
    if n <= 0:
        return ""
    replace_unprintable(buf, n)
    return str(mv[:n], "ascii")


def _oom_json_line(req_id):
    """Pre-formatted minimal JSON error line for extreme MemoryError fallback."""
    if type(req_id) is int:
        return '{"ok":false,"id":%d,"error":"MemoryError(\'memory allocation failed\')"}\n' % req_id
    if isinstance(req_id, str) and len(req_id) <= 64:
        safe = req_id.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "").replace("\r", "")
        return '{"ok":false,"id":"%s","error":"MemoryError(\'memory allocation failed\')"}\n' % safe
    return '{"ok":false,"error":"MemoryError(\'memory allocation failed\')"}\n'


def _configure_gc():
    """Set periodic GC threshold at startup so short-lived objects don't fragment the heap."""
    gc.collect()
    if hasattr(gc, "threshold"):
        thresh = GC_THRESHOLD_BYTES
        if hasattr(gc, "mem_free"):
            quarter = gc.mem_free() // 4
            if 0 < quarter < thresh:
                thresh = quarter
        gc.threshold(thresh)


def _iter_json_str(s):
    """Yield a JSON-encoded string in <= 242-byte pieces."""
    n = len(s)
    if n <= _JSON_STR_SLICE:
        yield json.dumps(s)
        return
    yield '"'
    pos = 0
    while pos < n:
        end = pos + _JSON_STR_SLICE
        if end > n:
            end = n
        yield json.dumps(s[pos:end])[1:-1]
        pos = end
    yield '"'


def _iter_json_bytes_utf8(mv, length):
    """Yield UTF-8 bytes from a memoryview as a JSON string in <= 242-byte pieces."""
    yield '"'
    pos = 0
    while pos < length:
        end = pos + _JSON_STR_SLICE
        if end > length:
            end = length
        elif end < length:
            # Avoid splitting a multi-byte UTF-8 sequence across slices.
            back = 0
            while end > pos and back < 3 and (mv[end] & 0xC0) == 0x80:
                end -= 1
                back += 1
            if end == pos:
                end = pos + _JSON_STR_SLICE
        piece = bytes(mv[pos:end]).decode("utf-8", "ignore")
        yield json.dumps(piece)[1:-1]
        pos = end
    yield '"'


def _iter_json_value(val):
    """Yield any JSON-serializable value field-by-field with <= 242-byte allocations."""
    if val is None:
        yield "null"
    elif type(val) is bool:
        yield "true" if val else "false"
    elif isinstance(val, int):
        yield str(val)
    elif isinstance(val, float):
        yield json.dumps(val)
    elif isinstance(val, str):
        for chunk in _iter_json_str(val):
            yield chunk
    elif isinstance(val, (list, tuple)):
        yield "["
        first = True
        for item in val:
            if not first:
                yield ", "
            first = False
            for chunk in _iter_json_value(item):
                yield chunk
        yield "]"
    elif isinstance(val, dict):
        yield "{"
        first = True
        for k, v in val.items():
            if not first:
                yield ", "
            first = False
            for chunk in _iter_json_str(str(k)):
                yield chunk
            yield ": "
            for chunk in _iter_json_value(v):
                yield chunk
        yield "}"
    else:
        yield json.dumps(val)


def _iter_json_field(key, val, first=False):
    if not first:
        yield ", "
    yield '"'
    yield key
    yield '": '
    for chunk in _iter_json_value(val):
        yield chunk


class RingLog:
    """Fixed-capacity byte ring buffer with monotonic global offset tracking."""

    def __init__(self, size):
        self._buf = bytearray(size)
        self._buf_mv = memoryview(self._buf)
        self._size = size
        self._head = 0      # Next write index in _buf
        self.total = 0      # Monotonic total bytes written
        self.cleared_offset = 0
        self.clear_count = 0
        self.panic_count = 0
        self.last_panic_offset = -1
        self.boot_banner_count = 0
        self.last_boot_banner_offset = -1
        self.last_rx_ms = None
        self._carry_max = max(len(m) for m in PANIC_MARKERS + BOOT_MARKERS) - 1
        self._tail_window = bytearray(self._carry_max)
        self._tail_mv = memoryview(self._tail_window)
        self._tail_len = 0
        self._straddle_buf = bytearray(self._carry_max * 2)
        self._straddle_mv = memoryview(self._straddle_buf)

    def last_rx_age_ms(self):
        if self.last_rx_ms is None:
            return None
        return max(0, time.ticks_diff(time.ticks_ms(), self.last_rx_ms))

    def _scan_marker_set(self, markers, straddle_len, carry_len, scan_obj, n, start_offset, is_boot):
        if carry_len > 0 and self._carry_max > 0:
            for marker in markers:
                mlen = len(marker)
                pos = 0
                while pos < carry_len:
                    idx = self._straddle_buf.find(marker, pos, straddle_len)
                    if idx == -1 or idx >= carry_len:
                        break
                    end_idx = idx + mlen
                    if end_idx > carry_len:
                        match_offset = start_offset + (end_idx - carry_len)
                        if is_boot:
                            self.boot_banner_count += 1
                            if match_offset > self.last_boot_banner_offset:
                                self.last_boot_banner_offset = match_offset
                        else:
                            self.panic_count += 1
                            if match_offset > self.last_panic_offset:
                                self.last_panic_offset = match_offset
                    pos = idx + 1
        for marker in markers:
            mlen = len(marker)
            pos = 0
            while True:
                idx = scan_obj.find(marker, pos, n)
                if idx == -1:
                    break
                match_offset = start_offset + idx + mlen
                if is_boot:
                    self.boot_banner_count += 1
                    if match_offset > self.last_boot_banner_offset:
                        self.last_boot_banner_offset = match_offset
                else:
                    self.panic_count += 1
                    if match_offset > self.last_panic_offset:
                        self.last_panic_offset = match_offset
                pos = idx + 1

    def _scan_markers(self, data, n, start_offset):
        carry_len = self._tail_len
        data_mv = memoryview(data)
        straddle_len = 0
        if carry_len > 0 and self._carry_max > 0:
            prefix_len = n if n < self._carry_max else self._carry_max
            self._straddle_mv[:carry_len] = self._tail_mv[:carry_len]
            self._straddle_mv[carry_len:carry_len + prefix_len] = data_mv[:prefix_len]
            straddle_len = carry_len + prefix_len

        # Scan full new chunk directly without copying into a concatenated buffer.
        scan_obj = data if isinstance(data, (bytes, bytearray)) else bytes(data_mv[:n])
        self._scan_marker_set(PANIC_MARKERS, straddle_len, carry_len, scan_obj, n, start_offset, False)
        self._scan_marker_set(BOOT_MARKERS, straddle_len, carry_len, scan_obj, n, start_offset, True)

        # Update carry-over window in-place (zero allocation).
        cmax = self._carry_max
        if cmax <= 0:
            self._tail_len = 0
        elif n >= cmax:
            self._tail_mv[:cmax] = data_mv[n - cmax:n]
            self._tail_len = cmax
        else:
            keep = cmax - n
            if carry_len > keep:
                drop = carry_len - keep
                for i in range(keep):
                    self._tail_window[i] = self._tail_window[i + drop]
                carry_len = keep
            self._tail_mv[carry_len:carry_len + n] = data_mv[:n]
            self._tail_len = carry_len + n

    def write(self, data, length=None):
        n = len(data) if length is None else int(length)
        if n <= 0:
            return
        self.last_rx_ms = time.ticks_ms()
        start_offset = self.total
        self._scan_markers(data, n, start_offset)

        data_mv = memoryview(data)
        if n >= self._size:
            self._buf_mv[:] = data_mv[n - self._size:n]
            self._head = 0
            self.total += n
        else:
            end = self._head + n
            if end <= self._size:
                self._buf_mv[self._head:end] = data_mv[:n]
            else:
                first = self._size - self._head
                self._buf_mv[self._head:] = data_mv[:first]
                self._buf_mv[:n - first] = data_mv[first:n]
            self._head = end % self._size
            self.total += n

    def read_into(self, since_offset, dst_mv, max_bytes=None):
        oldest = max(self.cleared_offset, self.total - self._size)
        dropped = 0
        if since_offset < oldest:
            dropped = oldest - since_offset
            since_offset = oldest
        avail = self.total - since_offset
        if avail <= 0:
            return 0, self.total, dropped
        cap = len(dst_mv) if max_bytes is None else min(len(dst_mv), max_bytes)
        take = min(avail, cap)
        if take <= 0:
            return 0, since_offset, dropped
        start_idx = (self._head - avail) % self._size
        end_idx = start_idx + take
        if end_idx <= self._size:
            dst_mv[:take] = self._buf_mv[start_idx:end_idx]
        else:
            first = self._size - start_idx
            dst_mv[:first] = self._buf_mv[start_idx:]
            dst_mv[first:take] = self._buf_mv[:take - first]
        return take, since_offset + take, dropped

    def read_since(self, since_offset, max_bytes=4096):
        oldest = max(self.cleared_offset, self.total - self._size)
        dropped = 0
        if since_offset < oldest:
            dropped = oldest - since_offset
            since_offset = oldest
        avail = self.total - since_offset
        if avail <= 0:
            return b"", self.total, dropped
        take = min(avail, max_bytes)
        out = bytearray(take)
        out_mv = memoryview(out)
        start_idx = (self._head - avail) % self._size
        end_idx = start_idx + take
        if end_idx <= self._size:
            out_mv[:take] = self._buf_mv[start_idx:end_idx]
        else:
            first = self._size - start_idx
            out_mv[:first] = self._buf_mv[start_idx:]
            out_mv[first:take] = self._buf_mv[:take - first]
        return bytes(out), since_offset + take, dropped

    def clear(self):
        self._head = 0
        self.cleared_offset = self.total
        self.clear_count += 1
        self._tail_len = 0
        # Keep total and panic counters monotonic so polling clients never see counter regressions


class Pi5PowerController:
    """Safe controller for Raspberry Pi 5 J2 power button + optional 3.3V sense."""

    def __init__(self, state_provider=None, on_wake_tap=None, on_cycle_wake=None,
                 sleep_mode_provider=None):
        if config.PWR_BTN_ACTIVE_HIGH_DRIVER:
            # Driving an NPN base / N-MOSFET gate: LOW = idle/released, HIGH = press J2 to GND
            self._btn = Pin(config.PWR_BTN_PIN, Pin.OUT, value=0)
        else:
            # Direct to Pi 5 J2 (3.3V DA9091 pull-up): Pin.IN = Hi-Z float, Pin.OUT(0) = pull J2 to GND
            self._btn = Pin(config.PWR_BTN_PIN, Pin.IN)

        self._sense = (
            Pin(config.PWR_SENSE_PIN, Pin.IN, Pin.PULL_DOWN)
            if config.PWR_SENSE_ENABLED
            else None
        )
        self._state_provider = state_provider
        self._sleep_mode_provider = sleep_mode_provider
        self._on_wake_tap = on_wake_tap
        self._on_cycle_wake = on_cycle_wake
        self._lock = asyncio.Lock()
        self.pressed = False
        self.last_action = "init"
        self.last_action_ms = time.ticks_ms()
        self._job_id = 0
        self._job_busy = False
        self._job_action = None
        self._job_result = None

    def job_summary(self):
        state = "pending" if self._job_busy else ("complete" if self._job_result is not None else "idle")
        return {
            "busy": self._job_busy,
            "job_id": self._job_id,
            "action": self._job_action,
            "state": state,
        }

    def start_job(self, action, ms=None):
        if action not in ("on", "off", "hard_off", "cycle", "press"):
            return {"ok": False, "error": "invalid_power_action", "action": action}
        if self._job_busy or self._lock.locked():
            return {"ok": False, "error": "power_busy", "job_id": self._job_id, "action": self._job_action}
        self._job_id = self._job_id % 0x3FFFFFFF + 1
        self._job_busy = True
        self._job_action = action
        self._job_result = None
        try:
            asyncio.create_task(self._run_job(action, ms))
        except Exception as exc:
            self._job_busy = False
            self._job_result = {"ok": False, "error": repr(exc), "action": action}
            return {"ok": False, "error": "power_task_unavailable", "detail": repr(exc)}
        return {"ok": True, "job_id": self._job_id, "action": action, "state": "pending"}

    async def _run_job(self, action, ms=None):
        try:
            if action == "on":
                res = await self.power_on()
            elif action == "off":
                res = await self.power_soft_off()
            elif action == "hard_off":
                res = await self.power_hard_off()
            elif action == "cycle":
                res = await self.power_cycle()
            else:
                dur = config.PWR_TAP_MS if ms is None else min(MAX_SOFT_PRESS_MS, int(ms))
                res = await self.pulse(dur, "custom_press")
            self._job_result = res
        except Exception as exc:
            self._job_result = {"ok": False, "error": repr(exc), "action": action}
        finally:
            self._job_busy = False

    def job_status(self, job_id=None):
        if job_id is not None and (type(job_id) is not int or job_id != self._job_id):
            return {"ok": False, "error": "power_job_unavailable"}
        if self._job_id == 0:
            return {"ok": True, "job_id": 0, "state": "idle"}
        if self._job_busy:
            return {"ok": True, "job_id": self._job_id, "action": self._job_action, "state": "pending"}
        res = self._job_result if self._job_result is not None else {"ok": False, "error": "power_job_unavailable"}
        out = dict(res)
        out["job_id"] = self._job_id
        out["state"] = "complete"
        return out

    def _set_pressed(self, down):
        self.pressed = bool(down)
        if config.PWR_BTN_ACTIVE_HIGH_DRIVER:
            self._btn.value(1 if down else 0)
        else:
            # Explicit Pin.OUT(0) pulls J2 solidly LOW; Pin.IN releases cleanly to Hi-Z
            if down:
                self._btn.init(Pin.OUT, value=0)
            else:
                self._btn.init(Pin.IN)

    def sense_power_on(self):
        if self._sense is None:
            return None
        return bool(self._sense.value())

    async def pulse(self, duration_ms, label="pulse"):
        duration_ms = max(50, min(10000, int(duration_ms)))
        async with self._lock:
            self.last_action = label
            self.last_action_ms = time.ticks_ms()
            self._set_pressed(True)
            try:
                await asyncio.sleep_ms(duration_ms)
            finally:
                self._set_pressed(False)
        return {"ok": True, "action": label, "duration_ms": duration_ms, "pi_power_on": self.sense_power_on()}

    async def power_on(self):
        if self._state_provider is not None:
            pi_state, evidence = self._state_provider()
            if pi_state in ("running", "asleep", "starting", "frozen", "panicked"):
                return {
                    "ok": True,
                    "action": "power_on",
                    "noop": True,
                    "pi_state": pi_state,
                    "power_evidence": evidence,
                    "pi_power_on": True,
                }
            if pi_state == "off":
                if self._on_wake_tap is not None:
                    self._on_wake_tap(time.ticks_ms())
                res = await self.pulse(config.PWR_TAP_MS, "power_on")
                await asyncio.sleep_ms(300)
                res["pi_power_on"] = self.sense_power_on()
                res["pi_state"] = "starting"
                return res
            return {
                "ok": False,
                "error": "power_state_unknown_use_explicit_press",
                "pi_state": pi_state,
                "power_evidence": evidence,
                "pi_power_on": None,
            }
        state = self.sense_power_on()
        if state is None:
            return {"ok": False, "error": "power_state_unknown_use_explicit_press", "pi_power_on": None}
        if state is True:
            return {"ok": True, "action": "power_on", "noop": True, "pi_power_on": True}
        if self._on_wake_tap is not None:
            self._on_wake_tap(time.ticks_ms())
        res = await self.pulse(config.PWR_TAP_MS, "power_on")
        await asyncio.sleep_ms(300)
        res["pi_power_on"] = self.sense_power_on()
        return res

    async def power_soft_off(self):
        if self._state_provider is not None:
            pi_state, evidence = self._state_provider()
            sleep_mode = self._sleep_mode_provider() if self._sleep_mode_provider is not None else None
            if pi_state == "off" or (pi_state == "asleep" and sleep_mode == "deep"):
                return {
                    "ok": True,
                    "action": "power_soft_off",
                    "noop": True,
                    "reason": "already_off" if pi_state == "off" else "in_deep_sleep",
                    "pi_state": pi_state,
                    "power_evidence": evidence,
                    "pi_power_on": False,
                }
        elif self.sense_power_on() is False:
            return {
                "ok": True,
                "action": "power_soft_off",
                "noop": True,
                "reason": "already_off",
                "pi_power_on": False,
            }
        return await self.pulse(min(MAX_SOFT_PRESS_MS, config.PWR_TAP_MS), "power_soft_off")

    async def power_hard_off(self):
        res = await self.pulse(config.PWR_HARD_OFF_MS, "power_hard_off")
        await asyncio.sleep_ms(400)
        res["pi_power_on"] = self.sense_power_on()
        return res

    async def power_cycle(self):
        async with self._lock:
            self.last_action = "power_cycle"
            self.last_action_ms = time.ticks_ms()
            # Step 1: Force hard power-off (safe even if XNU is hung in EL1/EL2)
            self._set_pressed(True)
            try:
                await asyncio.sleep_ms(config.PWR_HARD_OFF_MS)
            finally:
                self._set_pressed(False)
            # Step 2: Allow PMIC rails to discharge cleanly
            await asyncio.sleep_ms(config.PWR_CYCLE_GAP_MS)
            # Step 3: Short tap to boot Pi 5 fresh
            if self._on_cycle_wake is not None:
                self._on_cycle_wake(time.ticks_ms())
            self._set_pressed(True)
            try:
                await asyncio.sleep_ms(config.PWR_TAP_MS)
            finally:
                self._set_pressed(False)
            await asyncio.sleep_ms(300)
        return {
            "ok": True,
            "action": "power_cycle",
            "hard_off_ms": config.PWR_HARD_OFF_MS,
            "gap_ms": config.PWR_CYCLE_GAP_MS,
            "wake_ms": config.PWR_TAP_MS,
            "pi_power_on": self.sense_power_on(),
        }


class PicoBMC:
    def __init__(self, is_pending_update=False, state_path="/boot_state.json", blackbox_dir=None, wifi_settings_path=None):
        gc.collect()
        self.cfg = config
        self.boot_ms = time.ticks_ms()
        self.is_pending_update = bool(is_pending_update)
        self._state_path = state_path
        self._update_confirmed = not self.is_pending_update
        self._wifi_settings_path = wifi_settings_path
        self.led = Pin("LED", Pin.OUT)
        self.led.value(1)
        self.uart = UART(
            config.UART_ID,
            baudrate=config.UART_BAUD,
            tx=Pin(config.UART_TX_PIN),
            rx=Pin(config.UART_RX_PIN),
            rxbuf=config.UART_RXBUF_BYTES,
        )
        self.log = RingLog(config.RING_BUFFER_BYTES)
        self._uart_read_cap = min(4096, max(256, int(getattr(config, "UART_READ_MAX_BYTES", 2048))))
        self._uart_read_min = max(32, min(self._uart_read_cap, int(getattr(config, "UART_READ_MIN_BYTES", 64))))
        self._read_buf = bytearray(self._uart_read_cap)
        self._read_mv = memoryview(self._read_buf)
        self._rx_buf = bytearray(1024)
        self._rx_mv = memoryview(self._rx_buf)
        self._wait_tail_buf = bytearray(1024)
        self._wait_tail_mv = memoryview(self._wait_tail_buf)
        self._rpc_line_buf = bytearray(4096)
        self._rpc_line_mv = memoryview(self._rpc_line_buf)
        self._stream_buf = bytearray(64)
        self._stream_mv = memoryview(self._stream_buf)
        self._last_serial_total = 0

        self.timeline = StartupTimeline() if StartupTimeline is not None else None
        self.power_state = (
            PowerStateTracker(rx_pin=config.UART_RX_PIN, timeline=self.timeline)
            if PowerStateTracker is not None
            else None
        )
        self.auto_restart = (
            AutoRestartPolicy(wait_ms=getattr(config, "AUTO_RESTART_WAIT_MS", 30000))
            if AutoRestartPolicy is not None
            else None
        )
        bb_dir = blackbox_dir if blackbox_dir is not None else getattr(config, "BLACKBOX_DIR", "/blackbox")
        self.blackbox = None
        if BlackBox is not None:
            try:
                self.blackbox = BlackBox(base_dir=bb_dir)
            except Exception:
                self.blackbox = None

        self.pwr = Pi5PowerController(
            state_provider=self.refresh_pi_state if self.power_state is not None else None,
            on_wake_tap=self.power_state.on_power_tap if self.power_state is not None else None,
            on_cycle_wake=self.power_state.on_power_cycle_wake if self.power_state is not None else None,
            sleep_mode_provider=(lambda: self.power_state.sleep_mode) if self.power_state is not None else None,
        )
        self._wdt = None
        self._uart_pump_ms = self.boot_ms
        self._usb_rpc_ms = self.boot_ms
        self.task_errors = {}
        self._serial_panic_pending = False
        self._serial_panic_hb_edges = 0
        self.wifi_ip = None
        self._wifi = None
        self._updater = None
        self.bootsel_events = 0
        self.last_bootsel_action = None
        self._morse_busy = False
        self.last_event = None

        self.link = None
        if LinkReceiver is not None and getattr(config, "LINK_ENABLED", True):
            self.link = LinkReceiver(pin_s=7, pin_r=8, on_event=self._on_link_event)

        self.expansion = None
        self.expansion_error = None
        if getattr(config, "EXPANSION_ENABLED", False):
            try:
                from expansion import Expansion
                self.expansion = Expansion(
                    config,
                    on_trace_acquire=self._on_trace_acquire,
                    on_trace_release=self._on_trace_release,
                )
            except (ImportError, ValueError, OSError, RuntimeError) as exc:
                self.expansion_error = repr(exc)

        if self.link is not None:
            self.link.start_hw()
        _configure_gc()

    def _on_trace_acquire(self):
        if self.link is not None:
            self.link.pause()

    def _on_trace_release(self):
        if self.link is not None:
            self.link.resume()

    def _on_link_event(self, kind, info, now_ms):
        self.last_event = kind
        if kind == "hello":
            if self.power_state is not None:
                self.power_state.on_hello_frame(now_ms)
            if self.timeline is not None:
                self.timeline.note_hello(info.get("build"), now_ms)
        elif kind == "stage" and self.timeline is not None:
            self.timeline.note_stage(info["stage"], info["pi_ms"], now_ms)
            self.last_event = "stage_%d" % info["stage"]
        elif kind == "state" and self.power_state is not None:
            self.power_state.on_state_frame(info["code"], now_ms)
            self.last_event = "state_%d" % info["code"]
        elif kind == "panic_text" and self.blackbox is not None:
            self.blackbox.arm("panic", now_ms)
            self.last_event = "panic_text"

    def _get_wifi(self):
        if self._wifi is None:
            from wifi_web import WiFiManager
            kwargs = {}
            if self._wifi_settings_path is not None:
                kwargs["settings_path"] = self._wifi_settings_path
            self._wifi = WiFiManager(self, **kwargs)
        return self._wifi

    def _get_updater(self):
        if self._updater is None:
            from updater import SlotUpdater
            self._updater = SlotUpdater(state_path=self._state_path)
        return self._updater

    def refresh_pi_state(self, now_ms=None):
        """Sample GP1 (SIO), GP4 (H), GP6 (P), and UART age to compute contract pi_state."""
        if self.power_state is None:
            sense = self.pwr.sense_power_on()
            ev = "3v3_rail" if config.PWR_SENSE_ENABLED else "unavailable"
            return ("unknown" if sense is None else ("running" if sense else "off")), ev
        if now_ms is None:
            now_ms = time.ticks_ms()
        gp1 = read_gpio_in(config.UART_RX_PIN) if read_gpio_in is not None else None
        hb_val = None
        panic_val = False
        if self.expansion is not None and self.expansion.enabled:
            if self.expansion.heartbeat is not None:
                hb_val = self.expansion.heartbeat.value()
            if self.expansion.panic is not None:
                panic_val = bool(self.expansion.panic.value())
        sense = self.pwr.sense_power_on()
        return self.power_state.update(
            now_ms,
            gp1,
            self.log.last_rx_age_ms(),
            hb_val,
            panic_val,
            sense_3v3=sense,
        )

    async def pulse_d_wire(self, duration_ms=250, label="d_wire"):
        """Pull D (GP5) low open-drain for duration_ms (100..500 ms); never drive high."""
        if self.expansion is None or not self.expansion.enabled:
            return {"ok": False, "error": "expansion_disabled"}
        self.last_event = label
        return await self.expansion.pulse_request(duration_ms)

    def expansion_status(self):
        if self.expansion is not None:
            return self.expansion.status()
        return {"schema": 1, "enabled": False, "error": self.expansion_error}

    def status_dict(self):
        now_ms = time.ticks_ms()
        pi_state, power_evidence = self.refresh_pi_state(now_ms)
        if not config.PWR_SENSE_ENABLED and self.power_state is None:
            power_evidence = "unavailable"
        out = {
            "ok": True,
            "device": "malum-pico-bmc",
            "firmware": FIRMWARE_VERSION,
            "text_filter": TEXT_FILTER,
            "heap_free": gc.mem_free() if hasattr(gc, "mem_free") else None,
            "uptime_ms": time.ticks_diff(now_ms, self.boot_ms),
            "pi_state": pi_state,
            "pi_power_on": self.pwr.sense_power_on(),
            "power_evidence": power_evidence,
            "sleep_mode": self.power_state.sleep_mode if self.power_state is not None else None,
            "diagnostics": self.expansion_status(),
            "link": self.link.status() if self.link is not None else None,
            "blackbox": self.blackbox.status() if self.blackbox is not None else None,
            "starts": self.timeline.summary() if self.timeline is not None else [],
            "auto_restart": self.auto_restart.status(now_ms) if self.auto_restart is not None else None,
            "last_event": self.last_event,
            "pwr_btn_pressed": self.pwr.pressed,
            "pwr_driver_mode": "active_high_transistor" if config.PWR_BTN_ACTIVE_HIGH_DRIVER else "open_drain",
            "last_power_action": self.pwr.last_action,
            "power_busy": self.pwr._job_busy,
            "power_job": self.pwr.job_summary(),
            "uart_baud": config.UART_BAUD,
            "uart_rx_total": self.log.total,
            "uart_rx_age_ms": self.log.last_rx_age_ms(),
            "uart_cleared_offset": self.log.cleared_offset,
            "uart_clear_count": self.log.clear_count,
            "panic_count": self.log.panic_count,
            "last_panic_offset": self.log.last_panic_offset,
            "wifi_ip": self.wifi_ip,
            "wifi": self._wifi.public_status() if self._wifi is not None else None,
            "update_pending": self.is_pending_update and not self._update_confirmed,
            "watchdog_active": self._wdt is not None,
            "task_errors": self.task_errors,
            "bootsel_events": self.bootsel_events,
            "last_bootsel_action": self.last_bootsel_action,
            "pins": {
                "uart_tx_gp": config.UART_TX_PIN,
                "uart_rx_gp": config.UART_RX_PIN,
                "pwr_btn_gp": config.PWR_BTN_PIN,
                "pwr_sense_gp": config.PWR_SENSE_PIN if config.PWR_SENSE_ENABLED else None,
            },
        }
        return out

    async def blink_morse(self, text, unit_ms=110):
        if self._morse_busy:
            return {"ok": False, "error": "morse_busy"}
        self._morse_busy = True
        unit_ms = max(40, min(400, int(unit_ms)))
        try:
            self.led.value(0)
            await asyncio.sleep_ms(unit_ms * 2)
            for ch in text.upper():
                if ch == " ":
                    await asyncio.sleep_ms(unit_ms * 7)
                    continue
                code = MORSE_TABLE.get(ch)
                if not code:
                    continue
                for sym in code:
                    self.led.value(1)
                    await asyncio.sleep_ms(unit_ms if sym == "." else unit_ms * 3)
                    self.led.value(0)
                    await asyncio.sleep_ms(unit_ms)
                await asyncio.sleep_ms(unit_ms * 2)
            self.led.value(1)
        finally:
            self._morse_busy = False
        return {"ok": True, "morse": text.upper(), "unit_ms": unit_ms}

    def _uart_read_response(self, since, max_bytes):
        chunk_limit = max(1, min(self._uart_read_cap, int(max_bytes)))
        while True:
            n = chunk_limit
            try:
                n, nxt, dropped = self.log.read_into(since, self._read_mv, chunk_limit)
                text = _sanitize_ascii_to_str(self._read_buf, self._read_mv, n)
                return {
                    "ok": True,
                    "since": since,
                    "next": nxt,
                    "dropped": dropped,
                    "total": self.log.total,
                    "uart_rx_age_ms": self.log.last_rx_age_ms(),
                    "panic_count": self.log.panic_count,
                    "data": text,
                }
            except MemoryError:
                gc.collect()
                eff = n if (0 < n < chunk_limit) else chunk_limit
                if eff <= self._uart_read_min:
                    raise
                chunk_limit = max(self._uart_read_min, eff // 2)

    def _sanitize_tail(self, acc):
        tail_n = len(acc)
        if tail_n > 1024:
            start = tail_n - 1024
            tail_n = 1024
        else:
            start = 0
        if tail_n <= 0:
            return ""
        self._wait_tail_mv[:tail_n] = memoryview(acc)[start:start + tail_n]
        return _sanitize_ascii_to_str(self._wait_tail_buf, self._wait_tail_mv, tail_n)

    def _serialize_rpc_response(self, req, resp, req_id):
        """Serialize RPC response; on MemoryError, adaptively retry read-only uart_read only."""
        try:
            return json.dumps(resp)
        except MemoryError:
            is_uart_read = (
                isinstance(req, dict)
                and req.get("cmd") == "uart_read"
                and isinstance(resp, dict)
                and resp.get("ok")
            )
            since = int(resp.get("since", 0)) if is_uart_read else 0
            cur_len = len(resp.get("data", "")) if is_uart_read else 0
            if isinstance(resp, dict) and "data" in resp:
                resp["data"] = ""
            gc.collect()
            if is_uart_read:
                chunk_limit = max(self._uart_read_min, cur_len // 2) if cur_len > self._uart_read_min else 0
                while chunk_limit >= self._uart_read_min:
                    retry_resp = None
                    try:
                        retry_resp = self._uart_read_response(since, chunk_limit)
                        if req_id is not None:
                            retry_resp["id"] = req_id
                        return json.dumps(retry_resp)
                    except MemoryError:
                        retry_resp = None
                        gc.collect()
                        if chunk_limit <= self._uart_read_min:
                            break
                        chunk_limit = max(self._uart_read_min, chunk_limit // 2)
            raise

    async def handle_command(self, req, local=False):
        req_id = req.get("id") if isinstance(req, dict) else None
        resp = await self._handle_command_inner(req, local=local)
        if req_id is not None and isinstance(resp, dict):
            resp["id"] = req_id
        return resp

    async def _handle_command_inner(self, req, local=False):
        if not isinstance(req, dict):
            return {"ok": False, "error": "invalid_request"}
        cmd = req.get("cmd", "")
        if cmd == "diag_status":
            out = dict(self.expansion_status())
            out["ok"] = True
            return out
        if isinstance(cmd, str) and cmd.startswith("diag_"):
            if self.expansion is None:
                return {"ok": False, "error": "expansion_disabled"}
            return await self.expansion.dispatch(req, local=local)
        if cmd == "ping":
            return {"ok": True, "pong": True, "uptime_ms": time.ticks_diff(time.ticks_ms(), self.boot_ms)}
        if cmd == "status":
            return self.status_dict()
        if cmd == "uart_read":
            since = int(req.get("since", max(0, self.log.total - 4096)))
            max_bytes = max(1, min(8192, int(req.get("max_bytes", 4096))))
            return self._uart_read_response(since, max_bytes)
        if cmd == "uart_write":
            data = req.get("data", "")
            raw = data.encode("latin1")
            written = self.uart.write(raw)
            return {"ok": True, "written": written}
        if cmd == "uart_clear":
            self.log.clear()
            return {"ok": True, "total": self.log.total}
        if cmd == "uart_wait":
            pattern = req.get("pattern", "").encode("latin1")
            if not pattern:
                return {"ok": False, "error": "missing_pattern"}
            timeout_ms = max(100, min(60000, int(req.get("timeout_ms", 10000))))
            since = int(req.get("since", self.log.total))
            deadline = time.ticks_add(time.ticks_ms(), timeout_ms)
            acc = bytearray()
            cursor = since
            while time.ticks_diff(deadline, time.ticks_ms()) > 0:
                chunk, cursor, _ = self.log.read_since(cursor, 1024)
                if chunk:
                    acc.extend(chunk)
                    if len(acc) > 8192:
                        acc = acc[-8192:]
                    if pattern in acc:
                        return {
                            "ok": True,
                            "matched": True,
                            "next": cursor,
                            "panic_count": self.log.panic_count,
                            "tail": self._sanitize_tail(acc),
                        }
                await asyncio.sleep_ms(40)
            return {
                "ok": True,
                "matched": False,
                "timeout": True,
                "next": cursor,
                "panic_count": self.log.panic_count,
                "tail": self._sanitize_tail(acc),
            }
        if cmd == "power_on":
            return await self.pwr.power_on()
        if cmd == "power_off":
            return await self.pwr.power_soft_off()
        if cmd == "power_hard_off":
            return await self.pwr.power_hard_off()
        if cmd == "power_cycle":
            return await self.pwr.power_cycle()
        if cmd == "power_press":
            dur = min(MAX_SOFT_PRESS_MS, int(req.get("ms", config.PWR_TAP_MS)))
            return await self.pwr.pulse(dur, "custom_press")
        if cmd == "power_start":
            ms = req.get("ms")
            action = req.get("action", "")
            if action == "press" and ms is not None:
                ms = min(MAX_SOFT_PRESS_MS, int(ms))
            return self.pwr.start_job(action, None if ms is None else int(ms))
        if cmd == "power_status":
            return self.pwr.job_status(req.get("job_id"))
        if cmd == "morse":
            text = str(req.get("text", "OK"))[:32]
            unit_ms = int(req.get("unit_ms", 110))
            return await self.blink_morse(text, unit_ms)
        if cmd == "link_status":
            if self.link is None:
                return {"ok": False, "error": "link_disabled"}
            out = dict(self.link.status())
            out["ok"] = True
            return out
        if cmd == "timeline":
            return {"ok": True, "starts": self.timeline.summary() if self.timeline is not None else []}
        if cmd == "report":
            wait_ms = max(0, min(5000, int(req.get("wait_ms", 1500))))
            pulse_ms = max(100, min(500, int(req.get("pulse_ms", 250))))
            if self.link is not None:
                self.link.clear_report_text()
            res = await self.pulse_d_wire(pulse_ms, "report")
            if not res.get("ok"):
                return res
            if self.link is not None and wait_ms > 0:
                deadline = time.ticks_add(time.ticks_ms(), wait_ms)
                while time.ticks_diff(deadline, time.ticks_ms()) > 0:
                    self.link.poll(time.ticks_ms())
                    if self.link._report_crc_ok is not None:
                        break
                    await asyncio.sleep_ms(20)
                res["report_text"] = self.link.get_report_text()
                res["report_crc_ok"] = self.link._report_crc_ok
            return res
        if cmd == "blackbox_list":
            if self.blackbox is None:
                return {"ok": False, "error": "blackbox_unavailable"}
            return self.blackbox.list_records()
        if cmd == "blackbox_read":
            if self.blackbox is None:
                return {"ok": False, "error": "blackbox_unavailable"}
            return self.blackbox.read_record(
                rec_id=req.get("id"),
                offset=int(req.get("offset", 0)),
                max_bytes=int(req.get("max_bytes", 2048)),
            )
        if cmd == "blackbox_clear":
            if self.blackbox is None:
                return {"ok": False, "error": "blackbox_unavailable"}
            return self.blackbox.clear()
        if cmd == "auto_restart_status":
            if self.auto_restart is None:
                return {"ok": False, "error": "auto_restart_unavailable"}
            out = dict(self.auto_restart.status(time.ticks_ms()))
            out["ok"] = True
            return out
        if cmd == "auto_restart_set":
            if self.auto_restart is None:
                return {"ok": False, "error": "auto_restart_unavailable"}
            if "enabled" not in req or type(req.get("enabled")) is not bool:
                return {"ok": False, "error": "explicit_enabled_bool_required"}
            self.auto_restart.set_config(req["enabled"], req.get("wait_ms"))
            out = dict(self.auto_restart.status(time.ticks_ms()))
            out["ok"] = True
            return out
        if cmd == "wifi_status":
            wm = self._get_wifi()
            out = dict(wm.public_status())
            out["ok"] = True
            return out
        if cmd == "wifi_set":
            if not local:
                return {"ok": False, "error": "usb_only"}
            wm = self._get_wifi()
            return wm.configure(
                ssid=req.get("ssid"),
                password=req.get("password"),
                wol_macs=req.get("wol_macs"),
                rotate_token=bool(req.get("rotate_token", False)),
            )
        if cmd == "wifi_wol_set":
            if not local:
                return {"ok": False, "error": "usb_only"}
            wm = self._get_wifi()
            return wm.configure(wol_macs=req.get("wol_macs", []))
        if cmd == "wifi_token_rotate":
            if not local:
                return {"ok": False, "error": "usb_only"}
            wm = self._get_wifi()
            return wm.configure(rotate_token=True)
        if cmd == "update_status":
            up = self._get_updater()
            out = dict(up.status())
            out["ok"] = True
            return out
        if cmd in ("update_begin", "update_write", "update_commit", "update_confirm", "update_rollback"):
            if not local:
                return {"ok": False, "error": "usb_only"}
            up = self._get_updater()
            if cmd == "update_begin":
                return up.begin()
            if cmd == "update_write":
                return up.write_chunk(req.get("filename", ""), req.get("data_b64", ""), bool(req.get("append", False)))
            if cmd == "update_commit":
                res = up.commit(
                    req.get("hashes"),
                    on_file=lambda _name: self._feed_watchdog_if_healthy(time.ticks_ms()),
                )
                if res.get("ok") and req.get("reset", True) and _machine_mod is not None and hasattr(_machine_mod, "reset"):
                    asyncio.create_task(self._delayed_reset(300))
                return res
            if cmd == "update_confirm":
                res = up.confirm()
                if res.get("ok"):
                    self._update_confirmed = True
                    self.is_pending_update = False
                return res
            res = up.rollback()
            if res.get("ok") and req.get("reset", True) and _machine_mod is not None and hasattr(_machine_mod, "reset"):
                asyncio.create_task(self._delayed_reset(300))
            return res
        return {"ok": False, "error": "unknown_cmd", "cmd": cmd}

    async def _delayed_reset(self, delay_ms=300):
        await asyncio.sleep_ms(delay_ms)
        if _machine_mod is not None and hasattr(_machine_mod, "reset"):
            _machine_mod.reset()

    def init_watchdog(self):
        """Enable the RP2040 8 s hardware watchdog when available and enabled in config."""
        if not getattr(config, "WATCHDOG_ENABLED", True):
            return None
        mod = sys.modules.get("machine") or _machine_mod
        if mod is None or not hasattr(mod, "WDT"):
            return None
        timeout_ms = min(8388, max(1000, int(getattr(config, "WATCHDOG_TIMEOUT_MS", WDT_TIMEOUT_MS))))
        now = time.ticks_ms()
        self._uart_pump_ms = now
        self._usb_rpc_ms = now
        self._wdt = mod.WDT(timeout=timeout_ms)
        return self._wdt

    def _wdt_tasks_fresh(self, now_ms):
        max_age = int(getattr(config, "WATCHDOG_TASK_MAX_AGE_MS", WDT_TASK_MAX_AGE_MS))
        uart_age = max(0, time.ticks_diff(now_ms, self._uart_pump_ms))
        usb_age = max(0, time.ticks_diff(now_ms, self._usb_rpc_ms))
        return uart_age <= max_age and usb_age <= max_age

    def _feed_watchdog_if_healthy(self, now_ms):
        if self._wdt is not None and self._wdt_tasks_fresh(now_ms):
            self._wdt.feed()
            return True
        return False

    def _pump_uart_once(self):
        now_ms = time.ticks_ms()
        self._uart_pump_ms = now_ms
        avail = self.uart.any()
        if not avail:
            return 0
        take = avail if avail < 1024 else 1024
        wrote = 0
        if hasattr(self.uart, "readinto"):
            n = self.uart.readinto(self._rx_mv[:take])
            if n:
                self.log.write(self._rx_buf, n)
                wrote = n
        else:
            chunk = self.uart.read(take)
            if chunk:
                self.log.write(chunk)
                wrote = len(chunk)
        if wrote:
            prev_total = self._last_serial_total
            if self.log.last_boot_banner_offset > prev_total:
                if self.power_state is not None:
                    self.power_state.on_unannounced_restart(now_ms)
                if self.blackbox is not None:
                    self.blackbox.reset_incident()
                if self.auto_restart is not None:
                    self.auto_restart.reset_incident()
                if self.link is not None:
                    self.link.hello_build = None
                    self.link.hello_protocol = None
                self._serial_panic_pending = False
                self.last_event = "unannounced_restart"
            if self.timeline is not None:
                self.timeline.note_serial(now_ms)
            if self.log.panic_count > 0 and self.blackbox is not None:
                if self.log.last_panic_offset > prev_total:
                    panic_high = bool(
                        self.expansion is not None
                        and self.expansion.enabled
                        and self.expansion.panic is not None
                        and self.expansion.panic.value()
                    )
                    hb_toggling = (
                        self.power_state.heartbeat_toggling(now_ms)
                        if self.power_state is not None
                        else False
                    )
                    if panic_high or not hb_toggling:
                        self.blackbox.arm("panic", now_ms)
                    else:
                        # Defer text-triggered arming while H toggles; clear on next H edge.
                        self._serial_panic_pending = True
                        self._serial_panic_hb_edges = self.power_state._hb_edges
            self._last_serial_total = self.log.total
        return wrote

    async def uart_pump_task(self):
        while True:
            self._pump_uart_once()
            await asyncio.sleep_ms(10)

    async def _handle_rpc_line(self, raw_line):
        gc.collect()
        req = None
        req_id = None
        try:
            req = json.loads(raw_line)
            if isinstance(req, dict):
                req_id = req.get("id")
            resp = await self.handle_command(req, local=True)
            return self._serialize_rpc_response(req, resp, req_id)
        except Exception as exc:
            if isinstance(exc, MemoryError):
                gc.collect()
            err_resp = {"ok": False, "error": repr(exc)}
            if req_id is not None:
                err_resp["id"] = req_id
            try:
                return json.dumps(err_resp)
            except MemoryError:
                gc.collect()
                return _oom_json_line(req_id).rstrip("\n")

    def _status_snapshot(self):
        now_ms = time.ticks_ms()
        pi_state, power_evidence = self.refresh_pi_state(now_ms)
        if not config.PWR_SENSE_ENABLED and self.power_state is None:
            power_evidence = "unavailable"
        return (
            now_ms,
            gc.mem_free() if hasattr(gc, "mem_free") else None,
            pi_state,
            self.pwr.sense_power_on(),
            power_evidence,
            self.power_state.sleep_mode if self.power_state is not None else None,
            self.log.total,
            self.log.last_rx_age_ms(),
            self.log.cleared_offset,
            self.log.clear_count,
            self.log.panic_count,
            self.log.last_panic_offset,
        )

    def _iter_status_json(self, req_id=None, snap=None):
        """Yield status JSON field-by-field in exact status_dict() order without one big dict/str."""
        if snap is None:
            snap = self._status_snapshot()
        (
            now_ms, heap_free, pi_state, pi_power_on, power_evidence, sleep_mode,
            rx_total, rx_age, cleared_off, clear_cnt, panic_cnt, last_panic_off,
        ) = snap
        yield "{"
        for c in _iter_json_field("ok", True, first=True):
            yield c
        for c in _iter_json_field("device", "malum-pico-bmc"):
            yield c
        for c in _iter_json_field("firmware", FIRMWARE_VERSION):
            yield c
        for c in _iter_json_field("text_filter", TEXT_FILTER):
            yield c
        for c in _iter_json_field("heap_free", heap_free):
            yield c
        for c in _iter_json_field("uptime_ms", time.ticks_diff(now_ms, self.boot_ms)):
            yield c
        for c in _iter_json_field("pi_state", pi_state):
            yield c
        for c in _iter_json_field("pi_power_on", pi_power_on):
            yield c
        for c in _iter_json_field("power_evidence", power_evidence):
            yield c
        for c in _iter_json_field("sleep_mode", sleep_mode):
            yield c
        for c in _iter_json_field("diagnostics", self.expansion_status()):
            yield c
        for c in _iter_json_field("link", self.link.status() if self.link is not None else None):
            yield c
        for c in _iter_json_field("blackbox", self.blackbox.status() if self.blackbox is not None else None):
            yield c
        yield ', "starts": ['
        if self.timeline is not None:
            first_start = True
            for item in self.timeline.starts:
                if not first_start:
                    yield ", "
                first_start = False
                for c in _iter_json_value(item):
                    yield c
        yield "]"
        ar_val = self.auto_restart.status(now_ms) if self.auto_restart is not None else None
        for c in _iter_json_field("auto_restart", ar_val):
            yield c
        for c in _iter_json_field("last_event", self.last_event):
            yield c
        for c in _iter_json_field("pwr_btn_pressed", self.pwr.pressed):
            yield c
        for c in _iter_json_field(
            "pwr_driver_mode",
            "active_high_transistor" if config.PWR_BTN_ACTIVE_HIGH_DRIVER else "open_drain",
        ):
            yield c
        for c in _iter_json_field("last_power_action", self.pwr.last_action):
            yield c
        for c in _iter_json_field("power_busy", self.pwr._job_busy):
            yield c
        for c in _iter_json_field("power_job", self.pwr.job_summary()):
            yield c
        for c in _iter_json_field("uart_baud", config.UART_BAUD):
            yield c
        for c in _iter_json_field("uart_rx_total", rx_total):
            yield c
        for c in _iter_json_field("uart_rx_age_ms", rx_age):
            yield c
        for c in _iter_json_field("uart_cleared_offset", cleared_off):
            yield c
        for c in _iter_json_field("uart_clear_count", clear_cnt):
            yield c
        for c in _iter_json_field("panic_count", panic_cnt):
            yield c
        for c in _iter_json_field("last_panic_offset", last_panic_off):
            yield c
        for c in _iter_json_field("wifi_ip", self.wifi_ip):
            yield c
        for c in _iter_json_field("wifi", self._wifi.public_status() if self._wifi is not None else None):
            yield c
        for c in _iter_json_field("update_pending", self.is_pending_update and not self._update_confirmed):
            yield c
        for c in _iter_json_field("watchdog_active", self._wdt is not None):
            yield c
        for c in _iter_json_field("task_errors", self.task_errors):
            yield c
        for c in _iter_json_field("bootsel_events", self.bootsel_events):
            yield c
        for c in _iter_json_field("last_bootsel_action", self.last_bootsel_action):
            yield c
        yield ', "pins": {'
        for c in _iter_json_field("uart_tx_gp", config.UART_TX_PIN, first=True):
            yield c
        for c in _iter_json_field("uart_rx_gp", config.UART_RX_PIN):
            yield c
        for c in _iter_json_field("pwr_btn_gp", config.PWR_BTN_PIN):
            yield c
        for c in _iter_json_field("pwr_sense_gp", config.PWR_SENSE_PIN if config.PWR_SENSE_ENABLED else None):
            yield c
        yield "}"
        if req_id is not None:
            for c in _iter_json_field("id", req_id):
                yield c
        yield "}"

    def _iter_timeline_json(self, req_id=None):
        """Yield timeline JSON directly from self.timeline.starts without copying the list."""
        yield '{"ok": true, "starts": ['
        if self.timeline is not None:
            first = True
            for item in self.timeline.starts:
                if not first:
                    yield ", "
                first = False
                for c in _iter_json_value(item):
                    yield c
        yield "]"
        if req_id is not None:
            for c in _iter_json_field("id", req_id):
                yield c
        yield "}"

    def _uart_read_snapshot(self, since, max_bytes):
        chunk_limit = max(1, min(self._uart_read_cap, int(max_bytes)))
        oldest = max(self.log.cleared_offset, self.log.total - self.log._size)
        dropped = 0
        eff_since = since
        if eff_since < oldest:
            dropped = oldest - eff_since
            eff_since = oldest
        avail = max(0, self.log.total - eff_since)
        take = avail if avail < chunk_limit else chunk_limit
        nxt = eff_since + take
        return (
            since, eff_since, take, nxt, dropped,
            self.log.total, self.log.last_rx_age_ms(), self.log.panic_count,
        )

    def _iter_uart_read_json(self, since, max_bytes, req_id=None, snap=None):
        """Yield uart_read JSON in <= 40-byte slices (<= 242-byte JSON chunks)."""
        if snap is None:
            snap = self._uart_read_snapshot(since, max_bytes)
        since_val, eff_since, take, nxt, dropped, total, rx_age, panic_cnt = snap
        yield "{"
        for c in _iter_json_field("ok", True, first=True):
            yield c
        for c in _iter_json_field("since", since_val):
            yield c
        for c in _iter_json_field("next", nxt):
            yield c
        for c in _iter_json_field("dropped", dropped):
            yield c
        for c in _iter_json_field("total", total):
            yield c
        for c in _iter_json_field("uart_rx_age_ms", rx_age):
            yield c
        for c in _iter_json_field("panic_count", panic_cnt):
            yield c
        yield ', "data": "'
        cursor = eff_since
        rem = take
        while rem > 0:
            step = _JSON_STR_SLICE if rem > _JSON_STR_SLICE else rem
            n_got, nxt_cur, _ = self.log.read_into(cursor, self._stream_mv, step)
            if n_got <= 0:
                break
            piece = _sanitize_ascii_to_str(self._stream_buf, self._stream_mv, n_got)
            yield json.dumps(piece)[1:-1]
            cursor = nxt_cur
            rem -= n_got
        yield '"'
        if req_id is not None:
            for c in _iter_json_field("id", req_id):
                yield c
        yield "}"

    async def _run_report_for_stream(self, req):
        """Pulse D wire once and wait for link report without allocating report_text str."""
        wait_ms = max(0, min(5000, int(req.get("wait_ms", 1500))))
        pulse_ms = max(100, min(500, int(req.get("pulse_ms", 250))))
        if self.link is not None:
            self.link.clear_report_text()
        res = await self.pulse_d_wire(pulse_ms, "report")
        if not res.get("ok"):
            return res, None, None
        if self.link is not None and wait_ms > 0:
            deadline = time.ticks_add(time.ticks_ms(), wait_ms)
            while time.ticks_diff(deadline, time.ticks_ms()) > 0:
                self.link.poll(time.ticks_ms())
                if self.link._report_crc_ok is not None:
                    break
                await asyncio.sleep_ms(20)
            return res, self.link._report_len, self.link._report_crc_ok
        return res, None, None

    def _iter_report_json(self, res, report_len, report_crc_ok, req_id=None):
        """Yield report JSON, reading report_text directly from link._report_buf."""
        yield "{"
        first = True
        for k, v in res.items():
            for c in _iter_json_field(str(k), v, first=first):
                yield c
            first = False
        if report_len is not None and self.link is not None:
            yield ', "report_text": '
            for c in _iter_json_bytes_utf8(memoryview(self.link._report_buf), report_len):
                yield c
            for c in _iter_json_field("report_crc_ok", report_crc_ok):
                yield c
        if req_id is not None:
            for c in _iter_json_field("id", req_id):
                yield c
        yield "}"

    def _iter_blackbox_list_json(self, req_id=None):
        if self.blackbox is None:
            err = {"ok": False, "error": "blackbox_unavailable"}
            if req_id is not None:
                err["id"] = req_id
            for c in _iter_json_value(err):
                yield c
            return
        for c in self.blackbox.iter_list_records_json(_iter_json_value, req_id=req_id):
            yield c

    def _iter_blackbox_read_json(self, req, req_id=None):
        if self.blackbox is None:
            err = {"ok": False, "error": "blackbox_unavailable"}
            if req_id is not None:
                err["id"] = req_id
            for c in _iter_json_value(err):
                yield c
            return
        for c in self.blackbox.iter_read_record_json(
            _iter_json_value,
            rec_id=req.get("id"),
            offset=int(req.get("offset", 0)),
            max_bytes=int(req.get("max_bytes", 2048)),
            req_id=req_id,
        ):
            yield c

    def _iter_diag_trace_read_json(self, req, local, req_id=None):
        if self.expansion is None or not self.expansion.enabled:
            err = {"ok": False, "error": "expansion_disabled"}
            if req_id is not None:
                err["id"] = req_id
            for c in _iter_json_value(err):
                yield c
            return
        if not local:
            err = {"ok": False, "error": "usb_only"}
            if req_id is not None:
                err["id"] = req_id
            for c in _iter_json_value(err):
                yield c
            return
        if self.expansion.trace is None:
            err = {"ok": False, "error": "trace_unavailable", "detail": self.expansion.trace_error}
            if req_id is not None:
                err["id"] = req_id
            for c in _iter_json_value(err):
                yield c
            return
        for c in self.expansion.trace.iter_read_json(req, _iter_json_value, req_id=req_id):
            yield c

    async def _prepare_stream_answer(self, req, req_id, local=False):
        """Run any side-effecting step ONCE and return a repeatable chunk-generator factory."""
        if not isinstance(req, dict):
            err = {"ok": False, "error": "invalid_request"}
            if req_id is not None:
                err["id"] = req_id
            return lambda: _iter_json_value(err)
        cmd = req.get("cmd", "")
        if cmd == "status":
            snap = self._status_snapshot()
            return lambda: self._iter_status_json(req_id=req_id, snap=snap)
        if cmd == "timeline":
            return lambda: self._iter_timeline_json(req_id=req_id)
        if cmd == "uart_read":
            since = int(req.get("since", max(0, self.log.total - 4096)))
            max_bytes = max(1, min(8192, int(req.get("max_bytes", 4096))))
            snap = self._uart_read_snapshot(since, max_bytes)
            return lambda: self._iter_uart_read_json(since, max_bytes, req_id=req_id, snap=snap)
        if cmd == "report":
            res, rlen, rcrc = await self._run_report_for_stream(req)
            return lambda: self._iter_report_json(res, rlen, rcrc, req_id=req_id)
        if cmd == "blackbox_list":
            return lambda: self._iter_blackbox_list_json(req_id=req_id)
        if cmd == "blackbox_read":
            return lambda: self._iter_blackbox_read_json(req, req_id=req_id)
        if cmd == "diag_trace_read":
            return lambda: self._iter_diag_trace_read_json(req, local, req_id=req_id)
        resp = await self.handle_command(req, local=local)
        return lambda: _iter_json_value(resp)

    async def _stream_rpc_line(self, raw_line, emit):
        """Parse and stream one USB RPC answer in <= 256-byte pieces, retrying once on MemoryError."""
        gc.collect()
        req = None
        req_id = None
        wrote_any = False
        try:
            req = json.loads(raw_line)
            if isinstance(req, dict):
                req_id = req.get("id")
            make_chunks = await self._prepare_stream_answer(req, req_id, local=True)
            for attempt in range(2):
                try:
                    for piece in make_chunks():
                        if piece:
                            wrote_any = True
                            emit(piece)
                    return
                except MemoryError:
                    gc.collect()
                    if wrote_any:
                        emit("\n")
                        wrote_any = False
                    if attempt == 1:
                        raise
        except MemoryError:
            gc.collect()
            if wrote_any:
                emit("\n")
            emit(_oom_json_line(req_id).rstrip("\n"))
        except Exception as exc:
            if wrote_any:
                emit("\n")
            err_resp = {"ok": False, "error": repr(exc)}
            if req_id is not None:
                err_resp["id"] = req_id
            try:
                for piece in _iter_json_value(err_resp):
                    emit(piece)
            except MemoryError:
                gc.collect()
                emit(_oom_json_line(req_id).rstrip("\n"))

    async def usb_rpc_task(self):
        poll = uselect.poll()
        poll.register(sys.stdin, uselect.POLLIN)
        pos = 0
        cap = len(self._rpc_line_buf)
        while True:
            self._usb_rpc_ms = time.ticks_ms()
            ready = False
            for _ in poll.ipoll(0):  # does not allocate, unlike poll()
                ready = True
            if ready:
                ch = sys.stdin.read(1)
                if ch:
                    if ch in ("\n", "\r"):
                        if pos > 0:
                            raw_line = bytes(self._rpc_line_mv[:pos]).decode("utf-8", "ignore").strip()
                            pos = 0
                            if raw_line:
                                await self._stream_rpc_line(raw_line, sys.stdout.write)
                                sys.stdout.write("\n")
                    else:
                        enc = ch.encode("utf-8")
                        if pos + len(enc) <= cap:
                            self._rpc_line_mv[pos:pos + len(enc)] = enc
                            pos += len(enc)
            else:
                await asyncio.sleep_ms(USB_IDLE_MS)

    def _tick_monitor(self, now_ms):
        """One monitoring step: link poll, power state, delayed black box write, auto-restart, WDT."""
        if self.link is not None:
            self.link.poll(now_ms)
        pi_state, evidence = self.refresh_pi_state(now_ms)
        hb_toggling = self.power_state.heartbeat_toggling(now_ms) if self.power_state is not None else False
        if self._serial_panic_pending and self.power_state is not None:
            if self.power_state._hb_edges > self._serial_panic_hb_edges:
                self._serial_panic_pending = False
            elif pi_state == "panicked" or not hb_toggling:
                if self.blackbox is not None:
                    self.blackbox.arm("panic", now_ms)
                self._serial_panic_pending = False
        if self.blackbox is not None:
            if pi_state in ("panicked", "frozen"):
                self.blackbox.arm("panic" if pi_state == "panicked" else "freeze", now_ms)
            elif pi_state in ("running", "off"):
                self.blackbox.reset_incident()
                if pi_state == "running" and self.link is not None:
                    self.link.clear_panic_text()  # saved by now; the next record must not get it
            if not hb_toggling and self.blackbox.should_write_now(now_ms, self.log.last_rx_age_ms()):
                stages = []
                if self.timeline is not None and self.timeline.last_start() is not None:
                    stages = self.timeline.last_start().get("stages", [])
                panic_data = self.link.panic_data() if self.link is not None else None
                panic_crc = self.link._panic_crc_ok if self.link is not None else None
                numbers = self.link.numbers if self.link is not None else None
                self._feed_watchdog_if_healthy(now_ms)
                try:
                    self.blackbox.write_snapshot(
                        now_ms,
                        self.blackbox._pending_reason or pi_state,
                        pi_state,
                        evidence,
                        self.log,
                        panic_data=panic_data,
                        panic_crc_ok=panic_crc,
                        stages=stages,
                        numbers=numbers,
                    )
                    self.last_event = "blackbox_written"
                except Exception:
                    pass
        self._feed_watchdog_if_healthy(now_ms)
        if self.auto_restart is not None:
            bb_done = self.blackbox.is_written_for_incident() if self.blackbox is not None else True
            ann = self.power_state.announced_state if self.power_state is not None else None
            hello_seen = self.power_state.hello_seen if self.power_state is not None else False
            if self.auto_restart.check(now_ms, pi_state, ann, bb_done, hello_seen=hello_seen):
                if not self.pwr._job_busy:
                    self.auto_restart.record_restart(now_ms)
                    self.last_event = "auto_restart"
                    return True
        return False

    async def monitor_task(self):
        while True:
            if self._tick_monitor(time.ticks_ms()):
                self.pwr.start_job("cycle")
            await asyncio.sleep_ms(20)

    async def led_task(self):
        """LED patterns: slow breathing=asleep, steady=running, fast=frozen/panicked, off=off."""
        breath_steps = (1, 2, 4, 7, 10, 7, 4, 2, 1, 0)
        step = 0
        blink = 0
        while True:
            if self._morse_busy:
                await asyncio.sleep_ms(50)
                continue
            state = self.power_state.pi_state if self.power_state is not None else "unknown"
            if state == "off":
                self.led.value(0)
                await asyncio.sleep_ms(200)
            elif state == "running":
                self.led.value(1)
                await asyncio.sleep_ms(200)
            elif state in ("frozen", "panicked"):
                blink ^= 1
                self.led.value(blink)
                await asyncio.sleep_ms(125)
            elif state == "asleep":
                # Software breathing compatible with Pico W CYW43 LED (no HW PWM).
                duty = breath_steps[step]
                step = (step + 1) % len(breath_steps)
                if duty > 0:
                    self.led.value(1)
                    await asyncio.sleep_ms(duty * 15)
                if duty < 10:
                    self.led.value(0)
                    await asyncio.sleep_ms((10 - duty) * 15)
            else:
                blink ^= 1
                self.led.value(blink)
                await asyncio.sleep_ms(500)

    async def update_confirm_task(self):
        """If running a pending A/B update, auto-rollback after 90 s without USB confirm."""
        if not self.is_pending_update:
            return
        deadline = time.ticks_add(self.boot_ms, UPDATE_CONFIRM_TIMEOUT_MS)
        while not self._update_confirmed:
            if time.ticks_diff(deadline, time.ticks_ms()) <= 0:
                up = self._get_updater()
                up.rollback()
                if _machine_mod is not None and hasattr(_machine_mod, "reset"):
                    _machine_mod.reset()
                return
            await asyncio.sleep_ms(500)

    async def bootsel_task(self):
        """Runtime BOOTSEL physical operator button:
        - Short tap (<1.2s): blink Pi 5 state in Morse ('ON' / 'OFF' / 'PNC')
        - Double tap: soft power-button tap to Pi 5 J2
        - Long hold (>=2.8s): emergency hard power-cycle of Pi 5!
        """
        if rp2 is None or config.BOOTSEL_POLL_MS <= 0:
            return
        last_tap_ms = 0
        while True:
            if (self.expansion is not None and self.expansion.trace is not None
                    and self.expansion.trace.busy):
                await asyncio.sleep_ms(config.BOOTSEL_POLL_MS)
                continue
            if rp2.bootsel_button():
                t0 = time.ticks_ms()
                while rp2.bootsel_button():
                    await asyncio.sleep_ms(100)
                held = time.ticks_diff(time.ticks_ms(), t0)
                self.bootsel_events += 1
                if held >= 2800:
                    self.last_bootsel_action = "hard_power_cycle"
                    asyncio.create_task(self.pwr.power_cycle())
                    asyncio.create_task(self.blink_morse("RST", 90))
                else:
                    now = time.ticks_ms()
                    if last_tap_ms and time.ticks_diff(now, last_tap_ms) < 1200:
                        last_tap_ms = 0
                        self.last_bootsel_action = "soft_power_tap"
                        asyncio.create_task(self.pwr.power_soft_off())
                        asyncio.create_task(self.blink_morse("PWR", 90))
                    else:
                        last_tap_ms = now
                        self.last_bootsel_action = "status_morse"
                        pi_state, _ = self.refresh_pi_state()
                        tag = "PNC" if (self.log.panic_count or pi_state == "panicked") else (
                            "ON" if pi_state == "running" else ("OFF" if pi_state == "off" else "UNK")
                        )
                        asyncio.create_task(self.blink_morse(tag, 100))
            await asyncio.sleep_ms(config.BOOTSEL_POLL_MS)

    def _check_http_auth(self, headers):
        provided = headers.get("x-api-token") or headers.get("authorization") or ""
        if self._wifi is not None and self._wifi.has_token():
            return self._wifi.check_token(provided)
        if config.API_TOKEN:
            from wifi_web import const_time_eq
            if provided.startswith("Bearer "):
                provided = provided[7:].strip()
            return const_time_eq(provided, config.API_TOKEN)
        return False

    async def _http_handle(self, reader, writer):
        payload = {}
        try:
            req_line = await asyncio.wait_for(reader.readline(), 5)
            if not req_line:
                return
            parts = req_line.decode("latin1").strip().split()
            if len(parts) < 2:
                return
            method, target = parts[0], parts[1]
            headers = {}
            while True:
                h = await asyncio.wait_for(reader.readline(), 5)
                if not h or h in (b"\r\n", b"\n"):
                    break
                hs = h.decode("latin1").strip()
                if ":" in hs:
                    k, v = hs.split(":", 1)
                    headers[k.strip().lower()] = v.strip()

            clen = int(headers.get("content-length", "0"))
            body = b""
            if clen > 0:
                body = await asyncio.wait_for(reader.readexactly(min(clen, 8192)), 5)

            path, query = (target.split("?", 1) + [""])[:2]
            qparams = {}
            if query:
                for kv in query.split("&"):
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        qparams[k] = v

            if body:
                try:
                    payload = json.loads(body.decode("utf-8"))
                except Exception:
                    payload = {"data": body.decode("latin1")}

            # Mobile read-only status page (no token required, never leaks password/token).
            if method == "GET" and path == "/":
                gc.collect()
                from wifi_web import iter_mobile_page_from_bmc
                now_ms = time.ticks_ms()
                total_len = 0
                for attempt in range(2):
                    try:
                        total_len = 0
                        for chunk in iter_mobile_page_from_bmc(self, now_ms=now_ms):
                            total_len += len(chunk.encode("utf-8"))
                        break
                    except MemoryError:
                        gc.collect()
                        if attempt == 1:
                            raise
                hdr = (
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: text/html; charset=utf-8\r\n"
                    "Connection: close\r\n"
                    "Content-Length: %d\r\n\r\n" % total_len
                ).encode("ascii")
                writer.write(hdr)
                await writer.drain()
                for chunk in iter_mobile_page_from_bmc(self, now_ms=now_ms):
                    writer.write(chunk.encode("utf-8"))
                    await writer.drain()
                return

            read_only_get = method == "GET" and path in ("/status", "/timeline", "/blackbox")
            read_only_rpc = (
                method == "POST"
                and path == "/rpc"
                and isinstance(payload, dict)
                and payload.get("cmd") in (
                    "status", "ping", "uart_read", "link_status", "timeline",
                    "blackbox_list", "blackbox_read", "diag_status",
                    "auto_restart_status", "wifi_status", "update_status",
                )
            )
            has_any_token = bool(config.API_TOKEN) or (self._wifi is not None and self._wifi.has_token())
            needs_auth = (not read_only_get and not read_only_rpc) and (has_any_token or method == "POST")
            if needs_auth and not self._check_http_auth(headers):
                writer.write(
                    b"HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n"
                    b"Connection: close\r\n\r\n{\"ok\":false,\"error\":\"unauthorized\"}"
                )
                await writer.drain()
                return

            gc.collect()
            if method == "GET" and path == "/status":
                req = {"cmd": "status"}
            elif method == "GET" and path == "/timeline":
                req = {"cmd": "timeline"}
            elif method == "GET" and path == "/blackbox":
                req = {"cmd": "blackbox_list"}
            elif method == "GET" and path == "/uart":
                req = {
                    "cmd": "uart_read",
                    "since": int(qparams.get("since", max(0, self.log.total - 4096))),
                    "max_bytes": int(qparams.get("max_bytes", 4096)),
                }
            elif method == "POST" and path == "/uart":
                req = {"cmd": "uart_write", "data": payload.get("data", "")}
            elif method == "POST" and path == "/uart/clear":
                req = {"cmd": "uart_clear"}
            elif method == "POST" and path == "/uart/wait":
                payload["cmd"] = "uart_wait"
                req = payload
            elif method == "POST" and path == "/power/on":
                req = {"cmd": "power_on"}
            elif method == "POST" and path == "/power/off":
                req = {"cmd": "power_off"}
            elif method == "POST" and path == "/power/hard_off":
                req = {"cmd": "power_hard_off"}
            elif method == "POST" and path == "/power/cycle":
                req = {"cmd": "power_cycle"}
            elif method == "POST" and path == "/power/press":
                req = {"cmd": "power_press", "ms": payload.get("ms", config.PWR_TAP_MS)}
            elif method == "POST" and path == "/morse":
                req = {"cmd": "morse", "text": payload.get("text", "OK"), "unit_ms": payload.get("unit_ms", 110)}
            elif method == "POST" and path == "/rpc":
                req = payload
            else:
                req = None

            req_id = payload.get("id") if isinstance(payload, dict) else None
            if req is None:
                not_found = {"ok": False, "error": "not_found", "path": path}
                make_chunks = lambda: _iter_json_value(not_found)  # noqa: E731
            else:
                make_chunks = await self._prepare_stream_answer(req, req_id, local=False)

            total_len = 0
            for attempt in range(2):
                try:
                    total_len = 0
                    for piece in make_chunks():
                        total_len += len(piece.encode("utf-8"))
                    break
                except MemoryError:
                    gc.collect()
                    if attempt == 1:
                        raise

            hdr = (
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Connection: close\r\n"
                "Content-Length: %d\r\n\r\n" % total_len
            ).encode("ascii")
            writer.write(hdr)
            await writer.drain()
            for piece in make_chunks():
                writer.write(piece.encode("utf-8"))
                await writer.drain()
        except MemoryError:
            gc.collect()
            try:
                err_id = payload.get("id") if isinstance(payload, dict) else None
            except Exception:
                err_id = None
            try:
                out = _oom_json_line(err_id).encode("ascii")
                hdr = (
                    "HTTP/1.1 500 Internal Server Error\r\n"
                    "Content-Type: application/json\r\n"
                    "Connection: close\r\n"
                    "Content-Length: %d\r\n\r\n" % len(out)
                ).encode("ascii")
                writer.write(hdr)
                writer.write(out)
                await writer.drain()
            except Exception:
                pass
        except Exception:
            pass
        finally:
            try:
                await writer.aclose()
            except Exception:
                pass

    def _has_wifi_settings(self):
        import os as _os

        try:
            _os.stat(self._wifi_settings_path or "/wifi_settings.json")
            return True
        except OSError:
            return False

    async def wifi_task(self):
        if network is None:
            return
        # Load wifi_web lazily: only once Wi-Fi settings exist or WIFI_SSID is set.
        # Keep looking, so the first "wifi set" works without restarting the Pico.
        while not config.WIFI_SSID and not self._has_wifi_settings():
            await asyncio.sleep_ms(2000)
        wm = self._get_wifi()
        await wm.run()

    async def _guarded_task(self, name, coro_fn, pause_ms=1000):
        """Guard a background task so no exception (including MemoryError) kills it silently."""
        while True:
            try:
                await coro_fn()
                return
            except KeyboardInterrupt:
                raise
            except Exception as exc:
                if isinstance(exc, MemoryError):
                    gc.collect()
                rec = self.task_errors.get(name)
                if rec is None:
                    rec = {"count": 0, "last_error": None, "last_error_ms": None}
                    self.task_errors[name] = rec
                rec["count"] += 1
                try:
                    rec["last_error"] = repr(exc)[:160]
                except MemoryError:
                    gc.collect()
                    rec["last_error"] = "MemoryError"
                rec["last_error_ms"] = time.ticks_ms()
                await asyncio.sleep_ms(pause_ms)

    async def run(self):
        self.init_watchdog()
        asyncio.create_task(self._guarded_task("uart_pump", self.uart_pump_task, pause_ms=100))
        asyncio.create_task(self._guarded_task("usb_rpc", self.usb_rpc_task, pause_ms=100))
        asyncio.create_task(self._guarded_task("monitor", self.monitor_task, pause_ms=100))
        asyncio.create_task(self._guarded_task("led", self.led_task, pause_ms=500))
        asyncio.create_task(self._guarded_task("bootsel", self.bootsel_task, pause_ms=500))
        asyncio.create_task(self._guarded_task("wifi", self.wifi_task, pause_ms=2000))
        if self.is_pending_update:
            asyncio.create_task(self._guarded_task("update_confirm", self.update_confirm_task, pause_ms=500))
        if self.expansion is not None:
            asyncio.create_task(self._guarded_task("expansion", self.expansion.run, pause_ms=200))
        while True:
            await asyncio.sleep(10)


def run_app(is_pending=False, state_path="/boot_state.json"):
    _configure_gc()
    bmc = PicoBMC(is_pending_update=is_pending, state_path=state_path)
    try:
        asyncio.run(bmc.run())
    except KeyboardInterrupt:
        disable_watchdog()
        raise


if __name__ == "__main__":
    run_app()
