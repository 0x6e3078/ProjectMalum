"""ravyn-pico-bmc: AI-Agent Bare-Metal BMC Firmware for Raspberry Pi Pico WH -> Raspberry Pi 5.

Provides:
  1. Interrupt-buffered UART0 bridge (GP0/GP1) to Pi 5 debug UART (J14 or GPIO14/15)
     with a 32 KiB circular log buffer, monotonic byte offsets, and panic/milestone detection.
  2. Hardware-safe Pi 5 J2 power button controller (GP2 open-drain or NPN/MOSFET driver):
     power_on, power_off (soft), power_hard_off (5.6s PMIC cut), power_cycle, custom pulse.
  3. Optional Pi 5 3.3V rail sense (GP3) to know reliably whether the Pi 5 is ON or OFF.
  4. Dual control plane:
       - USB CDC JSON-RPC over stdin/stdout (works immediately over micro-USB, zero Wi-Fi needed)
       - Wi-Fi HTTP REST API (when WIFI_SSID is configured in config.py)
  5. Onboard LED status + Morse transmitter, and runtime BOOTSEL button handler
     (short tap: blink status Morse, double tap: soft press J2, 3s hold: hard power-cycle Pi 5).
"""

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

PANIC_MARKERS = (
    b"panic(",
    b"Debugger called:",
    b"Kernel panic",
    b"Synchronous Exception",
)


class RingLog:
    """Fixed-capacity byte ring buffer with monotonic global offset tracking."""

    def __init__(self, size):
        self._buf = bytearray(size)
        self._size = size
        self._head = 0      # Next write index in _buf
        self.total = 0      # Monotonic total bytes written
        self.cleared_offset = 0
        self.clear_count = 0
        self.panic_count = 0
        self.last_panic_offset = -1
        self._tail_window = bytearray()
        self._carry_max = max(len(m) for m in PANIC_MARKERS) - 1

    def write(self, data):
        n = len(data)
        if n == 0:
            return
        start_offset = self.total

        # Scan carry-over + entire new read for all panic markers (including straddling ones)
        carry_len = len(self._tail_window)
        haystack = bytes(self._tail_window) + bytes(data)
        for marker in PANIC_MARKERS:
            mlen = len(marker)
            pos = 0
            while True:
                idx = haystack.find(marker, pos)
                if idx == -1:
                    break
                end_idx = idx + mlen
                if end_idx > carry_len:
                    self.panic_count += 1
                    match_offset = start_offset + (end_idx - carry_len)
                    if match_offset > self.last_panic_offset:
                        self.last_panic_offset = match_offset
                pos = idx + 1
        if self._carry_max > 0:
            self._tail_window = bytearray(haystack[-self._carry_max:])
        else:
            self._tail_window = bytearray()

        if n >= self._size:
            tail = data[-self._size:]
            self._buf[:] = tail
            self._head = 0
            self.total += n
        else:
            end = self._head + n
            if end <= self._size:
                self._buf[self._head:end] = data
            else:
                first = self._size - self._head
                self._buf[self._head:] = data[:first]
                self._buf[:n - first] = data[first:]
            self._head = end % self._size
            self.total += n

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
        start_idx = (self._head - avail) % self._size
        end_idx = start_idx + take
        if end_idx <= self._size:
            out = bytes(self._buf[start_idx:end_idx])
        else:
            first = self._size - start_idx
            out = bytes(self._buf[start_idx:]) + bytes(self._buf[:take - first])
        return out, since_offset + take, dropped

    def clear(self):
        self._head = 0
        self.cleared_offset = self.total
        self.clear_count += 1
        self._tail_window = bytearray()
        # Keep total and panic counters monotonic so polling clients never see counter regressions


