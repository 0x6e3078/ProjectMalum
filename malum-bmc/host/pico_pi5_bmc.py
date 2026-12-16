#!/usr/bin/env python3
"""Host-side AI Agent CLI & library for ravyn-pico-bmc (Pico WH -> Pi 5).

Supports BOTH:
  - USB CDC JSON-RPC:  --usb COM5   (or /dev/ttyACM0 on Linux/WSL)
  - Wi-Fi HTTP REST:   --http http://192.168.1.50

Examples:
  python pico_pi5_bmc.py --usb COM5 status
  python pico_pi5_bmc.py --usb COM5 power cycle
  python pico_pi5_bmc.py --usb COM5 uart tail --follow
  python pico_pi5_bmc.py --usb COM5 uart wait "root#" --timeout 30
  python pico_pi5_bmc.py --usb COM5 uart send "uname -a\n"
  python pico_pi5_bmc.py --usb COM5 boot-test --wait "RAVYN-" --timeout 60
  python pico_pi5_bmc.py --usb COM5 morse "OK"
"""

import argparse
import os
import json
import shutil
import sys
import time
import urllib.request
from pathlib import Path


class BMCClient:
    def __init__(self, usb_port=None, http_url=None, token=None, timeout=15.0):
        self.usb_port = usb_port
        self.http_url = http_url.rstrip("/") if http_url else None
        self.token = token
        self.timeout = timeout
        self._ser = None
        if self.usb_port:
            import serial  # pip install pyserial
            self._ser = serial.Serial(self.usb_port, 115200, timeout=timeout)
            self._ser.reset_input_buffer()

    def close(self):
        if self._ser is not None:
            self._ser.close()
            self._ser = None

    def rpc(self, payload):
        if self._ser is not None:
            line = (json.dumps(payload) + "\n").encode("utf-8")
            self._ser.write(line)
            self._ser.flush()
            deadline = time.monotonic() + self.timeout
            while time.monotonic() < deadline:
                raw = self._ser.readline()
                if not raw:
                    continue
                text = raw.decode("utf-8", errors="ignore").strip()
                if text.startswith("{") and text.endswith("}"):
                    return json.loads(text)
            raise TimeoutError(f"Timed out waiting for USB JSON-RPC response to {payload.get('cmd')}")

        if self.http_url:
            data = json.dumps(payload).encode("utf-8")
            headers = {"Content-Type": "application/json"}
            if self.token:
                headers["X-API-Token"] = self.token
            req = urllib.request.Request(f"{self.http_url}/rpc", data=data, headers=headers, method="POST")
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                return json.loads(resp.read().decode("utf-8"))

        raise ValueError("Specify either --usb PORT or --http URL")


