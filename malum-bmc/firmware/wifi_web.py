"""Wi-Fi manager, Wake-on-LAN (UDP 7/9), mobile status page, and token auth."""
import json
import os
import socket
import time
import uasyncio as asyncio

try:
    import ubinascii as binascii
except ImportError:
    import binascii

try:
    import network
except ImportError:
    network = None

WIFI_SETTINGS_PATH = "/wifi_settings.json"
WOL_PORTS = (7, 9)
WOL_COOLDOWN_MS = 30000
BACKOFF_STEPS_S = (2, 4, 8, 16, 30, 60)


def const_time_eq(a, b):
    """Constant-time string comparison for API tokens."""
    if not isinstance(a, str) or not isinstance(b, str):
        return False
    ab = a.encode("utf-8")
    bb = b.encode("utf-8")
    diff = len(ab) ^ len(bb)
    n = len(ab) if len(ab) < len(bb) else len(bb)
    for i in range(n):
        diff |= ab[i] ^ bb[i]
    return diff == 0


def generate_token():
    """Generate a 128-bit hex token on the Pico."""
    return binascii.hexlify(os.urandom(16)).decode("ascii")


def normalize_mac(mac_str):
    """Normalize 'aa:bb:cc:dd:ee:ff' or 'aa-bb-...' to 6 bytes, or None if invalid."""
    if not isinstance(mac_str, str):
        return None
    cleaned = mac_str.strip().replace(":", "").replace("-", "").replace(".", "")
    if len(cleaned) != 12:
        return None
    try:
        return binascii.unhexlify(cleaned.lower())
    except Exception:
        return None


def parse_wol_magic(pkt, allowed_macs):
    """Return matched 6-byte MAC if pkt contains a valid WoL magic packet, else None."""
    if not pkt or len(pkt) < 102 or not allowed_macs:
        return None
    sync = b"\xff\xff\xff\xff\xff\xff"
    start = 0
    while True:
        idx = pkt.find(sync, start)
        if idx < 0 or idx + 102 > len(pkt):
            return None
        mac = pkt[idx + 6:idx + 12]
        if mac in allowed_macs:
            ok = True
            pos = idx + 12
            for _ in range(15):
                if pkt[pos:pos + 6] != mac:
                    ok = False
                    break
                pos += 6
            if ok:
                return mac
        start = idx + 1


def load_wifi_settings(path=WIFI_SETTINGS_PATH):
    try:
        with open(path, "r") as f:
            data = json.load(f)
        if isinstance(data, dict):
            return data
    except Exception:
        pass
    return {}


def save_wifi_settings(data, path=WIFI_SETTINGS_PATH):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(data, f)
    if hasattr(os, "replace"):
        os.replace(tmp, path)
    else:
        os.rename(tmp, path)


def _html_escape(text):
    s = str(text)
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace('"', "&quot;")


def _plain_state(status_dict):
    state = status_dict.get("pi_state", "unknown")
    ev = status_dict.get("power_evidence", "")
    sleep_mode = status_dict.get("sleep_mode")
    if state == "running":
        return "Running"
    if state == "off":
        return "Off"
    if state == "starting":
        return "Starting"
    if state == "asleep":
        if sleep_mode == "light":
            return "Asleep (light)"
        if sleep_mode == "deep":
            return "Asleep (deep)"
        return "Asleep"
    if state == "frozen":
        return "Not responding"
    if state == "panicked":
        return "Crashed (kernel panic)"
    if ev == "shutdown_announced":
        return "Shutting down"
    if ev == "restarting_announced":
        return "Restarting"
    if ev == "heartbeat_stopped_old_kernel":
        return "Unknown (heartbeat stopped)"
    return "Unknown"


def _plain_crash_reason(reason):
    if reason == "panic":
        return "Kernel panic"
    if reason == "freeze":
        return "Not responding"
    return str(reason) if reason else "Crash"


