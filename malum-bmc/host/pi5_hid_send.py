#!/usr/bin/env python3
"""Send HID keyboard and mouse events over 1 Gbps Ethernet UDP :9999 to Pi 5 XNU."""
import argparse
import os
import socket
import struct
import time

# Apple ADB virtual keycodes (matching appleUSAKeyMap)
ADB_KEYS = {
    'a': 0x00, 's': 0x01, 'd': 0x02, 'f': 0x03, 'h': 0x04, 'g': 0x05,
    'z': 0x06, 'x': 0x07, 'c': 0x08, 'v': 0x09, 'b': 0x0b, 'q': 0x0c,
    'w': 0x0d, 'e': 0x0e, 'r': 0x0f, 'y': 0x10, 't': 0x11,
    '1': 0x12, '2': 0x13, '3': 0x14, '4': 0x15, '6': 0x16, '5': 0x17,
    '=': 0x18, '9': 0x19, '7': 0x1a, '-': 0x1b, '8': 0x1c, '0': 0x1d,
    ']': 0x1e, 'o': 0x1f, 'u': 0x20, '[': 0x21, 'i': 0x22, 'p': 0x23,
    '\n': 0x24, '\r': 0x24, 'l': 0x25, 'j': 0x26, "'": 0x27, 'k': 0x28,
    ';': 0x29, '\\': 0x2a, ',': 0x2b, '/': 0x2c, 'n': 0x2d, 'm': 0x2e,
    '.': 0x2f, '\t': 0x30, ' ': 0x31, '`': 0x32, '\b': 0x33,
}
NAMED_KEYS = {
    'return': 0x24, 'enter': 0x24, 'tab': 0x30, 'space': 0x31,
    'backspace': 0x33, 'esc': 0x35, 'escape': 0x35,
    'cmd': 0x37, 'shift': 0x38, 'opt': 0x3a, 'ctrl': 0x3b,
    'left': 0x7b, 'right': 0x7c, 'down': 0x7d, 'up': 0x7e,
}

def send_pkt(sock, addr, pkt):
    for _ in range(3):
        sock.sendto(pkt, addr)
        try:
            data, _ = sock.recvfrom(64)
            if data == b'RVOK':
                return True
        except socket.timeout:
            pass
    return False

def send_key(sock, addr, code, down):
    pkt = b'RVKY' + struct.pack('>BBH', code & 0xFF, 1 if down else 0, 0)
    return send_pkt(sock, addr, pkt)

def send_mouse(sock, addr, dx, dy, buttons):
    pkt = b'RVMS' + struct.pack('>hhBB', dx, dy, buttons & 0xFF, 0)
    return send_pkt(sock, addr, pkt)

def build_parser():
    p = argparse.ArgumentParser()
    p.add_argument('--host', default=os.environ.get('PI5_HOST', '192.168.77.2'))
    p.add_argument('--port', type=int, default=int(os.environ.get('PI5_UDP_PORT', '9999')))
    p.add_argument('--type', dest='text', help='Type ASCII string (use \\n for Return)')
    p.add_argument('--key', help='Tap a named key (return, esc, space, up, down, ...)')
    p.add_argument('--move', help='Relative mouse move dx,dy (e.g. 20,10)')
    p.add_argument('--click', action='store_true', help='Left-click after move')
    p.add_argument('--abs', help='Move to approximate x,y by homing top-left then stepping')
    return p


def main():
    args = build_parser().parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(0.3)
    addr = (args.host, args.port)

    if args.abs:
        tx, ty = [int(v) for v in args.abs.split(',')]
        # Home cursor to (0,0) in smooth steps
        for _ in range(12):
            send_mouse(sock, addr, -120, -120, 0)
            time.sleep(0.015)
        # Step toward target (note: macOS pointer acceleration may scale large steps,
        # so use small gentle steps of <= 16 px!)
        cx, cy = 0, 0
        while cx < tx or cy < ty:
            sx = min(12, tx - cx)
            sy = min(12, ty - cy)
            send_mouse(sock, addr, sx, sy, 0)
            cx += sx
            cy += sy
            time.sleep(0.012)
        if args.click:
            time.sleep(0.05)
            send_mouse(sock, addr, 0, 0, 1)
            time.sleep(0.06)
            send_mouse(sock, addr, 0, 0, 0)
        print(f"ABS_DONE ({tx},{ty}) click={args.click}")

    if args.move:
        dx, dy = [int(v) for v in args.move.split(',')]
        ok = send_mouse(sock, addr, dx, dy, 0)
        if args.click:
            time.sleep(0.05)
            send_mouse(sock, addr, 0, 0, 1)
            time.sleep(0.06)
            send_mouse(sock, addr, 0, 0, 0)
        print(f"MOVE_DONE dx={dx} dy={dy} click={args.click} ok={ok}")

    if args.text is not None:
        SHIFT_MAP = {
            '_': '-', '+': '=', '!': '1', '@': '2', '#': '3', '$': '4',
            '%': '5', '^': '6', '&': '7', '*': '8', '(': '9', ')': '0',
            ':': ';', '"': "'", '<': ',', '>': '.', '?': '/', '|': '\\',
            '{': '[', '}': ']', '~': '`',
        }
        text = args.text.replace('\\n', '\n')
        for ch in text:
            if ch in SHIFT_MAP:
                shift = True
                low = SHIFT_MAP[ch]
            else:
                shift = ch.isupper()
                low = ch.lower()
            if low not in ADB_KEYS:
                raise SystemExit(f"Unsupported char: {ch!r}")
            code = ADB_KEYS[low]
            if shift:
                send_key(sock, addr, 0x38, True)
                time.sleep(0.02)
            send_key(sock, addr, code, True)
            time.sleep(0.03)
            send_key(sock, addr, code, False)
            time.sleep(0.03)
            if shift:
                send_key(sock, addr, 0x38, False)
                time.sleep(0.02)
        print(f"TYPE_DONE len={len(text)}")

    if args.key:
        k = args.key.lower()
        code = NAMED_KEYS[k] if k in NAMED_KEYS else ADB_KEYS[k]
        ok1 = send_key(sock, addr, code, True)
        time.sleep(0.04)
        ok2 = send_key(sock, addr, code, False)
        print(f"KEY_DONE {args.key} (0x{code:02x}) ok={ok1 and ok2}")

if __name__ == '__main__':
    main()
