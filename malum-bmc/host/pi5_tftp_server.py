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


def send_error(sock, addr, code, msg):
    pkt = struct.pack("!HH", OP_ERROR, code) + msg.encode("ascii", "replace") + b"\x00"
    sock.sendto(pkt, addr)


def resolve_file(root: Path, filename: str):
    clean = filename.lstrip("/\\").replace("\\", "/")
    while "//" in clean:
        clean = clean.replace("//", "/")
    if ".." in clean.split("/"):
        return None
    p = root / clean
    if p.is_file():
        return p
    # Fallback: strip Pi 5 serial prefix (e.g., "12345678/config.txt" -> "config.txt")
    parts = clean.split("/", 1)
    if len(parts) == 2:
        p2 = root / parts[1]
        if p2.is_file():
            return p2
    return None


def handle_rrq(root: Path, client_addr, filename: str, opts: dict):
    t0 = time.monotonic()
    path = resolve_file(root, filename)
    tsock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    tsock.bind(("0.0.0.0", 0))
    tsock.settimeout(float(opts.get("timeout", "3")))

    try:
        if path is None:
            print(f"[TFTP] {client_addr[0]} RRQ '{filename}' -> NOT FOUND", flush=True)
            send_error(tsock, client_addr, 1, f"File not found: {filename}")
            return

        data = path.read_bytes()
        fsize = len(data)

        blksize = 512
        windowsize = 1
        oack_pairs = []

        if "blksize" in opts:
            blksize = max(512, min(65464, int(opts["blksize"])))
            oack_pairs.append(("blksize", str(blksize)))
        if "tsize" in opts:
            oack_pairs.append(("tsize", str(fsize)))
        if "timeout" in opts:
            to = max(1, min(60, int(opts["timeout"])))
            tsock.settimeout(float(to))
            oack_pairs.append(("timeout", str(to)))
        if "windowsize" in opts:
            windowsize = max(1, min(16, int(opts["windowsize"])))
            oack_pairs.append(("windowsize", str(windowsize)))

        print(
            f"[TFTP] {client_addr[0]} RRQ '{filename}' -> {path.name} "
            f"({fsize:,} B, blksize={blksize}, win={windowsize})",
            flush=True,
        )

        # Send OACK if any RFC 2347 options were negotiated
        if oack_pairs:
            oack = struct.pack("!H", OP_OACK)
            for k, v in oack_pairs:
                oack += k.encode("ascii") + b"\x00" + v.encode("ascii") + b"\x00"
            acked = False
            for _ in range(6):
                tsock.sendto(oack, client_addr)
                try:
                    resp, raddr = tsock.recvfrom(512)
                    if raddr == client_addr and len(resp) >= 4:
                        rop, rblk = struct.unpack("!HH", resp[:4])
                        if rop == OP_ACK and rblk == 0:
                            acked = True
                            break
                        if rop == OP_ERROR:
                            return
                except socket.timeout:
                    continue
            if not acked:
                print(f"[TFTP] {client_addr[0]} '{filename}' OACK timeout", flush=True)
                return

        # Total blocks (exact multiple of blksize requires trailing 0-byte DATA packet)
        total_blocks = (fsize // blksize) + 1
        block_idx = 0  # 0-based index -> TFTP block number is (block_idx + 1) & 0xFFFF

        while block_idx < total_blocks:
            win_end = min(total_blocks, block_idx + windowsize)
            retries = 0
            while retries < 8:
                for bi in range(block_idx, win_end):
                    start = bi * blksize
                    chunk = data[start : start + blksize]
                    blk_num = (bi + 1) & 0xFFFF
                    pkt = struct.pack("!HH", OP_DATA, blk_num) + chunk
                    tsock.sendto(pkt, client_addr)

                expected_blk = win_end & 0xFFFF
                try:
                    while True:
                        resp, raddr = tsock.recvfrom(512)
                        if raddr != client_addr or len(resp) < 4:
                            continue
                        rop, rblk = struct.unpack("!HH", resp[:4])
                        if rop == OP_ERROR:
                            print(f"[TFTP] {client_addr[0]} aborted '{filename}'", flush=True)
                            return
                        if rop == OP_ACK:
                            if rblk == expected_blk:
                                block_idx = win_end
                                retries = -1
                                break
                            # Partial window ACK: advance if it matches inside current window
                            for bi in range(block_idx, win_end):
                                if ((bi + 1) & 0xFFFF) == rblk:
                                    block_idx = bi + 1
                                    break
                except socket.timeout:
                    retries += 1
                    continue
                if retries == -1:
                    break
            if retries >= 8:
                print(f"[TFTP] {client_addr[0]} timeout on '{filename}' @ block {block_idx}", flush=True)
                return

        dt = max(0.001, time.monotonic() - t0)
        mbps = (fsize / (1024 * 1024)) / dt
        print(f"[TFTP] DONE '{filename}' ({fsize:,} B in {dt:.3f}s, {mbps:.1f} MiB/s)", flush=True)
    finally:
        tsock.close()


def build_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", required=True, help="TFTP root directory")
    ap.add_argument("--bind", default=os.environ.get("PI5_TFTP_BIND", "0.0.0.0"), help="Bind IP address")
    ap.add_argument("--port", type=int, default=int(os.environ.get("PI5_TFTP_PORT", "69")), help="UDP port (default 69)")
    return ap


def main():
    args = build_parser().parse_args()

    root = Path(args.root).resolve()
    root.mkdir(parents=True, exist_ok=True)

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((args.bind, args.port))
    print(f"[TFTP] Serving {root} on udp://{args.bind}:{args.port}", flush=True)

    while True:
        pkt, addr = sock.recvfrom(2048)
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
                target=handle_rrq, args=(root, addr, fname, opts), daemon=True
            ).start()
        else:
            send_error(sock, addr, 4, "Only RRQ supported")


if __name__ == "__main__":
    main()
