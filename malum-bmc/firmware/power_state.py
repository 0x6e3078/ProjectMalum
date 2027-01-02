"""Power state machine (contract), startup timeline, and auto-restart policy."""
import time

try:
    import machine
except ImportError:
    machine = None

# RP2040 hardware register addresses (RP2040 Datasheet sections 2.3.1.7, 2.19.6.3)
SIO_GPIO_IN = 0xD0000004
PADS_BANK0_GPIO0 = 0x4001C004
PAD_IE = 0x40
PAD_PUE = 0x08
PAD_PDE = 0x04

HEARTBEAT_FREEZE_MS = 5000
GP1_OFF_MS = 1000
MAX_STARTS = 5
HOUR_MS = 3600000
DEFAULT_AUTORESTART_WAIT_MS = 30000
MAX_AUTORESTARTS_PER_HOUR = 3
# The kernel toggles H every 250 ms. A restart makes a few stray edges, so only a steady row is a heartbeat.
HEARTBEAT_ROW = 4
BUSY_GAP_MS = 1000  # not looking for this long (an update, a flash write) says nothing about the Pi
HEARTBEAT_GAP_MIN_MS = 100
HEARTBEAT_GAP_MAX_MS = 1000

STATE_NAMES = {
    1: "running",
    2: "sleeping_light",
    3: "sleeping_deep",
    4: "shutting_down",
    5: "restarting",
}


def configure_rx_pulldown(pin_num):
    """Enable GP1 pull-down in PADS_BANK0 without taking the pin from UART0."""
    if machine is None or not hasattr(machine, "mem32"):
        return False
    addr = PADS_BANK0_GPIO0 + 4 * int(pin_num)
    try:
        val = machine.mem32[addr]
        val = (val & ~PAD_PUE) | PAD_PDE | PAD_IE
        machine.mem32[addr] = val
        return True
    except (OSError, ValueError, TypeError, IndexError):
        return False


def read_gpio_in(pin_num):
    """Read live GPIO level from RP2040 SIO GPIO_IN without changing FUNCSEL."""
    if machine is None or not hasattr(machine, "mem32"):
        return None
    try:
        return (machine.mem32[SIO_GPIO_IN] >> int(pin_num)) & 1
    except (OSError, ValueError, TypeError, IndexError):
        return None


class StartupTimeline:
    """Tracks the last 5 Pi 5 startups (power tap, first serial, heartbeat, stages)."""

    def __init__(self, max_entries=MAX_STARTS):
        self._max = max_entries
        self._seq = 0
        self.starts = []
        self._current = None

    def begin_start(self, now_ms, from_power_tap=False):
        self._seq += 1
        entry = {
            "id": self._seq,
            "t0_ms": now_ms,
            "power_tap_ms": 0 if from_power_tap else None,
            "first_serial_ms": None,
            "first_heartbeat_ms": None,
            "stages": [],
            "hello": None,
        }
        self._current = entry
        self.starts.append(entry)
        if len(self.starts) > self._max:
            self.starts.pop(0)
        return entry

    def ensure_current(self, now_ms):
        if self._current is None:
            return self.begin_start(now_ms, from_power_tap=False)
        return self._current

    def note_serial(self, now_ms):
        cur = self.ensure_current(now_ms)
        if cur["first_serial_ms"] is None:
            cur["first_serial_ms"] = max(0, time.ticks_diff(now_ms, cur["t0_ms"]))

    def note_heartbeat(self, now_ms):
        cur = self.ensure_current(now_ms)
        if cur["first_heartbeat_ms"] is None:
            cur["first_heartbeat_ms"] = max(0, time.ticks_diff(now_ms, cur["t0_ms"]))

    def note_stage(self, stage, pi_ms, now_ms):
        cur = self.ensure_current(now_ms)
        pico_ms = max(0, time.ticks_diff(now_ms, cur["t0_ms"]))
        for item in cur["stages"]:
            if item["stage"] == stage:
                item["pi_ms"] = pi_ms
                item["pico_ms"] = pico_ms
                return
        if len(cur["stages"]) < 16:
            cur["stages"].append({"stage": stage, "pi_ms": pi_ms, "pico_ms": pico_ms})

    def note_hello(self, build_text, now_ms):
        cur = self.ensure_current(now_ms)
        cur["hello"] = build_text

    def close_current(self):
        self._current = None

    def last_start(self):
        return self.starts[-1] if self.starts else None

    def summary(self):
        return list(self.starts)


