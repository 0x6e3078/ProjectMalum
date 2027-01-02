"""Flash black box recorder: atomic tmp+rename, 8-record ring, delayed write."""
import json
import os
import time

DEFAULT_DIR = "/blackbox"
MAX_RECORDS = 8
SILENT_WRITE_MS = 2000
MAX_WAIT_MS = 20000
CHUNK_BYTES = 512
MAX_WRITE_TRIES = 3
MAX_READ_CHUNK = 2048


def _emit_json_simple(val, emit):
    """Write JSON in <= 242-byte pieces so flash headers never allocate one long string."""
    if val is None:
        emit("null")
    elif type(val) is bool:
        emit("true" if val else "false")
    elif isinstance(val, int):
        emit(str(val))
    elif isinstance(val, float):
        emit(json.dumps(val))
    elif isinstance(val, str):
        n = len(val)
        if n <= 40:
            emit(json.dumps(val))
            return
        emit('"')
        pos = 0
        while pos < n:
            emit(json.dumps(val[pos:pos + 40])[1:-1])
            pos += 40
        emit('"')
    elif isinstance(val, (list, tuple)):
        emit("[")
        first = True
        for item in val:
            if not first:
                emit(", ")
            first = False
            _emit_json_simple(item, emit)
        emit("]")
    elif isinstance(val, dict):
        emit("{")
        first = True
        for k, v in val.items():
            if not first:
                emit(", ")
            first = False
            _emit_json_simple(str(k), emit)
            emit(": ")
            _emit_json_simple(v, emit)
        emit("}")
    else:
        emit(json.dumps(val))


def _join(base, name):
    if base.endswith("/"):
        return base + name
    return base + "/" + name


def _ensure_dir(path):
    try:
        os.mkdir(path)
    except OSError:
        pass


def _known_wall_timestamp(clock_known=None):
    """Return 'YYYY-MM-DD HH:MM' only when the RTC wall clock is known (>= 2025)."""
    if clock_known is False:
        return None
    try:
        tm = time.localtime()
        if clock_known is True or tm[0] >= 2025:
            return "%04d-%02d-%02d %02d:%02d" % (tm[0], tm[1], tm[2], tm[3], tm[4])
    except Exception:
        pass
    return None


def _parse_rec_id(name):
    if not name.startswith("rec_") or not name.endswith(".bb"):
        return None
    try:
        return int(name[4:-3])
    except ValueError:
        return None