def cmd_boot_test(client, args):
    if args.tftp_src and args.tftp_dst:
        shutil.copy2(args.tftp_src, args.tftp_dst)

    st = client.rpc({"cmd": "status"})
    start_offset = st["uart_rx_total"]
    cycle_res = client.rpc({"cmd": "power_cycle"})

    log_chunks = []
    total_bytes = 0
    cursor = start_offset
    deadline = time.monotonic() + args.timeout
    matched = False
    panic_detected = False
    start_panics = st.get("panic_count", 0)
    poll_interval = getattr(args, "poll_interval", 0.25)
    panic_markers = ("panic(", "Debugger called:")
    carry_len = max([len(m) for m in panic_markers] + ([len(args.wait)] if args.wait else [0])) - 1
    carry_len = max(carry_len, 0)
    tail_window = ""

    while time.monotonic() < deadline:
        r = client.rpc({"cmd": "uart_read", "since": cursor, "max_bytes": 4096})
        if not r.get("ok"):
            if poll_interval > 0:
                time.sleep(min(0.1, poll_interval))
            continue
        cursor = r.get("next", cursor)
        data = r.get("data", "")
        if data:
            log_chunks.append(data)
            total_bytes += len(data)
            if not args.quiet:
                sys.stdout.write(data)
                sys.stdout.flush()
            scan_buf = tail_window + data
            if any(m in scan_buf for m in panic_markers):
                panic_detected = True
            if args.wait and args.wait in scan_buf:
                matched = True
            tail_window = scan_buf[-carry_len:] if carry_len > 0 else ""
        if r.get("panic_count", 0) > start_panics:
            panic_detected = True
        if panic_detected and args.stop_on_panic:
            break
        if matched:
            break
        if poll_interval > 0:
            time.sleep(poll_interval)

    if args.log_out:
        Path(args.log_out).write_text("".join(log_chunks), encoding="utf-8")

    return {
        "ok": matched and not panic_detected if args.wait else not panic_detected,
        "cycle": cycle_res,
        "matched": matched,
        "wait_pattern": args.wait,
        "panic_detected": panic_detected,
        "bytes_captured": total_bytes,
        "log_out": args.log_out,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--usb", default=os.environ.get("PI5_PICO_PORT"), help="Pico WH USB serial port (e.g. COM5 or /dev/ttyACM0)")
    p.add_argument("--http", default=os.environ.get("PI5_BMC_HTTP"), help="Pico WH HTTP base URL (e.g. http://192.168.1.50)")
    p.add_argument("--token", default=os.environ.get("PI5_BMC_TOKEN"), help="Optional X-API-Token header for HTTP mode")
    p.add_argument("--timeout", type=float, default=15.0)
    sub = p.add_subparsers(dest="action", required=True)

    sub.add_parser("status")
    sub.add_parser("ping")

    p_pwr = sub.add_parser("power")
    p_pwr.add_argument("op", choices=["on", "off", "hard-off", "cycle", "press"])
    p_pwr.add_argument("--ms", type=int, default=250)

    p_uart = sub.add_parser("uart")
    usub = p_uart.add_subparsers(dest="uop", required=True)
    utail = usub.add_parser("tail")
    utail.add_argument("--since", type=int, default=0)
    utail.add_argument("--follow", action="store_true")
    usend = usub.add_parser("send")
    usend.add_argument("text")
    uwait = usub.add_parser("wait")
    uwait.add_argument("pattern")
    uwait.add_argument("--wait-timeout", type=float, default=30.0)
    usub.add_parser("clear")

    p_bt = sub.add_parser("boot-test")
    p_bt.add_argument("--tftp-src", help="Optional kernel image to copy before cycling")
    p_bt.add_argument("--tftp-dst", help="Destination path in TFTP root")
    p_bt.add_argument("--wait", help="Substring milestone to wait for on Pi 5 UART")
    p_bt.add_argument("--log-out", help="Save captured serial output to file")
    p_bt.add_argument("--stop-on-panic", action="store_true")
    p_bt.add_argument("--quiet", action="store_true")
    p_bt.add_argument("--poll-interval", type=float, default=0.25, help="Poll interval in seconds (default 0.25)")

    p_morse = sub.add_parser("morse")
    p_morse.add_argument("text")
    p_morse.add_argument("--unit-ms", type=int, default=110)

    args = p.parse_args()
    client = BMCClient(usb_port=args.usb, http_url=args.http, token=args.token, timeout=args.timeout)
    try:
        if args.action == "status":
            print(json.dumps(client.rpc({"cmd": "status"}), indent=2))
        elif args.action == "ping":
            print(json.dumps(client.rpc({"cmd": "ping"}), indent=2))
        elif args.action == "power":
            op_map = {
                "on": {"cmd": "power_on"},
                "off": {"cmd": "power_off"},
                "hard-off": {"cmd": "power_hard_off"},
                "cycle": {"cmd": "power_cycle"},
                "press": {"cmd": "power_press", "ms": args.ms},
            }
            print(json.dumps(client.rpc(op_map[args.op]), indent=2))
        elif args.action == "morse":
            print(json.dumps(client.rpc({"cmd": "morse", "text": args.text, "unit_ms": args.unit_ms}), indent=2))
        elif args.action == "boot-test":
            res = cmd_boot_test(client, args)
            print("\n" + json.dumps(res, indent=2))
            sys.exit(0 if res["ok"] else 1)
        elif args.action == "uart":
            if args.uop == "clear":
                print(json.dumps(client.rpc({"cmd": "uart_clear"}), indent=2))
            elif args.uop == "send":
                text = args.text.encode("utf-8").decode("unicode_escape")
                print(json.dumps(client.rpc({"cmd": "uart_write", "data": text}), indent=2))
            elif args.uop == "wait":
                st = client.rpc({"cmd": "status"})
                res = client.rpc({
                    "cmd": "uart_wait",
                    "pattern": args.pattern,
                    "since": st["uart_rx_total"],
                    "timeout_ms": int(args.wait_timeout * 1000),
                })
                print(json.dumps(res, indent=2))
                sys.exit(0 if res.get("matched") else 1)
            elif args.uop == "tail":
                cursor = args.since
                if cursor == 0:
                    st = client.rpc({"cmd": "status"})
                    cursor = max(0, st["uart_rx_total"] - 4096)
                while True:
                    r = client.rpc({"cmd": "uart_read", "since": cursor, "max_bytes": 4096})
                    if not r.get("ok"):
                        time.sleep(0.1)
                        continue
                    cursor = r.get("next", cursor)
                    if r.get("data"):
                        sys.stdout.write(r["data"])
                        sys.stdout.flush()
                    if not args.follow:
                        break
                    time.sleep(0.15)
    finally:
        client.close()


if __name__ == "__main__":
    main()
