# ruff: noqa: F821  # PIO assembler and viper resolve names at MicroPython compile time.
"""GP7/GP8 one-way Pi-to-Pico link receiver (PIO SM + DMA ring, CRC-16/CCITT-FALSE)."""
import array
import os
import struct
import time

try:
    import micropython
except ImportError:
    micropython = None

try:
    import ubinascii as binascii
except ImportError:
    import binascii

try:
    import rp2
except ImportError:
    rp2 = None

try:
    import machine
except ImportError:
    machine = None

try:
    import uctypes
except ImportError:
    uctypes = None

SM_CANDIDATES = (4, 5, 6, 7, 0, 1, 2, 3)
DMA_RING_BITS = 11
DMA_RING_BYTES = 1 << DMA_RING_BITS
DMA_COUNT = 0x0FFFFFFF
MAX_PAYLOAD = 256
FRAME_PAUSE_MS = 30
BIT_PAUSE_MS = 20
PANIC_TEXT_MAX = 4096
REPORT_TEXT_MAX = 2048

TYPE_HELLO = 0x01
TYPE_STAGE = 0x02
TYPE_STATE = 0x03
TYPE_NUMBERS = 0x04
TYPE_PANIC_TEXT = 0x05
TYPE_REPORT = 0x06
TYPE_END_TEXT = 0x07


def _make_crc16_table():
    tbl = array.array("H", [0] * 256)
    for i in range(256):
        c = i << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if (c & 0x8000) else ((c << 1) & 0xFFFF)
        tbl[i] = c
    return tbl


_CRC16_TABLE = _make_crc16_table()


def _crc16_table(data, n):
    crc = 0xFFFF
    tbl = _CRC16_TABLE
    for i in range(n):
        crc = ((crc << 8) & 0xFFFF) ^ tbl[((crc >> 8) ^ data[i]) & 0xFF]
    return crc


if micropython is not None:
    @micropython.viper
    def _crc16_viper(data, n: int, tbl) -> int:
        p = ptr8(data)
        t = ptr16(tbl)
        crc: int = 0xFFFF
        i: int = 0
        while i < n:
            crc = ((crc << 8) & 0xFFFF) ^ t[((crc >> 8) ^ p[i]) & 0xFF]
            i += 1
        return crc
else:
    _crc16_viper = None


def crc16_ccitt_false(data, length=None):
    """CRC-16/CCITT-FALSE: poly 0x1021, init 0xFFFF, no reflection, xorout 0."""
    n = len(data) if length is None else int(length)
    if n <= 0:
        return 0xFFFF
    if _crc16_viper is not None:
        return _crc16_viper(data, n, _CRC16_TABLE)
    return _crc16_table(data, n)


def crc32_ieee(data, length=None):
    """Standard IEEE 802.3 CRC-32."""
    view = memoryview(data)[:length] if length is not None else data
    if hasattr(binascii, "crc32"):
        return binascii.crc32(view) & 0xFFFFFFFF
    crc = 0xFFFFFFFF
    for b in view:
        crc ^= b
        for _ in range(8):
            if crc & 1:
                crc = (crc >> 1) ^ 0xEDB88320
            else:
                crc >>= 1
    return (crc ^ 0xFFFFFFFF) & 0xFFFFFFFF


def _rx_dreq_for_sm(sm_id):
    bank, index = divmod(sm_id, 4)
    return bank * 8 + 4 + index


if rp2 is not None and hasattr(rp2, "asm_pio"):
    @rp2.asm_pio(
        in_shiftdir=rp2.PIO.SHIFT_LEFT,
        autopush=True,
        push_thresh=8,
    )
    def link_rx_pio():
        # S (clock, idle low) is jmp_pin and GP7, R (data) is in_base, valid on rising S, highest bit first.
        # Y holds the pause: S low for that long drops a half byte, so a stray clock pulse
        # (the Pi starting, a panic in the middle of a byte) can't shift everything after it.
        wrap_target()
        label("idle")
        mov(x, y)
        label("low")
        jmp(pin, "bit")
        jmp(x_dec, "low")
        mov(isr, null)
        jmp("idle")
        label("bit")
        in_(pins, 1)
        wait(0, gpio, 7)
        wrap()
else:
    link_rx_pio = None


