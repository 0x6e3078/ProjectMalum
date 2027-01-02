#!/usr/bin/env python3
"""
pi5_tftp_server.py — Zero-dependency RFC 1350 + RFC 2348/2349/7440 TFTP Server
for Raspberry Pi 5 Native EEPROM Gigabit Network Boot (BOOT_ORDER=0xf12).

Supports:
  - RRQ (Read Request) with RFC 2348 blksize (up to 65464), tsize, timeout
  - RFC 7440 windowsize (fast multi-block streaming over Gigabit Ethernet!)
  - Multi-threaded per-transfer ephemeral UDP sockets (handles concurrent Pi 5 probes)
  - Optional Pi 5 serial-number prefix fallback (strips `<8-hex-serial>/` if present)
  - Clean request/transfer logging for autonomous bring-up verification
"""
import argparse
import os
import socket
import struct
import threading
import time
from pathlib import Path

OP_RRQ   = 1
OP_WRQ   = 2
OP_DATA  = 3
OP_ACK   = 4
OP_ERROR = 5
OP_OACK  = 6

_LOG_LOCK = threading.Lock()


def _log(msg: str):
    with _LOG_LOCK:
        print(msg, flush=True)


def send_error(sock, addr, code, msg):
    pkt = struct.pack("!HH", OP_ERROR, code) + msg.encode("ascii", "replace") + b"\x00"
    sock.sendto(pkt, addr)


def resolve_file(root: Path, filename: str):
    clean = filename.lstrip("/\\").replace("\\", "/")
    while "//" in clean:
        clean = clean.replace("//", "/")
    # A colon makes a Windows drive path, which would replace root altogether.
    if ".." in clean.split("/") or ":" in clean:
        return None
    root_resolved = root.resolve()
    p = root / clean
    if p.is_file() and p.resolve().is_relative_to(root_resolved):
        return p
    # Fallback: strip Pi 5 serial prefix (e.g., "12345678/config.txt" -> "config.txt")
    parts = clean.split("/", 1)
    if len(parts) == 2:
        p2 = root / parts[1]
        if p2.is_file() and p2.resolve().is_relative_to(root_resolved):
            return p2
    return None


def negotiate(opts: dict, fsize: int):
    """Limit the options the client asked for. Returns block size, window size and the options to confirm."""
    blksize = 512
    windowsize = 1
    confirm = {}
    if "blksize" in opts:
        blksize = confirm["blksize"] = max(512, min(65464, int(opts["blksize"])))
    if "tsize" in opts:
        confirm["tsize"] = fsize
    if "timeout" in opts:
        confirm["timeout"] = max(1, min(60, int(opts["timeout"])))
    if "windowsize" in opts:
        windowsize = confirm["windowsize"] = max(1, min(16, int(opts["windowsize"])))
    return blksize, windowsize, confirm


def send_oack(tsock, client_addr, filename: str, confirm: dict) -> bool:
    """Confirm the options (RFC 2347) and wait for the client's ACK of block 0."""
    oack = struct.pack("!H", OP_OACK)
    for k, v in confirm.items():
        oack += f"{k}\0{v}\0".encode("ascii")
    for _ in range(6):
        tsock.sendto(oack, client_addr)
        try:
            resp, raddr = tsock.recvfrom(512)
        except (socket.timeout, ConnectionResetError):
            continue
        if raddr == client_addr and len(resp) >= 4:
            rop, rblk = struct.unpack("!HH", resp[:4])
            if rop == OP_ACK and rblk == 0:
                return True
            if rop == OP_ERROR:
                return False
    _log(f"[TFTP] {client_addr[0]} '{filename}' OACK timeout")
    return False


def wait_for_ack(tsock, client_addr, first: int, end: int):
    """Wait for the ACK of blocks first..end-1.

    Returns the first block that still has to be sent: end, or less if the client went silent. None: it gave up.
    """
    while True:
        try:
            resp, raddr = tsock.recvfrom(512)
        except (socket.timeout, ConnectionResetError):
            return first
        if raddr != client_addr or len(resp) < 4:
            continue
        rop, rblk = struct.unpack("!HH", resp[:4])
        if rop == OP_ERROR:
            return None
        if rop == OP_ACK:
            # Block numbers are 16 bits and wrap, so look for the number inside this window only. An ACK in the
            # middle of the window means that the block after it was lost.
            for bi in range(first, end):
                if ((bi + 1) & 0xFFFF) == rblk:
                    first = bi + 1
                    break
            if first == end:
                return end