_MOBILE_HTML_HEAD = (
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<meta http-equiv=refresh content=5><title>Pi 5 BMC</title><style>",
    ":root{color-scheme:light dark;--bg:#f6f7f9;--fg:#14171a;--card:#fff;--muted:#5b6570;--bd:#dce1e7}"
    "@media (prefers-color-scheme: dark){",
    ":root{--bg:#111418;--fg:#eef1f4;--card:#1b2026;--muted:#9aa4b0;--bd:#2c343e}}"
    "body{font-family:system-ui,-apple-system,sans-serif;background:var(--bg);color:var(--fg);",
    "margin:0;padding:16px;font-size:16px;line-height:1.4}"
    "main{max-width:480px;margin:0 auto}h1{font-size:22px;margin:0 0 12px}",
    ".g{display:grid;grid-template-columns:1fr 1fr;gap:10px}"
    ".c{background:var(--card);border:1px solid var(--bd);border-radius:10px;padding:12px}",
    ".w{grid-column:1/-1}.k{color:var(--muted);font-size:13px;margin-bottom:2px}"
    ".v{font-size:20px;font-weight:600}</style></head><body><main><h1>Pi 5 BMC</h1><div class=g>",
)


def _iter_escaped(text):
    """Yield HTML-escaped text in small pieces so no single chunk exceeds ~240 bytes."""
    s = str(text)
    n = len(s)
    if n <= 40:
        yield _html_escape(s)
        return
    pos = 0
    while pos < n:
        yield _html_escape(s[pos:pos + 40])
        pos += 40