class Pi5PowerController:
    """Safe controller for Raspberry Pi 5 J2 power button + optional 3.3V sense."""

    def __init__(self):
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
        self._lock = asyncio.Lock()
        self.pressed = False
        self.last_action = "init"
        self.last_action_ms = time.ticks_ms()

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
        state = self.sense_power_on()
        if state is True:
            return {"ok": True, "action": "power_on", "noop": True, "pi_power_on": True}
        res = await self.pulse(config.PWR_TAP_MS, "power_on")
        await asyncio.sleep_ms(300)
        res["pi_power_on"] = self.sense_power_on()
        return res

    async def power_soft_off(self):
        return await self.pulse(config.PWR_TAP_MS, "power_soft_off")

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
    def __init__(self):
        self.boot_ms = time.ticks_ms()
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
        self.pwr = Pi5PowerController()
        self.wifi_ip = None
        self.bootsel_events = 0
        self.last_bootsel_action = None
        self._morse_busy = False

    def status_dict(self):
        return {
            "ok": True,
            "device": "ravyn-pico-bmc",
            "uptime_ms": time.ticks_diff(time.ticks_ms(), self.boot_ms),
            "pi_power_on": self.pwr.sense_power_on(),
            "pwr_btn_pressed": self.pwr.pressed,
            "pwr_driver_mode": "active_high_transistor" if config.PWR_BTN_ACTIVE_HIGH_DRIVER else "open_drain",
            "last_power_action": self.pwr.last_action,
            "uart_baud": config.UART_BAUD,
            "uart_rx_total": self.log.total,
            "uart_cleared_offset": self.log.cleared_offset,
            "uart_clear_count": self.log.clear_count,
            "panic_count": self.log.panic_count,
            "last_panic_offset": self.log.last_panic_offset,
            "wifi_ip": self.wifi_ip,
            "bootsel_events": self.bootsel_events,
            "last_bootsel_action": self.last_bootsel_action,
            "pins": {
                "uart_tx_gp": config.UART_TX_PIN,
                "uart_rx_gp": config.UART_RX_PIN,
                "pwr_btn_gp": config.PWR_BTN_PIN,
                "pwr_sense_gp": config.PWR_SENSE_PIN if config.PWR_SENSE_ENABLED else None,
            },
        }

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

    async def handle_command(self, req):
        cmd = req.get("cmd", "")
        if cmd == "ping":
            return {"ok": True, "pong": True, "uptime_ms": time.ticks_diff(time.ticks_ms(), self.boot_ms)}
        if cmd == "status":
            return self.status_dict()
        if cmd == "uart_read":
            since = int(req.get("since", max(0, self.log.total - 4096)))
            max_bytes = max(1, min(8192, int(req.get("max_bytes", 4096))))
            raw, nxt, dropped = self.log.read_since(since, max_bytes)
            return {
                "ok": True,
                "since": since,
                "next": nxt,
                "dropped": dropped,
                "total": self.log.total,
                "panic_count": self.log.panic_count,
                "data": "".join(chr(b) if (32 <= b <= 126 or b in (9, 10, 13)) else "?" for b in raw),
            }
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
                chunk, cursor, _ = self.log.read_since(cursor, 2048)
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
                            "tail": "".join(chr(b) if (32 <= b <= 126 or b in (9, 10, 13)) else "?" for b in acc[-1024:]),
                        }
                await asyncio.sleep_ms(40)
            return {
                "ok": True,
                "matched": False,
                "timeout": True,
                "next": cursor,
                "panic_count": self.log.panic_count,
                "tail": "".join(chr(b) if (32 <= b <= 126 or b in (9, 10, 13)) else "?" for b in acc[-1024:]),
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
            return await self.pwr.pulse(int(req.get("ms", config.PWR_TAP_MS)), "custom_press")
        if cmd == "morse":
            text = str(req.get("text", "OK"))[:32]
            unit_ms = int(req.get("unit_ms", 110))
            return await self.blink_morse(text, unit_ms)
        return {"ok": False, "error": "unknown_cmd", "cmd": cmd}

    async def uart_pump_task(self):
        while True:
            avail = self.uart.any()
            if avail:
                chunk = self.uart.read(min(avail, 1024))
                if chunk:
                    self.log.write(chunk)
            await asyncio.sleep_ms(10)

    async def usb_rpc_task(self):
        poll = uselect.poll()
        poll.register(sys.stdin, uselect.POLLIN)
        line_buf = bytearray()
        while True:
            events = poll.poll(0)
            if events:
                ch = sys.stdin.read(1)
                if ch:
                    if ch in ("\n", "\r"):
                        if line_buf:
                            raw_line = bytes(line_buf).decode("utf-8", "ignore").strip()
                            line_buf = bytearray()
                            if raw_line:
                                try:
                                    req = json.loads(raw_line)
                                    resp = await self.handle_command(req)
                                except Exception as exc:
                                    resp = {"ok": False, "error": repr(exc)}
                                sys.stdout.write(json.dumps(resp) + "\n")
                    else:
                        if len(line_buf) < 4096:
                            line_buf.extend(ch.encode("utf-8"))
            else:
                await asyncio.sleep_ms(10)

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
                        tag = "PNC" if self.log.panic_count else ("ON" if self.pwr.sense_power_on() else "OFF")
                        asyncio.create_task(self.blink_morse(tag, 100))
            await asyncio.sleep_ms(config.BOOTSEL_POLL_MS)

    async def _http_handle(self, reader, writer):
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

            if config.API_TOKEN:
                if headers.get("x-api-token") != config.API_TOKEN:
                    writer.write(b"HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n\r\n{\"ok\":false,\"error\":\"unauthorized\"}")
                    await writer.drain()
                    return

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

            payload = {}
            if body:
                try:
                    payload = json.loads(body.decode("utf-8"))
                except Exception:
                    payload = {"data": body.decode("latin1")}

            if method == "GET" and path == "/status":
                resp = await self.handle_command({"cmd": "status"})
            elif method == "GET" and path == "/uart":
                resp = await self.handle_command({
                    "cmd": "uart_read",
                    "since": int(qparams.get("since", max(0, self.log.total - 4096))),
                    "max_bytes": int(qparams.get("max_bytes", 4096)),
                })
            elif method == "POST" and path == "/uart":
                resp = await self.handle_command({"cmd": "uart_write", "data": payload.get("data", "")})
            elif method == "POST" and path == "/uart/clear":
                resp = await self.handle_command({"cmd": "uart_clear"})
            elif method == "POST" and path == "/uart/wait":
                payload["cmd"] = "uart_wait"
                resp = await self.handle_command(payload)
            elif method == "POST" and path == "/power/on":
                resp = await self.handle_command({"cmd": "power_on"})
            elif method == "POST" and path == "/power/off":
                resp = await self.handle_command({"cmd": "power_off"})
            elif method == "POST" and path == "/power/hard_off":
                resp = await self.handle_command({"cmd": "power_hard_off"})
            elif method == "POST" and path == "/power/cycle":
                resp = await self.handle_command({"cmd": "power_cycle"})
            elif method == "POST" and path == "/power/press":
                resp = await self.handle_command({"cmd": "power_press", "ms": payload.get("ms", config.PWR_TAP_MS)})
            elif method == "POST" and path == "/morse":
                resp = await self.handle_command({"cmd": "morse", "text": payload.get("text", "OK"), "unit_ms": payload.get("unit_ms", 110)})
            elif method == "POST" and path == "/rpc":
                resp = await self.handle_command(payload)
            else:
                resp = {"ok": False, "error": "not_found", "path": path}

            out = json.dumps(resp).encode("utf-8")
            hdr = (
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                "Connection: close\r\n"
                "Content-Length: %d\r\n\r\n" % len(out)
            ).encode("ascii")
            writer.write(hdr + out)
            await writer.drain()
        except Exception:
            pass
        finally:
            try:
                await writer.aclose()
            except Exception:
                pass

    async def wifi_task(self):
        if network is None or not config.WIFI_SSID:
            return
        wlan = network.WLAN(network.STA_IF)
        wlan.active(True)
        wlan.connect(config.WIFI_SSID, config.WIFI_PASSWORD)
        for _ in range(40):
            if wlan.isconnected():
                break
            await asyncio.sleep_ms(500)
        if wlan.isconnected():
            self.wifi_ip = wlan.ifconfig()[0]
            await asyncio.start_server(self._http_handle, "0.0.0.0", config.HTTP_PORT)
            asyncio.create_task(self.blink_morse("OK", 90))

    async def run(self):
        asyncio.create_task(self.uart_pump_task())
        asyncio.create_task(self.usb_rpc_task())
        asyncio.create_task(self.bootsel_task())
        asyncio.create_task(self.wifi_task())
        while True:
            await asyncio.sleep(10)


if __name__ == "__main__":
    bmc = PicoBMC()
    asyncio.run(bmc.run())
