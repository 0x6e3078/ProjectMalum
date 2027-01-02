"""Optional low-rate GPIO diagnostics; timing capture is isolated in trace_capture."""
import time
import uasyncio as asyncio
from machine import Pin

SCHEMA = 1
HEARTBEAT_TIMEOUT_MS = 2000
POLL_MS = 50
MAX_AGE_MS = 86400000


class Expansion:
    def __init__(self, cfg, on_trace_acquire=None, on_trace_release=None):
        self.cfg = cfg
        self.enabled = bool(getattr(cfg, "EXPANSION_ENABLED", False))
        self.request_enabled = False
        self.trace = None
        self.trace_error = None
        self.heartbeat = None
        self.panic = None
        self.request = None
        self.edges = 0
        self.age_ms = None
        self.max_poll_gap_ms = 0
        self.last_poll = None
        self.last_level = None
        self.panic_seen = False
        self.request_busy = False
        self.request_count = 0
        if not self.enabled:
            return
        # Fixed pin map: no arbitrary remote GPIO writes.
        used = (cfg.UART_TX_PIN, cfg.UART_RX_PIN, cfg.PWR_BTN_PIN, cfg.PWR_SENSE_PIN)
        if any(p in (4, 5, 6, 7, 8) for p in used):
            raise ValueError("expansion_pin_conflict")
        self.heartbeat = Pin(4, Pin.IN, Pin.PULL_DOWN)
        self.request = Pin(5, Pin.IN)  # Hi-Z at rest; target supplies pull-up.
        self.panic = Pin(6, Pin.IN, Pin.PULL_DOWN)
        self.a = Pin(7, Pin.IN, Pin.PULL_DOWN)
        self.b = Pin(8, Pin.IN, Pin.PULL_DOWN)
        self.request_enabled = bool(getattr(cfg, "EXPANSION_REQUEST_ENABLED", False))
        if getattr(cfg, "EXPANSION_TRACE_ENABLED", False):
            if cfg.WIFI_SSID:
                self.trace_error = "trace_requires_usb_only"
            else:
                try:
                    from trace_capture import TraceCapture
                    self.trace = TraceCapture(
                        self.a,
                        on_acquire=on_trace_acquire,
                        on_release=on_trace_release,
                    )
                except (ImportError, RuntimeError, ValueError, OSError) as exc:
                    self.trace_error = repr(exc)

    async def pulse_request(self, duration_ms=250):
        """Pull D (GP5) low open-drain for duration_ms (clamped 100..500 ms), never high."""
        if not self.enabled or self.request is None:
            return {"ok": False, "error": "expansion_disabled"}
        if self.request_busy:
            return {"ok": False, "error": "request_busy"}
        dur = max(100, min(500, int(duration_ms)))
        self.request_busy = True
        try:
            self.request.init(Pin.OUT, value=0)
            await asyncio.sleep_ms(dur)
            self.request_count = min(self.request_count + 1, 0x3FFFFFFF)
            return {"ok": True, "pulse_ms_requested": dur, "request_count": self.request_count}
        finally:
            self.request.init(Pin.IN)
            self.request_busy = False

    def sample(self, now):
        level = self.heartbeat.value()
        if self.last_poll is not None:
            gap = max(0, time.ticks_diff(now, self.last_poll))
            self.max_poll_gap_ms = max(self.max_poll_gap_ms, gap)
            if self.age_ms is not None:
                self.age_ms = min(MAX_AGE_MS, self.age_ms + gap)
            # A sampling outage does not prove either liveness or a hang.
            if gap > HEARTBEAT_TIMEOUT_MS:
                self.edges = 0
                self.age_ms = None
                self.last_level = None
        if self.last_level is not None and level != self.last_level:
            if self.age_ms is not None and self.age_ms > HEARTBEAT_TIMEOUT_MS:
                self.edges = 0
            self.edges = min(0x3fffffff, self.edges + 1)
            self.age_ms = 0
        self.last_level = level
        self.last_poll = now
        if self.panic.value():
            self.panic_seen = True

    async def run(self):
        while True:
            self.sample(time.ticks_ms())
            await asyncio.sleep_ms(POLL_MS)

    def status(self):
        if not self.enabled:
            return {"schema": SCHEMA, "enabled": False}
        age = self.age_ms
        gap = 0 if self.last_poll is None else max(0, time.ticks_diff(time.ticks_ms(), self.last_poll))
        if age is not None:
            age = min(MAX_AGE_MS, age + gap)
        state = "unknown"
        if age is not None and gap <= HEARTBEAT_TIMEOUT_MS:
            if age > HEARTBEAT_TIMEOUT_MS:
                state = "stale"
            elif self.edges >= 2:
                state = "active"
        return {
            "schema": SCHEMA, "enabled": True, "heartbeat": state,
            "heartbeat_edge_age_ms": age, "heartbeat_edges": self.edges,
            "poll_gap_max_ms": self.max_poll_gap_ms,
            "panic_marker_level": bool(self.panic.value()), "panic_marker_seen": self.panic_seen,
            "request_enabled": self.request_enabled, "request_level": bool(self.request.value()),
            "request_busy": self.request_busy, "request_count": self.request_count,
            "trace_available": self.trace is not None, "trace_error": self.trace_error,
        }

    async def dispatch(self, req, local=False):
        cmd = req.get("cmd")
        if cmd == "diag_status":
            out = dict(self.status())
            out["ok"] = True
            return out
        if not self.enabled:
            return {"ok": False, "error": "expansion_disabled"}
        if not local:
            return {"ok": False, "error": "usb_only"}
        if cmd == "diag_request":
            if not self.request_enabled or req.get("confirm") is not True:
                return {"ok": False, "error": "request_not_armed"}
            if self.request_busy:
                return {"ok": False, "error": "request_busy"}
            if self.status()["heartbeat"] != "active" or not self.request.value():
                return {"ok": False, "error": "target_not_ready"}
            self.request_busy = True
            try:
                self.request.init(Pin.OUT, value=0)
                await asyncio.sleep_ms(250)
                self.request_count = min(self.request_count + 1, 0x3fffffff)
                return {"ok": True, "pulse_ms_requested": 250,
                        "request_count": self.request_count, "target_acknowledged": False}
            finally:
                self.request.init(Pin.IN)
                self.request_busy = False
        if cmd == "diag_panic_clear":
            self.panic_seen = bool(self.panic.value())
            return {"ok": True, "panic_marker_seen": self.panic_seen}
        if cmd in ("diag_trace_start", "diag_trace_status", "diag_trace_read", "diag_trace_cancel"):
            if self.trace is None:
                return {"ok": False, "error": "trace_unavailable", "detail": self.trace_error}
            if cmd == "diag_trace_start":
                return self.trace.start(req)
            if cmd == "diag_trace_status":
                return self.trace.status(req)
            if cmd == "diag_trace_cancel":
                return self.trace.cancel(req)
            return self.trace.read(req)
        return {"ok": False, "error": "unknown_cmd", "cmd": cmd}
