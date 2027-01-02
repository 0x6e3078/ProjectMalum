#!/usr/bin/env python3
"""
pi5_dhcp_server.py — Minimal RFC 2131 DHCP Server for direct PC <-> Pi 5 Gigabit Ethernet netboot.
Binds UDP 67 on the direct Ethernet interface (192.168.77.1) and leases 192.168.77.2
with Gateway=192.168.77.1 and TFTP Next-Server (siaddr)=192.168.77.1 + Option 43 RPi PXE.
"""
import argparse
import os
import socket
import struct

DHCP_MAGIC = b"\x63\x82\x53\x63"

def parse_options(data: bytes) -> dict:
    opts = {}
    i = 0
    while i < len(data):
        code = data[i]
        if code == 255:
            break
        if code == 0:
            i += 1
            continue
        if i + 1 >= len(data):
            break
        ln = data[i + 1]
        opts[code] = data[i + 2 : i + 2 + ln]
        i += 2 + ln
    return opts

def build_reply(req: bytes, msg_type: int, server_ip: str, client_ip: str) -> bytes:
    xid = req[4:8]
    flags = req[10:12]
    chaddr = req[28:44]
    siaddr = socket.inet_aton(server_ip)
    yiaddr = socket.inet_aton(client_ip)

    hdr = struct.pack(
        "!BBBBIHH4s4s4s4s16s64s128s",
        2,              # BOOTREPLY
        1,              # Ethernet
        6,              # MAC len
        0,              # hops
        struct.unpack("!I", xid)[0],
        0,              # secs
        struct.unpack("!H", flags)[0],
        b"\x00\x00\x00\x00", # ciaddr
        yiaddr,              # yiaddr
        siaddr,              # siaddr (TFTP server)
        b"\x00\x00\x00\x00", # giaddr
        chaddr,
        b"\x00" * 64,        # sname
        b"\x00" * 128,       # file
    )

    # Raspberry Pi vendor option 43 ("Raspberry Pi Boot")
    rpi_opt43 = b"\x06\x01\x03\x0a\x04\x00PXE\x09\x14\x00\x00\x11Raspberry Pi Boot"

    opts = bytearray(DHCP_MAGIC)
    opts += bytes([53, 1, msg_type])                           # DHCP Message Type
    opts += bytes([54, 4]) + siaddr                            # Server Identifier
    opts += bytes([51, 4]) + struct.pack("!I", 3600)           # Lease Time 1h
    opts += bytes([1, 4]) + socket.inet_aton("255.255.255.0")  # Subnet Mask
    opts += bytes([3, 4]) + siaddr                             # Router / Default Gateway
    opts += bytes([60, 9]) + b"PXEClient"                      # Vendor Class
    opts += bytes([66, len(server_ip)]) + server_ip.encode()   # TFTP Server Name
    opts += bytes([43, len(rpi_opt43)]) + rpi_opt43            # RPi PXE boot menu
    opts += b"\xff"
    return hdr + bytes(opts)

def build_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server-ip", default=os.environ.get("PI5_BIND", "192.168.77.1"))
    ap.add_argument("--client-ip", default=os.environ.get("PI5_HOST", "192.168.77.2"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("PI5_DHCP_PORT", "67")))
    ap.add_argument("--mac", default=os.environ.get("PI5_MAC"), help="Exact Pi MAC filter (overrides RPi OUI filter)")
    ap.add_argument(
        "--unicast",
        action="store_true",
        default=os.environ.get("PI5_DHCP_UNICAST") == "1",
        help="Reply by unicast to client_ip:68 from UDP 67 (for direct link with static ARP)",
    )
    return ap


def mac_allowed(mac: str, exact_mac: str | None) -> bool:
    RPI_OUIS = ("2c:cf:67", "d8:3a:dd", "e4:5f:01", "dc:a6:32", "b8:27:eb")
    norm = mac.lower().replace("-", ":")
    if exact_mac:
        return norm == exact_mac.lower().replace("-", ":")
    return norm.startswith(RPI_OUIS)


def main():
    args = build_parser().parse_args()

    # Windows requires binding 0.0.0.0:67 to receive 255.255.255.255 DHCP DISCOVERs!
    # Filter strictly to exact MAC (if given) or Raspberry Pi MAC OUIs.
    rx_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    rx_sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    rx_sock.bind(("0.0.0.0", args.port))

    tx_sock = None
    if not args.unicast:
        tx_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        tx_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        tx_sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        tx_sock.bind((args.server_ip, 0))

    scope = f"exact MAC {args.mac.lower()}" if args.mac else "RPi OUI only"
    mode = "unicast" if args.unicast else "broadcast"
    print(f"[DHCP] Listening 0.0.0.0:{args.port} ({scope}, {mode}) -> offering {args.client_ip} from {args.server_ip}", flush=True)

    while True:
        try:
            data, addr = rx_sock.recvfrom(2048)
        except ConnectionResetError:
            continue
        if len(data) < 240 or data[236:240] != DHCP_MAGIC:
            continue
        mac = ":".join(f"{b:02x}" for b in data[28:34])
        if not mac_allowed(mac, args.mac):
            continue
        opts = parse_options(data[240:])
        opt53 = opts.get(53)
        mtype = opt53[0] if opt53 else 0
        dst = (args.client_ip, 68) if args.unicast else ("255.255.255.255", 68)
        send_sock = rx_sock if args.unicast else tx_sock
        if mtype == 1:  # DISCOVER -> OFFER
            print(f"[DHCP] DISCOVER from RPi {mac} -> OFFER {args.client_ip} (gw/tftp={args.server_ip})", flush=True)
            reply = build_reply(data, 2, args.server_ip, args.client_ip)
            send_sock.sendto(reply, dst)
        elif mtype == 3:  # REQUEST -> ACK
            print(f"[DHCP] REQUEST  from RPi {mac} -> ACK   {args.client_ip} (gw/tftp={args.server_ip})", flush=True)
            reply = build_reply(data, 5, args.server_ip, args.client_ip)
            send_sock.sendto(reply, dst)

if __name__ == "__main__":
    main()
