#!/usr/bin/env python3
"""Safely stream our golden 64 GiB sparse Big Sur Desktop APFS disk image
(apfs-root-desktop.raw, ~16 GiB actual data) onto the Pi 5's 128 GB microSD card
(/dev/mmcblk0) over 1 Gbps direct Ethernet, AFTER verifying 100% SHA-256 backup
completion of the user's Nintendo 3DS SD card!
"""
import argparse
import os, base64, hashlib, json, socket, struct, time
from pathlib import Path

PI5_HOST = os.environ.get("PI5_HOST", "192.168.77.2")
PI5_CTRL_PORT = int(os.environ.get("PI5_CTRL_PORT", "2324"))
PI5_DATA_PORT = int(os.environ.get("PI5_DATA_PORT", "2326"))
CHUNK_SIZE = 1024 * 1024  # 1 MiB


def pi5_exec(cmd_str: str, timeout: int = 120) -> str:
    marker = "__PI5_FLASH_DONE__"
    last_err = None
    for _ in range(20):
        try:
            s = socket.create_connection((PI5_HOST, PI5_CTRL_PORT), timeout=30)
            break
        except OSError as e:
            last_err = e
            time.sleep(0.25)
    else:
        raise last_err
    s.settimeout(timeout)
    s.sendall(f"{cmd_str}\necho {marker}\nexit\n".encode("utf-8"))
    out = b""
    m = marker.encode("ascii")
    while m not in out:
        d = s.recv(65536)
        if not d:
            break
        out += d
    s.close()
    return out.decode("utf-8", errors="replace").split(marker)[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--verify-report", type=Path, required=True,
                    help="Path to pi5_3ds_backup_verified.json (HARD SAFETY GATE)")
    ap.add_argument("--image", type=Path, required=True,
                    help="Path to apfs-root-desktop.raw (WSL path or local)")
    ap.add_argument("--sparse-writer-bin", type=Path, required=True,
                    help="Static aarch64 sparse_writer ELF")
    args = ap.parse_args()

    # 1. HARD SAFETY GATE: NEVER touch /dev/mmcblk0 unless 3DS backup is 100% SHA-256 verified!
    if not args.verify_report.is_file():
        raise SystemExit(f"SAFETY ABORT: verification report missing: {args.verify_report}")
    rep = json.loads(args.verify_report.read_text())
    if not (rep.get("verified") is True and rep.get("missing_count") == 0 and
            rep.get("mismatch_count") == 0 and rep.get("pi5_file_count", 0) >= 1000 and
            rep.get("pi5_hashed_count") == rep.get("pi5_file_count")):
        raise SystemExit(f"SAFETY ABORT: 3DS backup NOT 100% verified! Report: {rep}")
    print(f"[SAFETY GATE PASSED] 3DS backup 100% SHA-256 verified: "
          f"{rep['pi5_file_count']} files, {rep['total_bytes'] / (1024**3):.2f} GiB", flush=True)

    # 2. Upload static aarch64 sparse_writer to Pi 5 /tmp/sparse_writer
    print("[1/4] Uploading static aarch64 sparse_writer & unmounting /mnt/sd...", flush=True)
    b64 = base64.b64encode(args.sparse_writer_bin.read_bytes()).decode("ascii")
    out = pi5_exec(
        "umount /mnt/sd 2>/dev/null || true\n"
        f"cat << 'EOF_SW' | base64 -d > /tmp/sparse_writer\n{b64}\nEOF_SW\n"
        "chmod 755 /tmp/sparse_writer\n"
        "ls -lh /tmp/sparse_writer /dev/mmcblk0\n"
        "cat /sys/block/mmcblk0/size",
        timeout=60,
    )
    print(out, flush=True)

    # 3. Start sparse_writer listener on Pi 5 port 2326 (backgrounded via ctrl port)
    print("[2/4] Starting sparse_writer (BLKDISCARD + BLKZEROOUT) on Pi 5 :2326...", flush=True)
    pi5_exec(
        "rm -f /tmp/sw.log\n"
        "nohup sh -c 'nc -l -p 2326 | /tmp/sparse_writer /dev/mmcblk0 --discard > /tmp/sw.log 2>&1' </dev/null >/dev/null 2>&1 &\n"
        "sleep 1",
        timeout=30,
    )
    # Zero chunks are skipped below, which is only correct once the whole card reads as zero.
    # sparse_writer prints READY after BLKZEROOUT succeeds (can take a while without
    # hardware write-zeroes) and exits before reading anything if it fails.
    zero_deadline = time.time() + 3 * 3600
    while True:
        log = pi5_exec("cat /tmp/sw.log 2>/dev/null; pidof sparse_writer >/dev/null && echo SW_RUNNING", timeout=30)
        if "READY" in log:
            break
        if "SW_RUNNING" not in log:
            raise RuntimeError(f"sparse_writer could not zero the card, nothing was written:\n{log}")
        if time.time() > zero_deadline:
            raise RuntimeError("Timed out waiting for BLKZEROOUT on the Pi 5")
        time.sleep(10)

    # 4. Stream non-zero 1 MiB chunks + explicit zero headers/tail from apfs-root-desktop.raw
    img_size = args.image.stat().st_size
    print(f"[3/4] Streaming {args.image} ({img_size / (1024**3):.2f} GiB virtual) over 1 Gbps Ethernet...", flush=True)
    for _ in range(25):
        try:
            sock = socket.create_connection((PI5_HOST, PI5_DATA_PORT), timeout=30)
            break
        except OSError:
            time.sleep(0.3)
    else:
        raise RuntimeError("Could not connect to Pi 5 sparse_writer on :2326")
    sock.settimeout(300)

    zero_1m = b"\x00" * CHUNK_SIZE
    sent_data = 0
    sent_zero = 0
    sample_hashes = {}  # offset -> sha256 for post-flash readback verification
    t0 = time.time()
    last_log = t0

    with args.image.open("rb") as f:
        off = 0
        while off < img_size:
            buf = f.read(CHUNK_SIZE)
            if not buf:
                break
            n = len(buf)
            # Explicitly zero first 16 MiB and last 16 MiB of 64 GiB image even if sparse;
            # skip middle zero holes: sparse_writer zeroed the whole card (BLKZEROOUT) first.
            is_edge = (off < 16 * 1024 * 1024) or (off >= img_size - 16 * 1024 * 1024)
            if buf == zero_1m[:n]:
                if is_edge:
                    sock.sendall(struct.pack("<QI", off, 0x80000000 | n))
                    sent_zero += n
            else:
                sock.sendall(struct.pack("<QI", off, n))
                sock.sendall(buf)
                sent_data += n
                # Record first 2 chunks (GPT + EFI) and every 2 GiB non-zero chunk for readback check
                if off < 2 * CHUNK_SIZE or (off % (2 * 1024**3) == 0) or (off == img_size - CHUNK_SIZE):
                    sample_hashes[off] = hashlib.sha256(buf).hexdigest()
            off += n
            now = time.time()
            if now - last_log >= 10.0:
                dt = max(0.01, now - t0)
                mbps = sent_data / (1024**2) / dt
                pct = 100.0 * off / img_size
                print(
                    f"      ... scanned {off / (1024**3):.2f}/{img_size / (1024**3):.2f} GiB ({pct:.1f}%), "
                    f"written {sent_data / (1024**3):.2f} GiB @ {mbps:.1f} MB/s",
                    flush=True,
                )
                last_log = now

    # Send EOF sentinel (offset=0, flen=0)
    sock.sendall(struct.pack("<QI", 0, 0))
    sock.shutdown(socket.SHUT_WR)
    sock.close()

    # Wait for fsync completion on Pi 5
    print("      Waiting for Pi 5 fsync completion...", flush=True)
    for _ in range(180):
        res = pi5_exec("cat /tmp/sw.log 2>/dev/null; pidof sparse_writer >/dev/null && echo STILL_RUNNING || echo EXITED", timeout=30)
        if "EXITED" in res:
            print(res.strip(), flush=True)
            if "SPARSE_WRITE_OK" not in res:
                raise RuntimeError(f"sparse_writer failed: {res}")
            break
        time.sleep(2)
    else:
        raise RuntimeError("Timed out waiting for sparse_writer fsync")

    dt_all = max(0.01, time.time() - t0)
    print(f"      Flashed {sent_data / (1024**3):.2f} GiB real APFS data in {dt_all / 60:.1f} min "
          f"({sent_data / (1024**2) / dt_all:.1f} MB/s)", flush=True)

    # 5. Drop Linux page cache and verify GPT + sampled 1 MiB slices by SHA-256 directly from /dev/mmcblk0!
    print(f"[4/4] Dropping page cache and verifying {len(sample_hashes)} slices directly from /dev/mmcblk0...", flush=True)
    pi5_exec("sync && echo 3 > /proc/sys/vm/drop_caches", timeout=30)
    mismatches = 0
    for off, expected in sorted(sample_hashes.items()):
        mb_idx = off // CHUNK_SIZE
        got = pi5_exec(f"dd if=/dev/mmcblk0 bs=1048576 skip={mb_idx} count=1 2>/dev/null | sha256sum", timeout=30).strip().split()[0]
        ok = (got == expected)
        print(f"      offset {off:#012x}: {'MATCH' if ok else 'MISMATCH'} ({got[:16]}...)", flush=True)
        if not ok:
            mismatches += 1
    if mismatches:
        raise SystemExit(f"FLASH VERIFICATION FAILED: {mismatches} mismatched slices!")
    print("[SUCCESS] 100% of sampled APFS/GPT slices verified bit-for-bit on /dev/mmcblk0!", flush=True)


if __name__ == "__main__":
    main()