class AutoRestartPolicy:
    """Automatic restart on panic/freeze: OFF by default, max 3/hour, never during sleep."""

    def __init__(self, wait_ms=DEFAULT_AUTORESTART_WAIT_MS, max_per_hour=MAX_AUTORESTARTS_PER_HOUR):
        self.enabled = False
        self.wait_ms = int(wait_ms)
        self.max_per_hour = int(max_per_hour)
        self._history = []
        self._fault_since_ms = None
        self._acted_for_fault = False

    def set_config(self, enabled, wait_ms=None):
        self.enabled = bool(enabled)
        if wait_ms is not None:
            self.wait_ms = max(5000, min(600000, int(wait_ms)))
        if not self.enabled:
            self._fault_since_ms = None
            self._acted_for_fault = False

    def _prune(self, now_ms):
        kept = []
        for ts in self._history:
            if time.ticks_diff(now_ms, ts) < HOUR_MS:
                kept.append(ts)
        self._history = kept

    def restarts_last_hour(self, now_ms):
        self._prune(now_ms)
        return len(self._history)

    def reset_incident(self):
        self._fault_since_ms = None
        self._acted_for_fault = False

    def check(self, now_ms, pi_state, announced_state, blackbox_written, hello_seen=True):
        """Return True only when every safety condition for auto-restart is met."""
        if pi_state not in ("frozen", "panicked"):
            self._fault_since_ms = None
            self._acted_for_fault = False
            return False
        if not hello_seen:
            return False
        if announced_state in (2, 3):
            return False
        if not self.enabled:
            return False
        if self._acted_for_fault:
            return False
        if self._fault_since_ms is None:
            self._fault_since_ms = now_ms
            return False
        if not blackbox_written:
            return False
        if time.ticks_diff(now_ms, self._fault_since_ms) < self.wait_ms:
            return False
        self._prune(now_ms)
        if len(self._history) >= self.max_per_hour:
            return False
        return True

    def record_restart(self, now_ms):
        self._prune(now_ms)
        self._history.append(now_ms)
        self._acted_for_fault = True

    def status(self, now_ms):
        count = self.restarts_last_hour(now_ms)
        return {
            "enabled": self.enabled,
            "wait_ms": self.wait_ms,
            "max_per_hour": self.max_per_hour,
            "restarts_last_hour": count,
            "rate_limited": count >= self.max_per_hour,
            "fault_pending": self._fault_since_ms is not None and not self._acted_for_fault,
        }


