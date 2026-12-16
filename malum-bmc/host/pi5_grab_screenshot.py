#!/usr/bin/env python3
"""Capture live 1024x768x32 screenshots directly from physical Raspberry Pi 5
running macOS Big Sur 11.6 over 1 Gbps RP1 Ethernet (UDP port 9999).
Uses pure Python stdlib (socket + zlib PNG writer).
"""
import argparse
import os, socket, struct, time, zlib
from pathlib import Path


def write_png_rgb(path: Path, width: int, height: int, bgra_rows: list[bytes]):
    def png_chunk(ctype: bytes, data: bytes) -> bytes:
        c = ctype + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c) & 0xFFFFFFFF)

    raw = bytearray()
    non_black = 0
    for y in range(height):
        row = bgra_rows[y]
        raw.append(0)  # PNG filter type 0 (None)
        # Convert BGRA (x8r8g8b8 little-endian) -> RGB
        rgb = bytearray(width * 3)
        rgb[0::3] = row[2::4]  # R
        rgb[1::3] = row[1::4]  # G
        rgb[2::3] = row[0::4]  # B
        raw.extend(rgb)
        # Sample every 16th pixel for quick non-black check
        for i in range(0, len(rgb), 48):
            if rgb[i] or rgb[i + 1] or rgb[i + 2]:
                non_black += 1

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    png = (
        b"\x89PNG\r\n\x1a\n"
        + png_chunk(b"IHDR", ihdr)
        + png_chunk(b"IDAT", zlib.compress(bytes(raw), level=6))
        + png_chunk(b"IEND", b"")
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png)
    return non_black, (width // 16) * height


def grab_screenshot(host: str, port: int, out_path: Path, timeout: float = 5.0, bind: str = "192.168.77.1"):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 * 1024 * 1024)
    sock.bind((bind, 0))
    sock.settimeout(0.8)

    width = 1024
    height = 768
    subs_per_row = 4
    received = {}  # (row, sub) -> bytes

    t0 = time.time()

    def request_range(start_row: int, count: int):
        req = b"RVSS" + struct.pack(">HH", start_row, count) + b"\x00" * 8
        sock.sendto(req, (host, port))

    # Request in 128-row bands so UDP socket buffer stays completely effortless
    for band_start in range(0, height, 128):
        request_range(band_start, min(128, height - band_start))
        deadline = time.time() + 1.5
        while time.time() < deadline:
            try:
                pkt, _ = sock.recvfrom(2048)
            except socket.timeout:
                break
            if len(pkt) < 16 or pkt[:4] != b"RVFR":
                continue
            w, h, row, sub, _seq = struct.unpack(">HHHHI", pkt[4:16])
            width, height = w, h
            subs_per_row = (w * 4 + 1023) // 1024
            if 0 <= row < height and 0 <= sub < subs_per_row:
                received[(row, sub)] = pkt[16:]
            if all((r, s) in received for r in range(band_start, min(height, band_start + 128)) for s in range(subs_per_row)):
                break

    # Retry any missing rows OR rows caught mid-IOMFB-clear (all-zero or solid-black 256px slice)
    ZERO = b"\x00" * 1024
    BLK = b"\x00\x00\x00\xff" * 256
    for _round in range(5):
        missing_rows = sorted({
            r for r in range(height)
            if any((r, s) not in received or received[(r, s)] in (ZERO, BLK) for s in range(subs_per_row))
        })
        if not missing_rows or len(missing_rows) > height // 2:
            # If >50% of screen is genuinely black (e.g. Apple boot logo / login screen), only retry truly missing chunks
            missing_rows = sorted({
                r for r in range(height)
                if any((r, s) not in received for s in range(subs_per_row))
            })
            if not missing_rows:
                break
        for r in missing_rows:
            for s in range(subs_per_row):
                received.pop((r, s), None)
        # Coalesce contiguous runs
        i = 0
        while i < len(missing_rows):
            j = i
            while j + 1 < len(missing_rows) and missing_rows[j + 1] == missing_rows[j] + 1 and (j - i) < 64:
                j += 1
            request_range(missing_rows[i], j - i + 1)
            i = j + 1
        deadline = time.time() + 1.2
        while time.time() < deadline:
            try:
                pkt, _ = sock.recvfrom(2048)
            except socket.timeout:
                break
            if len(pkt) < 16 or pkt[:4] != b"RVFR":
                continue
            w, h, row, sub, _seq = struct.unpack(">HHHHI", pkt[4:16])
            if 0 <= row < height and 0 <= sub < subs_per_row:
                received[(row, sub)] = pkt[16:]

    sock.close()
    dt_ms = (time.time() - t0) * 1000.0
    total_chunks = height * subs_per_row
    got_chunks = len(received)
    if got_chunks == 0:
        raise RuntimeError(f"No RVFR packets received from {host}:{port}")

    rows = []
    for r in range(height):
        buf = bytearray()
        for s in range(subs_per_row):
            chunk = received.get((r, s), b"\x00" * 1024)
            buf.extend(chunk)
        rows.append(bytes(buf[: width * 4]))

    non_black, sampled = write_png_rgb(out_path, width, height, rows)
    print(
        f"CAPTURED {out_path} ({width}x{height}): {got_chunks}/{total_chunks} chunks "
        f"({100.0 * got_chunks / total_chunks:.2f}%) in {dt_ms:.0f} ms, "
        f"non-black={non_black}/{sampled}",
        flush=True,
    )
    return got_chunks, total_chunks, non_black, sampled


def build_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default=os.environ.get("PI5_HOST", "192.168.77.2"))
    ap.add_argument("--bind", default=os.environ.get("PI5_BIND", "192.168.77.1"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("PI5_UDP_PORT", "9999")))
    ap.add_argument("--out", type=Path, required=True)
    return ap


def main():
    args = build_parser().parse_args()
    grab_screenshot(args.host, args.port, args.out, bind=args.bind)


if __name__ == "__main__":
    main()
