"""Versioned diagnostics CLI and offline trace decoder."""
import json
import time
from pathlib import Path

MAX_WORDS = 2048
MAX_READ_WORDS = 128


def add_parser(sub):
    p = sub.add_parser("diag", help="Optional GPIO diagnostics and timing capture")
    ops = p.add_subparsers(dest="diag_op", required=True)
    ops.add_parser("status")
    req = ops.add_parser("request", help="Send one diagnostic request, not a reset")
    req.add_argument("--confirm", action="store_true", required=True)
    ops.add_parser("panic-clear", help="Clear the observed marker latch (not UART panic history)")
    cancel = ops.add_parser("cancel", help="Cancel an in-flight trace capture")
    cancel.add_argument("--capture-id", type=int)
    trace = ops.add_parser("trace", help="Capture a bounded hardware-sampled window")
    trace.add_argument("--trigger", choices=("a_rising", "immediate"), default="a_rising")
    trace.add_argument("--words", type=int, choices=range(1, MAX_WORDS + 1), metavar="1..2048",
                       default=MAX_WORDS)
    trace.add_argument("--wait-ms", type=int, default=5000)
    trace.add_argument("--out", type=Path, required=True)
    dec = ops.add_parser("decode", help="Decode a saved trace offline")
    dec.add_argument("file", type=Path)
    dec.add_argument("--qd1-pairs", action="store_true",
                     help="Pair A/B toggles only when an explicitly QD1 workload uses that contract")


def fetch(client, args):
    if not 100 <= args.wait_ms <= 10000:
        raise ValueError("wait-ms must be 100..10000")
    if args.out.exists():
        raise FileExistsError(args.out)
    started = client.rpc({"cmd": "diag_trace_start", "trigger": args.trigger,
                          "words": args.words, "timeout_ms": args.wait_ms})
    if not started.get("ok"):
        return started
    capture_id = started.get("capture_id")
    if type(capture_id) is not int or started.get("state") != "pending":
        raise ValueError("invalid capture start")
    deadline = time.monotonic() + args.wait_ms / 1000 + 3
    while True:
        if time.monotonic() >= deadline:
            raise TimeoutError("capture status deadline exceeded")
        meta = client.rpc({"cmd": "diag_trace_status", "capture_id": capture_id})
        if not meta.get("ok"):
            return meta
        if meta.get("capture_id") != capture_id:
            raise ValueError("capture ID changed")
        if meta.get("state") == "complete":
            break
        if meta.get("state") != "pending":
            raise ValueError("invalid capture state")
        time.sleep(0.05)
    if (meta.get("words") != args.words or meta.get("samples") != 16 * args.words
            or meta.get("encoding") != "2bit-lsb-first-le32" or meta.get("sample_hz_nominal") != 1000000
            or meta.get("trigger") != args.trigger or type(meta.get("capture_id")) is not int):
        raise ValueError("invalid capture metadata")
    cursor = 0
    data = bytearray()
    while cursor < args.words:
        res = client.rpc({"cmd": "diag_trace_read", "capture_id": meta["capture_id"],
                          "offset_words": cursor, "max_words": MAX_READ_WORDS})
        end = res.get("next_words")
        if (not res.get("ok") or res.get("capture_id") != meta["capture_id"]
                or res.get("offset_words") != cursor or res.get("total_words") != args.words
                or type(end) is not int or not cursor < end <= min(cursor + MAX_READ_WORDS, args.words)):
            raise ValueError("invalid capture chunk metadata")
        raw = bytes.fromhex(res["data_hex"])
        if len(raw) != (end - cursor) * 4:
            raise ValueError("invalid capture chunk length")
        data.extend(raw)
        cursor = end
    with args.out.open("x", encoding="utf-8") as out:
        json.dump({**meta, "data_hex": data.hex()}, out, separators=(",", ":"))
        out.write("\n")
    return {**meta, "file": str(args.out)}


def decode(packet, qd1=False):
    words = packet.get("words")
    if (type(words) is not int or not 1 <= words <= MAX_WORDS or packet.get("samples") != words * 16
            or packet.get("sample_hz_nominal") != 1000000 or packet.get("encoding") != "2bit-lsb-first-le32"
            or packet.get("trigger") not in ("immediate", "a_rising")):
        raise ValueError("invalid trace metadata")
    data = bytes.fromhex(packet["data_hex"])
    if len(data) != words * 4:
        raise ValueError("invalid trace length")
    # Four consecutive two-bit samples per byte, first in its least significant bits.
    events = []
    previous = None
    for i, byte in enumerate(data):
        for shift in range(0, 8, 2):
            value = (byte >> shift) & 3
            index = 4 * i + shift // 2
            if previous is None:
                if packet["trigger"] == "a_rising" and value & 1:
                    events.append({"sample": 0, "changed": 1, "level": value})
            elif value != previous:
                events.append({"sample": index, "changed": value ^ previous, "level": value})
            previous = value
    result = {"ok": True, "sample_hz_nominal": 1000000, "initial_level": data[0] & 3,
              "events": events, "samples": words * 16}
    if qd1:
        start = None
        pairs = []
        unmatched = int(packet["trigger"] == "a_rising" and not (data[0] & 1))
        for event in events:
            changed = event["changed"]
            if changed == 1:
                if start is not None:
                    unmatched += 1
                start = event["sample"]
            elif changed == 2 and start is not None:
                pairs.append(event["sample"] - start)
                start = None
            else:
                unmatched += 1
                start = None
        if start is not None:
            unmatched += 1
        # Do not emit misleading latency distributions from ambiguous captures.
        result["qd1"] = {"valid": unmatched == 0 and bool(pairs), "unmatched": unmatched,
                         "pairs_us_nominal": pairs if unmatched == 0 else []}
    return result


def run(client, args):
    if args.diag_op == "decode":
        if args.file.stat().st_size > 2 * MAX_WORDS * 4 + 4096:
            raise ValueError("trace file too large")
        return decode(json.loads(args.file.read_text(encoding="utf-8")), args.qd1_pairs)
    if args.diag_op == "trace":
        return fetch(client, args)
    if args.diag_op == "cancel":
        payload = {"cmd": "diag_trace_cancel"}
        if args.capture_id is not None:
            payload["capture_id"] = args.capture_id
        return client.rpc(payload)
    return client.rpc({"cmd": {"status": "diag_status", "request": "diag_request",
                               "panic-clear": "diag_panic_clear"}[args.diag_op],
                       **({"confirm": True} if args.diag_op == "request" else {})})
