import argparse
import os
import socket


def build_parser():
    ap = argparse.ArgumentParser(description="Run a shell command on the Pi 5 rescue TCP console.")
    ap.add_argument("--host", default=os.environ.get("PI5_HOST", "192.168.77.2"))
    ap.add_argument("--port", type=int, default=int(os.environ.get("PI5_CTRL_PORT", "2324")))
    ap.add_argument("cmd", nargs="?", default="uname -a")
    return ap


def main():
    args = build_parser().parse_args()
    s = socket.create_connection((args.host, args.port), timeout=15)
    s.settimeout(20)
    marker = "__PI5_QUERY_DONE__"
    s.sendall(f"{args.cmd}\necho {marker}\nexit\n".encode("utf-8"))
    out = b""
    while marker.encode() not in out:
        d = s.recv(65536)
        if not d:
            break
        out += d
    s.close()
    text = out.decode("utf-8", errors="replace")
    print(text.split(marker)[0], end="")


if __name__ == "__main__":
    main()