def _mobile_page_fields(pi_state, power_evidence, sleep_mode, nums, uptime_ms, last_start, lc):
    state_str = _plain_state({
        "pi_state": pi_state,
        "power_evidence": power_evidence,
        "sleep_mode": sleep_mode,
    })
    nums = nums or {}
    temp = "%.1f C" % nums["temp_c"] if nums.get("temp_c") is not None else "Not available"
    clk = "%d MHz" % nums["cpu_mhz"] if nums.get("cpu_mhz") is not None else "Not available"
    pw = "%.1f W" % (nums["power_mw"] / 1000.0) if nums.get("power_mw") is not None else "Not available"

    if last_start:
        t0 = last_start.get("t0_ms")
        hb = last_start.get("first_heartbeat_ms")
        parts = []
        if uptime_ms is not None and t0 is not None:
            ago_s = max(0, int(uptime_ms - t0) // 1000)
            parts.append("%d s ago" % ago_s)
        if hb is not None:
            parts.append("heartbeat in %.1f s" % (hb / 1000.0))
        ls_str = ", ".join(parts) if parts else "Just started"
    else:
        ls_str = "None yet"

    if lc:
        reason_str = _plain_crash_reason(lc.get("reason"))
        ts = lc.get("timestamp")
        if ts:
            lc_str = "%s on %s" % (reason_str, ts)
        elif uptime_ms is not None and lc.get("uptime_ms") is not None:
            ago_s = max(0, int(uptime_ms - lc["uptime_ms"]) // 1000)
            lc_str = "%s (%d s ago)" % (reason_str, ago_s)
        else:
            lc_str = reason_str
    else:
        lc_str = "None"
    return state_str, temp, clk, pw, ls_str, lc_str


def _iter_mobile_page_from_fields(state_str, temp, clk, pw, ls_str, lc_str):
    for frag in _MOBILE_HTML_HEAD:
        yield frag
    yield "<div class='c w'><div class=k>State</div><div class=v>"
    for piece in _iter_escaped(state_str):
        yield piece
    yield "</div></div><div class=c><div class=k>Temperature</div><div class=v>"
    for piece in _iter_escaped(temp):
        yield piece
    yield "</div></div><div class=c><div class=k>Clock</div><div class=v>"
    for piece in _iter_escaped(clk):
        yield piece
    yield "</div></div><div class=c><div class=k>Power</div><div class=v>"
    for piece in _iter_escaped(pw):
        yield piece
    yield "</div></div><div class=c><div class=k>Last start</div><div class=v>"
    for piece in _iter_escaped(ls_str):
        yield piece
    yield "</div></div><div class='c w'><div class=k>Last crash</div><div class=v>"
    for piece in _iter_escaped(lc_str):
        yield piece
    yield "</div></div></div></main></body></html>"


def iter_mobile_page_chunks(status_dict):
    """Yield the mobile status page in <= 240-byte chunks (byte-for-byte identical to render_mobile_page)."""
    link = status_dict.get("link") or {}
    starts = status_dict.get("starts") or []
    bb = status_dict.get("blackbox") or {}
    fields = _mobile_page_fields(
        status_dict.get("pi_state", "unknown"),
        status_dict.get("power_evidence", ""),
        status_dict.get("sleep_mode"),
        link.get("numbers"),
        status_dict.get("uptime_ms"),
        starts[-1] if starts else None,
        bb.get("last_crash"),
    )
    for chunk in _iter_mobile_page_from_fields(*fields):
        yield chunk


def iter_mobile_page_from_bmc(bmc, now_ms=None):
    """Yield the mobile status page directly from PicoBMC without building status_dict()."""
    if now_ms is None:
        now_ms = time.ticks_ms()
    pi_state, power_evidence = bmc.refresh_pi_state(now_ms)
    sleep_mode = bmc.power_state.sleep_mode if bmc.power_state is not None else None
    nums = bmc.link.numbers if bmc.link is not None else None
    uptime_ms = time.ticks_diff(now_ms, bmc.boot_ms)
    last_start = bmc.timeline.last_start() if bmc.timeline is not None else None
    lc = bmc.blackbox.last_record_summary if bmc.blackbox is not None else None
    fields = _mobile_page_fields(pi_state, power_evidence, sleep_mode, nums, uptime_ms, last_start, lc)
    for chunk in _iter_mobile_page_from_fields(*fields):
        yield chunk


def render_mobile_page(status_dict):
    """Plain-word mobile status page: dark/light mode, 5 s refresh, no outside files."""
    return "".join(iter_mobile_page_chunks(status_dict))


class WiFiManager:
    """Manages STA connection with backoff, WoL UDP 7/9 listener, and token auth."""

    def __init__(self, bmc, settings_path=WIFI_SETTINGS_PATH):
        self.bmc = bmc
        self.settings_path = settings_path
        self._settings = load_wifi_settings(settings_path)
        self.connected = False
        self.ip = None
        self.reconnect_attempts = 0
        self.wol_received = 0
        self.wol_last_action = None
        self._wol_socks = []
        self._wol_lock = asyncio.Lock()
        self._wol_last_act_ms = None
        self._http_started = False

    def ssid(self):
        return self._settings.get("ssid") or getattr(self.bmc.cfg, "WIFI_SSID", "")

    def _password(self):
        return self._settings.get("password") or getattr(self.bmc.cfg, "WIFI_PASSWORD", "")

    def _token(self):
        tok = self._settings.get("token")
        if tok:
            return tok
        return getattr(self.bmc.cfg, "API_TOKEN", "")

    def has_token(self):
        return bool(self._token())

    def check_token(self, provided):
        tok = self._token()
        if not tok:
            return False
        if not provided:
            return False
        if provided.startswith("Bearer "):
            provided = provided[7:].strip()
        return const_time_eq(provided, tok)

    def wol_mac_bytes(self):
        out = []
        for m in self._settings.get("wol_macs") or []:
            raw = normalize_mac(m)
            if raw is not None:
                out.append(raw)
        return out

    def configure(self, ssid=None, password=None, wol_macs=None, rotate_token=False):
        """Update Wi-Fi settings on Pico flash. Returns one-time token if newly generated."""
        created_token = None
        if ssid is not None:
            self._settings["ssid"] = str(ssid)
        if password is not None:
            self._settings["password"] = str(password)
        if wol_macs is not None:
            norm = []
            for m in wol_macs:
                raw = normalize_mac(m)
                if raw is None:
                    return {"ok": False, "error": "invalid_mac", "mac": m}
                norm.append(":".join("%02x" % b for b in raw))
            self._settings["wol_macs"] = norm
        if rotate_token or not self._settings.get("token"):
            created_token = generate_token()
            self._settings["token"] = created_token
        save_wifi_settings(self._settings, self.settings_path)
        resp = {
            "ok": True,
            "ssid": self._settings.get("ssid", ""),
            "wol_macs": self._settings.get("wol_macs", []),
            "token_configured": True,
        }
        if created_token is not None:
            # Shown once over local USB only; never stored in logs or returned again.
            resp["token"] = created_token
        return resp

    def public_status(self):
        """Safe status dict: NEVER includes Wi-Fi password or API token."""
        return {
            "configured": bool(self.ssid()),
            "ssid": self.ssid() or None,
            "connected": self.connected,
            "ip": self.ip,
            "reconnect_attempts": self.reconnect_attempts,
            "token_configured": self.has_token(),
            "wol_macs": list(self._settings.get("wol_macs") or []),
            "wol_received": self.wol_received,
            "wol_last_action": self.wol_last_action,
        }

    async def handle_wol_packet(self, pkt):
        """Process a UDP WoL packet with lock and 30 s cooldown after any wake action."""
        mac = parse_wol_magic(pkt, self.wol_mac_bytes())
        if mac is None:
            return {"matched": False, "action": "ignored_no_match"}
        self.wol_received += 1
        if self._wol_lock.locked():
            self.wol_last_action = "ignored_busy"
            return {"matched": True, "action": "ignored_busy"}
        async with self._wol_lock:
            now_ms = time.ticks_ms()
            if (
                self._wol_last_act_ms is not None
                and time.ticks_diff(now_ms, self._wol_last_act_ms) < WOL_COOLDOWN_MS
            ):
                self.wol_last_action = "ignored_cooldown"
                return {"matched": True, "action": "ignored_cooldown"}
            state, _ = self.bmc.refresh_pi_state()
            sleep_mode = self.bmc.power_state.sleep_mode
            if state == "off" or (state == "asleep" and sleep_mode == "deep"):
                self._wol_last_act_ms = now_ms
                self.wol_last_action = "pw_tap_250ms"
                res = await self.bmc.pwr.pulse(self.bmc.cfg.PWR_TAP_MS, "wol_wake")
                return {"matched": True, "action": "pw_tap_250ms", "pi_state": state, "result": res}
            if state == "asleep" and sleep_mode == "light":
                self._wol_last_act_ms = now_ms
                self.wol_last_action = "d_low_200ms"
                res = await self.bmc.pulse_d_wire(200, "wol_light_wake")
                return {"matched": True, "action": "d_low_200ms", "pi_state": state, "result": res}
            # Running, starting, frozen, panicked, unknown: do nothing so we never open shutdown dialog.
            self.wol_last_action = "ignored_" + state
            return {"matched": True, "action": "ignored", "pi_state": state}

    def _open_wol_sockets(self):
        self._close_wol_sockets()
        for port in WOL_PORTS:
            try:
                s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s.bind(("0.0.0.0", port))
                s.setblocking(False)
                self._wol_socks.append(s)
            except OSError:
                pass

    def _close_wol_sockets(self):
        for s in self._wol_socks:
            try:
                s.close()
            except Exception:
                pass
        self._wol_socks = []

    async def wol_poll_once(self):
        for s in self._wol_socks:
            try:
                pkt, _ = s.recvfrom(256)
            except OSError:
                continue
            if pkt:
                await self.handle_wol_packet(pkt)

    async def run(self):
        """Maintain Wi-Fi with exponential backoff; USB keeps running on any loss."""
        if network is None:
            return
        wlan = None
        backoff_idx = 0
        while True:
            ssid = self.ssid()
            if not ssid:
                await asyncio.sleep_ms(2000)
                continue
            if wlan is None:
                wlan = network.WLAN(network.STA_IF)
                wlan.active(True)
            if not wlan.isconnected():
                self.connected = False
                self.ip = None
                self.bmc.wifi_ip = None
                self._close_wol_sockets()
                self.reconnect_attempts += 1
                try:
                    wlan.connect(ssid, self._password())
                except Exception:
                    pass
                for _ in range(20):
                    if wlan.isconnected():
                        break
                    await asyncio.sleep_ms(500)
                if wlan.isconnected():
                    backoff_idx = 0
                    self.connected = True
                    self.ip = wlan.ifconfig()[0]
                    self.bmc.wifi_ip = self.ip
                    self._open_wol_sockets()
                    if not self._http_started:
                        await asyncio.start_server(self.bmc._http_handle, "0.0.0.0", self.bmc.cfg.HTTP_PORT)
                        self._http_started = True
                else:
                    pause_s = BACKOFF_STEPS_S[min(backoff_idx, len(BACKOFF_STEPS_S) - 1)]
                    backoff_idx += 1
                    await asyncio.sleep_ms(pause_s * 1000)
                    continue
            await self.wol_poll_once()
            await asyncio.sleep_ms(100)
