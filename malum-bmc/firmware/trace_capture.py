# ruff: noqa: F821  # PIO assembler resolves instruction names via rp2.asm_pio.
"""Finite two-channel RP2040 PIO/DMA captures. No Python edge IRQs."""
import time
import os
import machine
import rp2
import ubinascii
import uasyncio as asyncio

# GP7/GP8. Pico W firmware can reserve a state machine for CYW43 even
# without a Wi-Fi connection. Never force an externally claimed SM.
SM_CANDIDATES = (4, 5, 6, 7, 0, 1, 2, 3)


def capture_registers(sm_id):
    bank, index = divmod(sm_id, 4)
    return 0x50200008 + bank * 0x100000, 1 << index, bank * 8 + 4 + index
SAMPLE_HZ = 1000000
MAX_WORDS = 2048
MAX_READ_WORDS = 128


@rp2.asm_pio(in_shiftdir=rp2.PIO.SHIFT_RIGHT, autopush=True, push_thresh=32, fifo_join=rp2.PIO.JOIN_NONE)
def immediate_capture():
    pull(block)
    mov(x, osr)
    label("sample")
    in_(pins, 2)
    jmp(x_dec, "sample")
    label("done")
    jmp("done")


@rp2.asm_pio(in_shiftdir=rp2.PIO.SHIFT_RIGHT, autopush=True, push_thresh=32, fifo_join=rp2.PIO.JOIN_NONE)
def triggered_capture():
    pull(block)
    mov(x, osr)
    wait(0, pin, 0)
    wait(1, pin, 0)
    label("sample")
    in_(pins, 2)
    jmp(x_dec, "sample")
    label("done")
    jmp("done")