def send_blocks(tsock, client_addr, filename: str, data: bytes, blksize: int, windowsize: int) -> bool:
    # The client takes a short block as the end, so an exact multiple of blksize needs an empty one after it.
    total_blocks = (len(data) // blksize) + 1
    first = 0  # counts from 0; the number on the wire is (first + 1) & 0xFFFF
    while first < total_blocks:
        end = min(total_blocks, first + windowsize)
        for _ in range(8):
            for bi in range(first, end):
                chunk = data[bi * blksize : (bi + 1) * blksize]
                tsock.sendto(struct.pack("!HH", OP_DATA, (bi + 1) & 0xFFFF) + chunk, client_addr)
            first = wait_for_ack(tsock, client_addr, first, end)
            if first is None:
                _log(f"[TFTP] {client_addr[0]} aborted '{filename}'")
                return False
            if first == end:
                break
        else:
            _log(f"[TFTP] {client_addr[0]} timeout on '{filename}' @ block {first}")
            return False
    return True


def handle_rrq(root: Path, client_addr, filename: str, opts: dict, local_ip: str = "0.0.0.0"):
    t0 = time.monotonic()
    path = resolve_file(root, filename)
    tsock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        tsock.bind((local_ip or "0.0.0.0", 0))
        tsock.settimeout(3.0)
        if path is None:
            _log(f"[TFTP] {client_addr[0]} RRQ '{filename}' -> NOT FOUND")
            send_error(tsock, client_addr, 1, f"File not found: {filename}")
            return

        data = path.read_bytes()
        fsize = len(data)
        try:
            blksize, windowsize, confirm = negotiate(opts, fsize)
        except ValueError:
            _log(f"[TFTP] {client_addr[0]} RRQ '{filename}' -> INVALID OPTIONS")
            send_error(tsock, client_addr, 8, "Invalid TFTP options")
            return
        if "timeout" in confirm:
            tsock.settimeout(float(confirm["timeout"]))
        _log(
            f"[TFTP] {client_addr[0]} RRQ '{filename}' -> {path.name} "
            f"({fsize:,} B, blksize={blksize}, win={windowsize})"
        )
        if confirm and not send_oack(tsock, client_addr, filename, confirm):
            return
        if not send_blocks(tsock, client_addr, filename, data, blksize, windowsize):
            return

        dt = max(0.001, time.monotonic() - t0)
        mbps = (fsize / (1024 * 1024)) / dt
        _log(f"[TFTP] DONE '{filename}' ({fsize:,} B in {dt:.3f}s, {mbps:.1f} MiB/s)")
    finally:
        tsock.close()


def build_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="TFTP root directory")
    ap.add_argument(
        "--bind",
        default=os.environ.get("PI5_TFTP_BIND", "0.0.0.0"),
        help="Bind IP address (or comma-separated list, e.g. 192.0.2.10,192.168.77.1)",
    )
    ap.add_argument("--extra-bind", action="append", default=[], help="Additional bind IP address (repeatable)")
    ap.add_argument("--allow-ip", default=os.environ.get("PI5_TFTP_ALLOW_IP"), help="Optional comma-separated client IP allowlist")
    ap.add_argument("--port", type=int, default=int(os.environ.get("PI5_TFTP_PORT", "69")), help="UDP port (default 69)")
    return ap


def parse_bind_ips(bind: str, extra: list[str] | None = None) -> list[str]:
    ips = [ip.strip() for ip in bind.split(",") if ip.strip()]
    for item in extra or []:
        ips.extend(ip.strip() for ip in item.split(",") if ip.strip())
    seen = []
    for ip in ips:
        if ip not in seen:
            seen.append(ip)
    return seen or ["0.0.0.0"]


def open_listener_socket(bind_ip: str, port: int) -> socket.socket:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((bind_ip, port))
    except Exception:
        sock.close()
        raise
    return sock


def serve_listener(root: Path, bind_ip: str, port: int, allow_ips: set[str] | None, sock: socket.socket | None = None):
    owned = sock is None
    if sock is None:
        sock = open_listener_socket(bind_ip, port)
    scope = f" (allow={','.join(sorted(allow_ips))})" if allow_ips else ""
    _log(f"[TFTP] Serving {root} on udp://{bind_ip}:{port}{scope}")

    try:
        while True:
            try:
                pkt, addr = sock.recvfrom(2048)
            except ConnectionResetError:
                continue
            if allow_ips and addr[0] not in allow_ips:
                continue
            if len(pkt) < 4:
                continue
            op = struct.unpack("!H", pkt[:2])[0]
            if op == OP_RRQ:
                parts = pkt[2:].split(b"\x00")
                if len(parts) < 2:
                    continue
                fname = parts[0].decode("ascii", "replace")
                opts = {}
                idx = 2
                while idx + 1 < len(parts) and parts[idx]:
                    k = parts[idx].decode("ascii", "replace").lower()
                    v = parts[idx + 1].decode("ascii", "replace").lower()
                    opts[k] = v
                    idx += 2
                threading.Thread(
                    target=handle_rrq, args=(root, addr, fname, opts, bind_ip), daemon=True
                ).start()
            else:
                send_error(sock, addr, 4, "Only RRQ supported")
    finally:
        if owned:
            sock.close()


def main():
    args = build_parser().parse_args()

    root = Path(args.root).resolve()
    root.mkdir(parents=True, exist_ok=True)
    allow_ips = {ip.strip() for ip in args.allow_ip.split(",") if ip.strip()} if args.allow_ip else None
    bind_ips = parse_bind_ips(args.bind, args.extra_bind)

    sockets = []
    try:
        for ip in bind_ips:
            sockets.append((ip, open_listener_socket(ip, args.port)))
    except Exception:
        for _, s in sockets:
            s.close()
        raise

    try:
        if len(sockets) == 1:
            ip, sock = sockets[0]
            serve_listener(root, ip, args.port, allow_ips, sock=sock)
            return

        threads = [
            threading.Thread(
                target=serve_listener, args=(root, ip, args.port, allow_ips, sock), daemon=True
            )
            for ip, sock in sockets
        ]
        for t in threads:
            t.start()
        while any(t.is_alive() for t in threads):
            for t in threads:
                t.join(0.5)
    finally:
        for _, s in sockets:
            s.close()


if __name__ == "__main__":
    main()