class BlackBox:
    """Stores crash/freeze snapshots in flash without blocking active serial traffic."""

    def __init__(self, base_dir=DEFAULT_DIR, max_records=MAX_RECORDS):
        self.base_dir = base_dir
        self.max_records = int(max_records)
        self._chunk_buf = bytearray(CHUNK_BYTES)
        self._chunk_mv = memoryview(self._chunk_buf)
        self._pending_reason = None
        self._armed_ms = None
        self._written_for_incident = False
        self._tries = 0
        self.last_record_id = 0
        self.last_record_summary = None
        self.write_errors = 0
        self._init_storage()

    def _init_storage(self):
        _ensure_dir(self.base_dir)
        self._cleanup_temps()
        recs = self._sorted_record_files()
        if recs:
            self.last_record_id = recs[-1][0]
            meta = self._read_header(_join(self.base_dir, recs[-1][1]))
            if meta is not None:
                self.last_record_summary = meta

    def _cleanup_temps(self):
        try:
            names = os.listdir(self.base_dir)
        except OSError:
            return
        for name in names:
            if name.startswith(".tmp_"):
                try:
                    os.remove(_join(self.base_dir, name))
                except OSError:
                    pass

    def _sorted_record_files(self):
        try:
            names = os.listdir(self.base_dir)
        except OSError:
            return []
        found = []
        for name in names:
            rid = _parse_rec_id(name)
            if rid is not None:
                found.append((rid, name))
        found.sort()
        return found

    def _read_header(self, path):
        try:
            with open(path, "rb") as f:
                line = f.readline()
            if not line:
                return None
            return json.loads(line.decode("utf-8"))
        except Exception:
            return None

    def arm(self, reason, now_ms):
        """Arm a delayed flash snapshot for a panic or freeze incident."""
        if self._written_for_incident or self._pending_reason is not None:
            return
        self._pending_reason = str(reason)
        self._armed_ms = now_ms

    def reset_incident(self):
        """Allow a new snapshot once the Pi returns to a healthy or off state."""
        self._pending_reason = None
        self._armed_ms = None
        self._written_for_incident = False
        self._tries = 0

    def is_written_for_incident(self):
        return self._written_for_incident

    def is_pending(self):
        return self._pending_reason is not None

    def should_write_now(self, now_ms, uart_rx_age_ms):
        """Write only after serial line silent >= 2 s or >= 20 s after incident."""
        if self._pending_reason is None or self._written_for_incident:
            return False
        elapsed = max(0, time.ticks_diff(now_ms, self._armed_ms))
        if elapsed >= MAX_WAIT_MS:
            return True
        if uart_rx_age_ms is None or uart_rx_age_ms >= SILENT_WRITE_MS:
            return True
        return False

    def write_snapshot(self, now_ms, reason, pi_state, power_evidence, ring_log,
                       panic_data=None, panic_crc_ok=None, stages=None, numbers=None,
                       clock_known=None):
        """Atomically stream header, last 32 KB of serial log and crash text to flash (tmp -> rename)."""
        _ensure_dir(self.base_dir)
        self._cleanup_temps()
        rid = self.last_record_id + 1
        tmp_name = ".tmp_%06d" % rid
        final_name = "rec_%06d.bb" % rid
        tmp_path = _join(self.base_dir, tmp_name)
        final_path = _join(self.base_dir, final_name)

        oldest = max(ring_log.cleared_offset, ring_log.total - ring_log._size)
        serial_bytes = max(0, ring_log.total - oldest)
        meta = {
            "id": rid,
            "reason": reason,
            "uptime_ms": now_ms,
            "timestamp": _known_wall_timestamp(clock_known),
            "pi_state": pi_state,
            "power_evidence": power_evidence,
            "stages": stages if stages is not None else [],
            "numbers": numbers,
            "panic_bytes": len(panic_data) if panic_data is not None else 0,
            "panic_text_crc_ok": panic_crc_ok,
            "serial_bytes": serial_bytes,
            "serial_total": ring_log.total,
            "panic_count": ring_log.panic_count,
        }
        try:
            f = open(tmp_path, "wb")
            try:
                def _emit_file(chunk):
                    f.write(chunk.encode("utf-8"))

                _emit_json_simple(meta, _emit_file)
                f.write(b"\n")
                cursor = oldest
                remaining = serial_bytes
                while remaining > 0:
                    take = CHUNK_BYTES if remaining > CHUNK_BYTES else remaining
                    n, nxt, _ = ring_log.read_into(cursor, self._chunk_mv, take)
                    if n <= 0:
                        break
                    f.write(self._chunk_mv[:n])
                    cursor = nxt
                    remaining -= n
                if remaining > 0:
                    raise OSError("serial log changed")
                for at in range(0, meta["panic_bytes"], CHUNK_BYTES):
                    f.write(panic_data[at:at + CHUNK_BYTES])
                if hasattr(f, "flush"):
                    f.flush()
            finally:
                f.close()
            os.rename(tmp_path, final_path)
            self.last_record_id = rid
            self.last_record_summary = meta
            self._pending_reason = None
            self._armed_ms = None
            self._written_for_incident = True
            self._prune()
            return meta
        except Exception:
            self.write_errors += 1
            try:
                os.remove(tmp_path)
            except OSError:
                pass
            self._tries += 1
            if self._tries >= MAX_WRITE_TRIES:
                # Full or broken flash: don't wear it out by trying for as long as the Pi stays down.
                self._pending_reason = None
                self._armed_ms = None
                self._written_for_incident = True
            else:
                self._armed_ms = now_ms
            raise

    def _prune(self):
        recs = self._sorted_record_files()
        while len(recs) > self.max_records:
            _, name = recs.pop(0)
            try:
                os.remove(_join(self.base_dir, name))
            except OSError:
                pass

    def list_records(self):
        self._cleanup_temps()
        out = []
        for _, name in self._sorted_record_files():
            meta = self._read_header(_join(self.base_dir, name))
            if meta is not None:
                out.append({
                    "id": meta.get("id"),
                    "reason": meta.get("reason"),
                    "uptime_ms": meta.get("uptime_ms"),
                    "pi_state": meta.get("pi_state"),
                    "serial_bytes": meta.get("serial_bytes", 0),
                    "panic_text_len": meta.get("panic_bytes", 0) or len(meta.get("panic_text", "")),
                    "stages": meta.get("stages", []),
                    "numbers": meta.get("numbers"),
                })
        return {"ok": True, "count": len(out), "records": out}

    def iter_list_records_json(self, iter_val, req_id=None):
        """Yield blackbox_list JSON one record at a time without building an 8-record list."""
        self._cleanup_temps()
        recs = self._sorted_record_files()
        count = 0
        for _, name in recs:
            if self._read_header(_join(self.base_dir, name)) is not None:
                count += 1
        yield '{"ok": true, "count": '
        yield str(count)
        yield ', "records": ['
        first = True
        for _, name in recs:
            meta = self._read_header(_join(self.base_dir, name))
            if meta is None:
                continue
            if not first:
                yield ", "
            first = False
            yield '{"id": '
            for chunk in iter_val(meta.get("id")):
                yield chunk
            yield ', "reason": '
            for chunk in iter_val(meta.get("reason")):
                yield chunk
            yield ', "uptime_ms": '
            for chunk in iter_val(meta.get("uptime_ms")):
                yield chunk
            yield ', "pi_state": '
            for chunk in iter_val(meta.get("pi_state")):
                yield chunk
            yield ', "serial_bytes": '
            for chunk in iter_val(meta.get("serial_bytes", 0)):
                yield chunk
            yield ', "panic_text_len": '
            for chunk in iter_val(meta.get("panic_bytes", 0) or len(meta.get("panic_text", ""))):
                yield chunk
            yield ', "stages": '
            for chunk in iter_val(meta.get("stages", [])):
                yield chunk
            yield ', "numbers": '
            for chunk in iter_val(meta.get("numbers")):
                yield chunk
            yield "}"
        yield "]"
        if req_id is not None:
            yield ', "id": '
            for chunk in iter_val(req_id):
                yield chunk
        yield "}"

    def iter_read_record_json(self, iter_val, rec_id=None, offset=0, max_bytes=MAX_READ_CHUNK, req_id=None):
        """Yield blackbox_read JSON in <= 40-byte file slices (<= 242-byte JSON pieces)."""
        self._cleanup_temps()
        recs = self._sorted_record_files()
        if not recs:
            err = {"ok": False, "error": "blackbox_empty"}
            if req_id is not None:
                err["id"] = req_id
            for chunk in iter_val(err):
                yield chunk
            return
        target_name = None
        if rec_id is None:
            target_name = recs[-1][1]
        else:
            for rid, name in recs:
                if rid == int(rec_id):
                    target_name = name
                    break
        if target_name is None:
            err = {"ok": False, "error": "blackbox_not_found", "id": rec_id}
            for chunk in iter_val(err):
                yield chunk
            return
        path = _join(self.base_dir, target_name)
        offset = max(0, int(offset))
        max_bytes = max(1, min(MAX_READ_CHUNK, int(max_bytes)))
        try:
            fsize = os.stat(path)[6]
            with open(path, "rb") as f:
                header_raw = f.readline()
                meta = json.loads(header_raw.decode("utf-8"))
                data_start = len(header_raw)
                avail = max(0, fsize - (data_start + offset))
                take = avail if avail < max_bytes else max_bytes
                serial = int(meta.get("serial_bytes", 0))
                total = serial + int(meta.get("panic_bytes", 0))
                nxt = offset + take
                eof = nxt >= total or take == 0
                yield '{"ok": true, "record": '
                for chunk in iter_val(meta):
                    yield chunk
                yield ', "offset": '
                yield str(offset)
                yield ', "next": '
                yield str(nxt)
                yield ', "total_serial_bytes": '
                yield str(serial)
                yield ', "eof": '
                yield "true" if eof else "false"
                yield ', "serial_chunk": "'
                if take > 0:
                    f.seek(data_start + offset)
                    rem = take
                    while rem > 0:
                        step = 40 if rem > 40 else rem
                        if hasattr(f, "readinto"):
                            got = f.readinto(self._chunk_mv[:step])
                            if not got:
                                break
                            piece = bytes(self._chunk_mv[:got]).decode("latin1")
                            rem -= got
                        else:
                            raw = f.read(step)
                            if not raw:
                                break
                            piece = raw.decode("latin1")
                            rem -= len(raw)
                        yield json.dumps(piece)[1:-1]
                yield '"'
                if req_id is not None:
                    yield ', "id": '
                    for chunk in iter_val(req_id):
                        yield chunk
                yield "}"
        except MemoryError:
            raise
        except Exception as exc:
            err = {"ok": False, "error": repr(exc)}
            if req_id is not None:
                err["id"] = req_id
            for chunk in iter_val(err):
                yield chunk

    def read_record(self, rec_id=None, offset=0, max_bytes=MAX_READ_CHUNK):
        self._cleanup_temps()
        recs = self._sorted_record_files()
        if not recs:
            return {"ok": False, "error": "blackbox_empty"}
        target_name = None
        if rec_id is None:
            target_name = recs[-1][1]
        else:
            for rid, name in recs:
                if rid == int(rec_id):
                    target_name = name
                    break
        if target_name is None:
            return {"ok": False, "error": "blackbox_not_found", "id": rec_id}
        path = _join(self.base_dir, target_name)
        offset = max(0, int(offset))
        max_bytes = max(1, min(MAX_READ_CHUNK, int(max_bytes)))
        try:
            with open(path, "rb") as f:
                header_raw = f.readline()
                meta = json.loads(header_raw.decode("utf-8"))
                data_start = len(header_raw)
                f.seek(data_start + offset)
                chunk = f.read(max_bytes)
            text = chunk.decode("latin1")
            serial = int(meta.get("serial_bytes", 0))
            total = serial + int(meta.get("panic_bytes", 0))  # the crash text follows the serial log
            nxt = offset + len(chunk)
            return {
                "ok": True,
                "record": meta,
                "offset": offset,
                "next": nxt,
                "total_serial_bytes": serial,
                "eof": nxt >= total or len(chunk) == 0,
                "serial_chunk": text,
            }
        except Exception as exc:
            return {"ok": False, "error": repr(exc)}

    def clear(self):
        self._cleanup_temps()
        deleted = 0
        for _, name in self._sorted_record_files():
            try:
                os.remove(_join(self.base_dir, name))
                deleted += 1
            except OSError:
                pass
        self.last_record_summary = None
        return {"ok": True, "deleted": deleted}

    def status(self):
        recs = self._sorted_record_files()
        last = None
        if self.last_record_summary is not None:
            last = {
                "id": self.last_record_summary.get("id"),
                "reason": self.last_record_summary.get("reason"),
                "uptime_ms": self.last_record_summary.get("uptime_ms"),
                "timestamp": self.last_record_summary.get("timestamp"),
                "pi_state": self.last_record_summary.get("pi_state"),
                "serial_bytes": self.last_record_summary.get("serial_bytes", 0),
            }
        return {
            "count": len(recs),
            "pending": self._pending_reason is not None,
            "pending_reason": self._pending_reason,
            "written_for_incident": self._written_for_incident,
            "write_errors": self.write_errors,
            "last_crash": last,
        }