class TraceCapture:
    def __init__(self, pin_a, on_acquire=None, on_release=None):
        if "RP2040" not in os.uname().machine or not hasattr(rp2, "DMA"):
            raise RuntimeError("RP2040 DMA support required")
        self.pin_a = pin_a
        self._on_acquire = on_acquire
        self._on_release = on_release
        # Allocate 8 KiB capture buffer lazily so idle heap stays free.
        self.buf = None
        self.valid_words = 0
        self.capture_id = 0
        self.busy = False
        self._cancel = False
        self.trigger = None
        self.result = None
        self.sm_id = None

    def release_buffer(self):
        if not self.busy:
            self.buf = None
            self.valid_words = 0

    def _prepare(self, req):
        words = req.get("words", MAX_WORDS)
        trigger = req.get("trigger", "a_rising")
        timeout_ms = req.get("timeout_ms", 5000)
        if (type(words) is not int or not 1 <= words <= MAX_WORDS
                or trigger not in ("immediate", "a_rising")
                or type(timeout_ms) is not int or not 100 <= timeout_ms <= 10000):
            return {"ok": False, "error": "invalid_capture_parameters"}
        if self.busy:
            return {"ok": False, "error": "trace_busy"}
        self.busy = True
        self._cancel = False
        self.valid_words = 0
        self.capture_id = self.capture_id % 0x3fffffff + 1
        self.trigger = trigger
        self.result = None
        return {"ok": True, "capture_id": self.capture_id, "words": words,
                "trigger": trigger, "timeout_ms": timeout_ms}

    def cancel(self, req):
        req_id = req.get("capture_id")
        if not self.busy:
            return {"ok": True, "cancelled": False, "capture_id": self.capture_id, "state": "idle"}
        if req_id is not None and (type(req_id) is not int or req_id != self.capture_id):
            return {"ok": False, "error": "capture_unavailable"}
        self._cancel = True
        return {"ok": True, "cancelled": True, "capture_id": self.capture_id, "state": "cancelling"}

    def start(self, req):
        settings = self._prepare(req)
        if not settings["ok"]:
            return settings
        try:
            asyncio.create_task(self._background(settings))
        except (RuntimeError, MemoryError):
            self.busy = False
            self.result = {"ok": False, "error": "trace_task_unavailable"}
            return self.result
        return {"ok": True, "capture_id": self.capture_id, "state": "pending"}

    async def _background(self, settings):
        try:
            self.result = await self._run(settings)
        except (RuntimeError, OSError, ValueError, MemoryError) as exc:
            self.valid_words = 0
            self.result = {"ok": False, "error": "trace_hardware_error", "detail": repr(exc)}
        finally:
            self.busy = False

    def status(self, req):
        if req.get("capture_id") != self.capture_id or not self.capture_id:
            return {"ok": False, "error": "capture_unavailable"}
        if self.busy:
            return {"ok": True, "capture_id": self.capture_id, "state": "pending"}
        if self.result is None:
            return {"ok": False, "error": "capture_unavailable"}
        out = dict(self.result)
        out["capture_id"] = self.capture_id
        out["state"] = "complete"
        return out

    async def capture(self, req):
        # Synchronous coroutine entry point for isolated tests.
        settings = self._prepare(req)
        if not settings["ok"]:
            return settings
        await self._background(settings)
        return self.result

    async def _run(self, settings):
        words, trigger, timeout_ms = settings["words"], settings["trigger"], settings["timeout_ms"]
        sm = None
        dma = None
        program = None
        acquired = False
        try:
            # RP2040 divider has eight fractional bits. Nominal rate only, not a calibrated clock.
            if (machine.freq() * 256) % (2 * SAMPLE_HZ):
                return {"ok": False, "error": "nonintegral_sample_clock"}
            if self.buf is None or len(self.buf) < words * 4:
                self.buf = bytearray(MAX_WORDS * 4)
            if self._on_acquire is not None:
                self._on_acquire()
                acquired = True
            program = immediate_capture if trigger == "immediate" else triggered_capture
            candidates = (self.sm_id,) if self.sm_id is not None else SM_CANDIDATES
            for candidate in candidates:
                try:
                    sm = rp2.StateMachine(candidate, program, freq=2 * SAMPLE_HZ, in_base=self.pin_a)
                except ValueError as exc:
                    if "claimed by external resource" not in str(exc):
                        raise
                else:
                    self.sm_id = candidate
                    break
            if sm is None:
                return {"ok": False, "error": "no_free_pio_state_machine"}
            fdebug, rxstall, rx_dreq = capture_registers(self.sm_id)
            sm.active(0)
            if hasattr(sm, "restart"):
                sm.restart()
            machine.mem32[fdebug] = rxstall  # W1C only this SM's stall flag.
            sm.put(words * 16 - 1)
            dma = rp2.DMA()
            ctrl = dma.pack_ctrl(size=2, inc_read=False, inc_write=True,
                                 treq_sel=rx_dreq, bswap=False, irq_quiet=True)
            dma.config(read=sm, write=self.buf, count=words, ctrl=ctrl, trigger=True)
            sm.active(1)
            deadline = time.ticks_add(time.ticks_ms(), timeout_ms)
            while dma.active():
                if self._cancel:
                    return {"ok": False, "error": "trace_cancelled"}
                if time.ticks_diff(deadline, time.ticks_ms()) <= 0:
                    return {"ok": False, "error": "trace_timeout"}
                await asyncio.sleep_ms(5)
            sm.active(0)
            flags = dma.unpack_ctrl(dma.ctrl)
            if (dma.count != 0 or flags.get("ahb_err") or flags.get("read_err")
                    or flags.get("write_err") or machine.mem32[fdebug] & rxstall):
                return {"ok": False, "error": "trace_incomplete_or_stalled"}
            self.valid_words = words
            return {"ok": True, "capture_id": self.capture_id, "words": words,
                    "samples": words * 16, "sample_hz_nominal": SAMPLE_HZ,
                    "trigger": trigger, "encoding": "2bit-lsb-first-le32", "pio_sm": self.sm_id}
        finally:
            try:
                if sm is not None:
                    sm.active(0)
                if dma is not None:
                    dma.active(0)
                    dma.close()
                if sm is not None and hasattr(sm, "rx_fifo"):
                    while sm.rx_fifo():
                        sm.get()
                if sm is not None and program is not None and hasattr(rp2, "PIO") and callable(rp2.PIO):
                    try:
                        rp2.PIO(self.sm_id // 4).remove_program(program)
                    except (OSError, ValueError, AttributeError):
                        pass
            finally:
                self.busy = False
                if acquired and self._on_release is not None:
                    try:
                        self._on_release()
                    except Exception:
                        pass

    def read(self, req):
        offset = req.get("offset_words", 0)
        count = req.get("max_words", MAX_READ_WORDS)
        if (self.busy or self.valid_words == 0 or self.buf is None
                or type(req.get("capture_id")) is not int or req.get("capture_id") != self.capture_id):
            return {"ok": False, "error": "capture_unavailable"}
        if (type(offset) is not int or not 0 <= offset <= self.valid_words
                or type(count) is not int or not 1 <= count <= MAX_READ_WORDS):
            return {"ok": False, "error": "invalid_read_range"}
        end = min(self.valid_words, offset + count)
        return {"ok": True, "capture_id": self.capture_id, "offset_words": offset,
                "next_words": end, "total_words": self.valid_words,
                "data_hex": ubinascii.hexlify(memoryview(self.buf)[offset * 4:end * 4]).decode()}

    def iter_read_json(self, req, iter_val, req_id=None):
        """Yield diag_trace_read JSON in <= 128-byte hex chunks."""
        offset = req.get("offset_words", 0)
        count = req.get("max_words", MAX_READ_WORDS)
        if (self.busy or self.valid_words == 0 or self.buf is None
                or type(req.get("capture_id")) is not int or req.get("capture_id") != self.capture_id):
            err = {"ok": False, "error": "capture_unavailable"}
            if req_id is not None:
                err["id"] = req_id
            for chunk in iter_val(err):
                yield chunk
            return
        if (type(offset) is not int or not 0 <= offset <= self.valid_words
                or type(count) is not int or not 1 <= count <= MAX_READ_WORDS):
            err = {"ok": False, "error": "invalid_read_range"}
            if req_id is not None:
                err["id"] = req_id
            for chunk in iter_val(err):
                yield chunk
            return
        end = min(self.valid_words, offset + count)
        yield '{"ok": true, "capture_id": '
        yield str(self.capture_id)
        yield ', "offset_words": '
        yield str(offset)
        yield ', "next_words": '
        yield str(end)
        yield ', "total_words": '
        yield str(self.valid_words)
        yield ', "data_hex": "'
        mv = memoryview(self.buf)
        pos = offset
        while pos < end:
            step = 16 if (end - pos) > 16 else (end - pos)
            yield ubinascii.hexlify(mv[pos * 4:(pos + step) * 4]).decode()
            pos += step
        yield '"'
        if req_id is not None:
            yield ', "id": '
            for chunk in iter_val(req_id):
                yield chunk
        yield "}"