class LinkReceiver:
    """PIO/DMA receiver and parser for the Pi 5 -> Pico GP7/GP8 telemetry link."""

    def __init__(self, pin_s=7, pin_r=8, on_event=None):
        self.pin_s = pin_s
        self.pin_r = pin_r
        self.on_event = on_event

        # Preallocated buffers (zero runtime heap churn).
        # The DMA wraps at an address boundary of the ring's own size.
        self._dma_buf = bytearray(2 * DMA_RING_BYTES)
        start = 0
        if uctypes is not None and hasattr(uctypes, "addressof"):
            start = -uctypes.addressof(self._dma_buf) & (DMA_RING_BYTES - 1)
        self._dma_mv = memoryview(self._dma_buf)[start:start + DMA_RING_BYTES]
        self._frame_buf = bytearray(4 + MAX_PAYLOAD + 2)
        self._frame_mv = memoryview(self._frame_buf)
        self._panic_buf = bytearray(PANIC_TEXT_MAX)
        self._panic_len = 0
        self._panic_crc_ok = None
        self._report_buf = bytearray(REPORT_TEXT_MAX)
        self._report_len = 0
        self._report_crc_ok = None
        self._active_text_type = None

        # Parser state: 0=magic0, 1=magic1, 2=header(4B), 3=payload+crc
        self._pstate = 0
        self._ppos = 0
        self._pneed = 0
        self._last_byte_ms = None

        # Telemetry state
        self.frames_ok = 0
        self.frames_bad_crc = 0
        self.frames_bad_len = 0
        self.frames_timeout = 0
        self.frames_unknown = 0
        self.overruns = 0
        self.last_frame_ms = None
        self.last_seq = None
        self.hello_protocol = None
        self.hello_build = None
        self.last_state_code = None
        self.numbers = None
        self.numbers_ms = None
        self.last_event = None

        # Hardware handles
        self.sm = None
        self.sm_id = None
        self.dma = None
        self._dma_done = 0
        self.active = False
        self.paused = False
        self.hw_error = None

    def start_hw(self):
        """Claim a free PIO SM and DMA channel for GP7/GP8 (coexists with CYW43 Wi-Fi)."""
        if self.active:
            return True
        if rp2 is None or link_rx_pio is None or not hasattr(rp2, "DMA"):
            self.hw_error = "rp2_dma_unavailable"
            return False
        if hasattr(os, "uname") and "RP2040" not in os.uname().machine:
            self.hw_error = "rp2040_required"
            return False
        pin_r_obj = machine.Pin(self.pin_r, machine.Pin.IN, machine.Pin.PULL_DOWN) if machine else self.pin_r
        pin_s_obj = machine.Pin(self.pin_s, machine.Pin.IN, machine.Pin.PULL_DOWN) if machine else self.pin_s
        candidates = (self.sm_id,) if self.sm_id is not None else SM_CANDIDATES
        sm = None
        for cand in candidates:
            try:
                sm = rp2.StateMachine(cand, link_rx_pio, in_base=pin_r_obj, jmp_pin=pin_s_obj)
            except ValueError as exc:
                if "claimed by external resource" not in str(exc):
                    self.hw_error = repr(exc)
                    return False
            else:
                self.sm_id = cand
                break
        if sm is None:
            self.hw_error = "no_free_pio_sm"
            return False
        try:
            sm.active(0)
            if hasattr(sm, "restart"):
                sm.restart()
            hz = machine.freq() if machine is not None and hasattr(machine, "freq") else 125000000
            sm.put(hz // 2000 * BIT_PAUSE_MS)  # two instructions per turn of the wait loop
            sm.exec("pull()")
            sm.exec("mov(y, osr)")
            self.sm = sm
            self.dma = rp2.DMA()
            self._start_dma()
            sm.active(1)
        except Exception as exc:
            try:
                sm.active(0)
            except Exception:
                pass
            if self.dma is not None:
                try:
                    self.dma.close()
                except Exception:
                    pass
            self.sm = None
            self.dma = None
            self.hw_error = repr(exc)
            return False
        self.active = True
        self.paused = False
        self.hw_error = None
        return True

    def stop_hw(self, pause=False):
        """Release PIO SM and DMA so TraceCapture can take over GP7/GP8 cleanly."""
        self.active = False
        self.paused = bool(pause)
        sm = self.sm
        dma = self.dma
        self.sm = None
        self.dma = None
        if sm is not None:
            try:
                sm.active(0)
            except Exception:
                pass
        if dma is not None:
            try:
                dma.active(0)
                dma.close()
            except Exception:
                pass
        if sm is not None and hasattr(sm, "rx_fifo"):
            try:
                while sm.rx_fifo():
                    sm.get()
            except Exception:
                pass
        if sm is not None and self.sm_id is not None and rp2 is not None and hasattr(rp2, "PIO"):
            try:
                if callable(rp2.PIO):
                    rp2.PIO(self.sm_id // 4).remove_program(link_rx_pio)
            except Exception:
                pass
        self._reset_parser()

    def pause(self):
        was_active = self.active
        self.stop_hw(pause=True)
        return was_active

    def resume(self):
        self.paused = False
        return self.start_hw()

    def _start_dma(self):
        """Endless ring: nobody has to be on time to restart it while a crash log comes in."""
        ctrl = self.dma.pack_ctrl(
            size=0,
            inc_read=False,
            inc_write=True,
            ring_size=DMA_RING_BITS,
            ring_sel=True,
            treq_sel=_rx_dreq_for_sm(self.sm_id),
            bswap=False,
            irq_quiet=True,
        )
        self.dma.config(read=self.sm, write=self._dma_mv, count=DMA_COUNT, ctrl=ctrl, trigger=True)
        self._dma_done = 0

    def poll(self, now_ms):
        """Drain bytes transferred by DMA into the Python frame parser."""
        if not self.active or self.dma is None:
            return
        done = DMA_COUNT - int(self.dma.count)
        new = done - self._dma_done
        if new <= 0:
            self.check_timeout(now_ms)
            if self._pstate == 0 and done > DMA_COUNT // 2:
                self.dma.active(0)
                self._start_dma()
            return
        if new > DMA_RING_BYTES:
            self.overruns += 1
            self._reset_parser()
            self._dma_done = done
            return
        start = self._dma_done & (DMA_RING_BYTES - 1)
        first = min(new, DMA_RING_BYTES - start)
        self.feed_bytes(self._dma_mv[start:start + first], now_ms)
        if new > first:
            self.feed_bytes(self._dma_mv[:new - first], now_ms)
        self._dma_done = done

    def _reset_parser(self):
        self._pstate = 0
        self._ppos = 0
        self._pneed = 0

    def check_timeout(self, now_ms):
        """Called when a look at the line found nothing new: a long enough pause inside a frame ends it.
        The time between two looks alone says nothing, a frame can simply still be coming in."""
        if self._pstate != 0 and self._last_byte_ms is not None:
            if time.ticks_diff(now_ms, self._last_byte_ms) > FRAME_PAUSE_MS:
                self.frames_timeout += 1
                self._reset_parser()

    def feed_bytes(self, data, now_ms):
        """Feed raw bytes into the frame parser (used by DMA poll and host unit tests)."""
        n = len(data)
        if n <= 0:
            return
        self._last_byte_ms = now_ms
        i = 0
        while i < n:
            if self._pstate < 2:
                b = data[i]
                i += 1
                if b == 0xA5:
                    self._pstate = 1
                elif b == 0x5A and self._pstate == 1:
                    self._pstate = 2
                    self._ppos = 0
                    self._pneed = 4
                else:
                    self._pstate = 0
                continue
            take = min(n - i, self._pneed - self._ppos)
            self._frame_mv[self._ppos:self._ppos + take] = data[i:i + take]
            self._ppos += take
            i += take
            if self._ppos < self._pneed:
                continue
            if self._pstate == 2:
                plen = self._frame_buf[2] | (self._frame_buf[3] << 8)
                if plen > MAX_PAYLOAD:
                    self.frames_bad_len += 1
                    self._reset_parser()
                else:
                    self._pneed = 4 + plen + 2
                    self._pstate = 3
            else:
                self._finish_frame(now_ms)
                self._reset_parser()

    def _finish_frame(self, now_ms):
        plen = self._frame_buf[2] | (self._frame_buf[3] << 8)
        body_len = 4 + plen
        got_crc = self._frame_buf[body_len] | (self._frame_buf[body_len + 1] << 8)
        want_crc = crc16_ccitt_false(self._frame_buf, body_len)
        if got_crc != want_crc:
            self.frames_bad_crc += 1
            return
        ftype = self._frame_buf[0]
        seq = self._frame_buf[1]
        self.frames_ok += 1
        self.last_frame_ms = now_ms
        self.last_seq = seq
        payload = self._frame_mv[4:body_len]
        self._dispatch_frame(ftype, seq, payload, plen, now_ms)

    def _store_text_piece(self, buf, cur_len, cap, offset, piece):
        if offset == 0:
            cur_len = 0
        if offset < cap:
            take = min(len(piece), cap - offset)
            buf[offset:offset + take] = piece[:take]
            end = offset + take
            if end > cur_len:
                cur_len = end
        return cur_len

    def _dispatch_frame(self, ftype, seq, payload, plen, now_ms):
        if ftype == TYPE_HELLO:
            if plen >= 1:
                self.hello_protocol = payload[0]
                raw = bytes(payload[1:min(plen, 65)])
                self.hello_build = raw.decode("utf-8", "ignore").rstrip("\x00")
                self.last_event = "hello"
                if self.on_event:
                    self.on_event("hello", {"protocol": self.hello_protocol, "build": self.hello_build}, now_ms)
        elif ftype == TYPE_STAGE:
            if plen >= 5:
                stage = payload[0]
                pi_ms = struct.unpack("<I", payload[1:5])[0]
                self.last_event = "stage_%d" % stage
                if self.on_event:
                    self.on_event("stage", {"stage": stage, "pi_ms": pi_ms}, now_ms)
        elif ftype == TYPE_STATE:
            if plen >= 1:
                code = payload[0]
                self.last_state_code = code
                self.last_event = "state_%d" % code
                if self.on_event:
                    self.on_event("state", {"code": code}, now_ms)
        elif ftype == TYPE_NUMBERS:
            if plen >= 12:
                temp_01c, cpu_mhz, power_mw, fan_rpm, free_mem_mb = struct.unpack("<HHHHI", payload[:12])
                self.numbers = {
                    "temp_c": None if temp_01c == 0xFFFF else temp_01c / 10.0,
                    "temp_01c": None if temp_01c == 0xFFFF else temp_01c,
                    "cpu_mhz": cpu_mhz,
                    "power_mw": None if power_mw == 0xFFFF else power_mw,
                    "fan_rpm": fan_rpm,
                    "free_mem_mb": free_mem_mb or None,
                }
                self.numbers_ms = now_ms
                if self.on_event:
                    self.on_event("numbers", self.numbers, now_ms)
        elif ftype == TYPE_PANIC_TEXT:
            if plen >= 4:
                offset = struct.unpack("<I", payload[:4])[0]
                piece = payload[4:plen]
                self._active_text_type = TYPE_PANIC_TEXT
                self._panic_len = self._store_text_piece(self._panic_buf, self._panic_len, PANIC_TEXT_MAX, offset, piece)
                self._panic_crc_ok = None
                self.last_event = "panic_text"
                if self.on_event:
                    self.on_event("panic_text", {"offset": offset, "len": self._panic_len}, now_ms)
        elif ftype == TYPE_REPORT:
            if plen >= 4:
                offset = struct.unpack("<I", payload[:4])[0]
                piece = payload[4:plen]
                self._active_text_type = TYPE_REPORT
                self._report_len = self._store_text_piece(self._report_buf, self._report_len, REPORT_TEXT_MAX, offset, piece)
                self._report_crc_ok = None
                self.last_event = "report"
                if self.on_event:
                    self.on_event("report", {"offset": offset, "len": self._report_len}, now_ms)
        elif ftype == TYPE_END_TEXT:
            if plen >= 8:
                total_len, want_crc32 = struct.unpack("<II", payload[:8])
                if self._active_text_type == TYPE_PANIC_TEXT:
                    got = crc32_ieee(self._panic_buf, self._panic_len)
                    self._panic_crc_ok = (self._panic_len == total_len and got == want_crc32)
                    self.last_event = "panic_text_end"
                    if self.on_event:
                        self.on_event("end_text", {"kind": "panic", "crc_ok": self._panic_crc_ok}, now_ms)
                elif self._active_text_type == TYPE_REPORT:
                    got = crc32_ieee(self._report_buf, self._report_len)
                    self._report_crc_ok = (self._report_len == total_len and got == want_crc32)
                    self.last_event = "report_end"
                    if self.on_event:
                        self.on_event("end_text", {"kind": "report", "crc_ok": self._report_crc_ok}, now_ms)
        else:
            self.frames_unknown += 1

    def panic_data(self):
        """The crash text where it lies: joining 4 KB fails when the free memory is in small pieces."""
        return memoryview(self._panic_buf)[:self._panic_len] if self._panic_len > 0 else None

    def get_panic_text(self):
        if self._panic_len <= 0:
            return ""
        return bytes(self._panic_buf[:self._panic_len]).decode("utf-8", "ignore")

    def get_report_text(self):
        if self._report_len <= 0:
            return ""
        return bytes(self._report_buf[:self._report_len]).decode("utf-8", "ignore")

    def clear_panic_text(self):
        self._panic_len = 0
        self._panic_crc_ok = None

    def clear_report_text(self):
        self._report_len = 0
        self._report_crc_ok = None

    def status(self):
        return {
            "active": self.active,
            "paused": self.paused,
            "pio_sm": self.sm_id,
            "hw_error": self.hw_error,
            "frames_ok": self.frames_ok,
            "frames_bad_crc": self.frames_bad_crc,
            "frames_bad_len": self.frames_bad_len,
            "frames_timeout": self.frames_timeout,
            "frames_unknown": self.frames_unknown,
            "overruns": self.overruns,
            "hello_build": self.hello_build,
            "numbers": self.numbers,
            "panic_text_len": self._panic_len,
            "panic_text_crc_ok": self._panic_crc_ok,
            "report_text_len": self._report_len,
            "report_text_crc_ok": self._report_crc_ok,
            "last_event": self.last_event,
        }