class PowerStateTracker:
    """Concludes Pi 5 power/OS state strictly from contract wire evidence."""

    def __init__(self, rx_pin=1, timeline=None):
        self.rx_pin = rx_pin
        self.timeline = timeline if timeline is not None else StartupTimeline()
        self.rx_pulldown_configured = configure_rx_pulldown(rx_pin)
        self.pi_state = "unknown"
        self.power_evidence = "no_signal"
        self.sleep_mode = None  # "light" or "deep" when asleep
        self.announced_state = None
        self.announced_ms = None
        self._hb_edges_after_announce = 0
        self._last_hb_level = None
        self._hb_edges = 0
        self._hb_row = 0
        self._hb_toggled_since_power = False
        self._last_hb_edge_ms = None
        self._last_beat_ms = None
        self._gp1_low_since_ms = None
        self._prev_state = "unknown"
        self._last_look_ms = None
        self.hello_seen = False
        self._last_boot_banner_ms = None

    def on_hello_frame(self, now_ms=None):
        """Record that the running kernel speaks the BMC link protocol."""
        self.hello_seen = True

    def on_unannounced_restart(self, now_ms):
        """Reset per-boot state when serial shows firmware or loader startup banners."""
        had_progress = (
            self._hb_toggled_since_power
            or self._hb_edges > 0
            or self.hello_seen
            or self.announced_state is not None
        )
        cur = self.timeline._current
        recent_banner = (
            self._last_boot_banner_ms is not None
            and time.ticks_diff(now_ms, self._last_boot_banner_ms) < 5000
        )
        fresh_power_tap = (
            cur is not None
            and cur.get("power_tap_ms") == 0
            and not had_progress
            and self._last_boot_banner_ms is None
            and time.ticks_diff(now_ms, cur.get("t0_ms", now_ms)) < 5000
        )
        self._hb_toggled_since_power = False
        self._hb_edges = 0
        self._hb_row = 0
        self._last_hb_edge_ms = None
        self._last_beat_ms = None
        self._hb_edges_after_announce = 0
        self.announced_state = None
        self.announced_ms = None
        self.sleep_mode = None
        self.hello_seen = False
        self._last_boot_banner_ms = now_ms
        if had_progress or cur is None or (not recent_banner and not fresh_power_tap):
            self.timeline.begin_start(now_ms, from_power_tap=False)
            return True
        return False

    def heartbeat_toggling(self, now_ms):
        """Return True while H is actively toggling within the freeze window."""
        if not self._hb_toggled_since_power or self._last_beat_ms is None:
            return False
        return max(0, time.ticks_diff(now_ms, self._last_beat_ms)) <= HEARTBEAT_FREEZE_MS

    def on_state_frame(self, state_code, now_ms):
        self.announced_state = int(state_code)
        self.announced_ms = now_ms
        self._hb_edges_after_announce = 0
        if state_code == 2:
            self.sleep_mode = "light"
        elif state_code == 3:
            self.sleep_mode = "deep"
        elif state_code == 1:
            self.sleep_mode = None
            self.announced_state = None
            if self._hb_toggled_since_power:
                self._last_beat_ms = now_ms  # awake again; the beats start a moment later

    def on_power_tap(self, now_ms):
        if self.pi_state in ("off", "unknown") or (
            self.pi_state == "asleep" and self.sleep_mode == "deep"
        ):
            self.timeline.begin_start(now_ms, from_power_tap=True)
            self._hb_toggled_since_power = False
            self._hb_edges = 0
            self._hb_row = 0
            self.hello_seen = False
            self._last_boot_banner_ms = None
            if self.sleep_mode == "deep":
                self.announced_state = None
                self.sleep_mode = None

    def on_power_cycle_wake(self, now_ms):
        self._hb_toggled_since_power = False
        self._hb_edges = 0
        self._hb_row = 0
        self._last_hb_edge_ms = None
        self._last_beat_ms = None
        self.announced_state = None
        self.sleep_mode = None
        self.hello_seen = False
        self._last_boot_banner_ms = None
        self.timeline.begin_start(now_ms, from_power_tap=True)

    def _reset_power_off(self):
        self._hb_toggled_since_power = False
        self._hb_edges = 0
        self._hb_row = 0
        self._last_hb_edge_ms = None
        self._last_beat_ms = None
        self.announced_state = None
        self.sleep_mode = None
        self.hello_seen = False
        self._last_boot_banner_ms = None
        self.timeline.close_current()

    def update(self, now_ms, gp1_level, uart_rx_age_ms, hb_level, panic_level, sense_3v3=None):
        """Evaluate all wire inputs and return (pi_state, power_evidence)."""
        if self._last_look_ms is not None and self._last_beat_ms is not None:
            missed = time.ticks_diff(now_ms, self._last_look_ms)
            if missed > BUSY_GAP_MS and time.ticks_diff(self._last_look_ms, self._last_beat_ms) <= HEARTBEAT_FREEZE_MS:
                self._last_beat_ms = now_ms
        self._last_look_ms = now_ms
        if hb_level is not None:
            hb_val = 1 if hb_level else 0
            if self._last_hb_level is not None and hb_val != self._last_hb_level:
                gap = None
                if self._last_hb_edge_ms is not None:
                    gap = time.ticks_diff(now_ms, self._last_hb_edge_ms)
                steady = gap is not None and HEARTBEAT_GAP_MIN_MS <= gap <= HEARTBEAT_GAP_MAX_MS
                self._hb_row = min(HEARTBEAT_ROW, self._hb_row + 1) if steady else 1
                self._hb_edges = min(0x3FFFFFFF, self._hb_edges + 1)
                self._last_hb_edge_ms = now_ms
                beat = self._hb_row >= HEARTBEAT_ROW
                if beat:
                    self._last_beat_ms = now_ms
                    if not self._hb_toggled_since_power:
                        self._hb_toggled_since_power = True
                        self.timeline.note_heartbeat(now_ms)
                if beat and self.announced_state in (2, 3, 4, 5):
                    self._hb_edges_after_announce += 1
                    if self._hb_edges_after_announce >= 2:
                        self.announced_state = None
                        self.sleep_mode = None
            self._last_hb_level = hb_val

        recent_uart = uart_rx_age_ms is not None and uart_rx_age_ms <= GP1_OFF_MS
        if gp1_level == 0 and not recent_uart:
            if self._gp1_low_since_ms is None:
                self._gp1_low_since_ms = now_ms
        elif gp1_level == 1 or recent_uart:
            self._gp1_low_since_ms = None

        state = "unknown"
        evidence = "no_signal"

        hb_age = None
        if self._last_beat_ms is not None:
            hb_age = max(0, time.ticks_diff(now_ms, self._last_beat_ms))
        hb_active = self._hb_toggled_since_power and hb_age is not None and hb_age <= HEARTBEAT_FREEZE_MS

        if panic_level:
            state = "panicked"
            evidence = "panic_pin_high"
        elif self.announced_state == 2 and self._hb_edges_after_announce < 2:
            state = "asleep"
            evidence = "state_frame_sleep_light"
            self.sleep_mode = "light"
        elif self.announced_state == 3 and self._hb_edges_after_announce < 2:
            state = "asleep"
            evidence = "state_frame_sleep_deep"
            self.sleep_mode = "deep"
        elif hb_active and self.announced_state not in (4, 5):  # the last beats are still fresh when it says goodbye
            state = "running"
            evidence = "heartbeat_active"
            self.sleep_mode = None
        elif (
            self._hb_toggled_since_power
            and hb_age is not None
            and hb_age > HEARTBEAT_FREEZE_MS
            and self.announced_state not in (2, 3, 4, 5)
            and gp1_level == 1
        ):
            if self.hello_seen:
                state = "frozen"
                evidence = "heartbeat_stopped_5s_gp1_high"
            else:
                state = "unknown"
                evidence = "heartbeat_stopped_old_kernel"
        elif (
            gp1_level == 0
            and not recent_uart
            and self._gp1_low_since_ms is not None
            and time.ticks_diff(now_ms, self._gp1_low_since_ms) >= GP1_OFF_MS
        ):
            state = "off"
            evidence = "gp1_low_no_data_1s"
            self._reset_power_off()
        elif gp1_level == 1 or recent_uart or sense_3v3 is True:
            if self.announced_state == 4:
                state = "unknown"
                evidence = "shutdown_announced"
            elif self.announced_state == 5:
                state = "unknown"
                evidence = "restarting_announced"
            elif not self._hb_toggled_since_power:
                state = "starting"
                if gp1_level == 1:
                    evidence = "gp1_high_no_heartbeat"
                elif recent_uart:
                    evidence = "uart_active_no_heartbeat"
                else:
                    evidence = "3v3_rail_no_heartbeat"
                if self._prev_state in ("off", "unknown"):
                    self.timeline.ensure_current(now_ms)
            else:
                state = "unknown"
                evidence = "heartbeat_stale_no_gp1"
        elif sense_3v3 is False and gp1_level is None:
            state = "off"
            evidence = "3v3_rail_low"
            self._reset_power_off()
        elif gp1_level == 0:
            state = "unknown"
            evidence = "gp1_low_under_1s"
        else:
            state = "unknown"
            evidence = "no_signal"

        self._prev_state = state
        self.pi_state = state
        self.power_evidence = evidence
        return state, evidence
