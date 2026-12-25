#!/usr/bin/env python3
"""
fetch_macos27_rootfs.py — Clean, resumable macOS 27.2.1 (26B131) IPSW range-downloader
and RFC 9180 HPKE + Apple AEA Profile 1 streaming decryptor/decompressor.

Downloads official Apple CDN IPSW payloads via HTTP Range (without downloading the
full 25.6 GB IPSW), unwraps Apple's public WKMS FCS decryption key via RFC 9180 HPKE
(DHKEM(P-256, HKDF-SHA256) + AES-256-GCM), verifies every HMAC-SHA256 cluster & segment
tag, and decompresses LZFSE/LZVN/ZLIB/RAW clusters into bootable APFS/UDIF images.
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import struct
import time
import urllib.request
import zlib
from pathlib import Path
from typing import Dict, Tuple

import aea
from aea import hkdf_expand, hkdf_extract

# cryptography is imported where it is used, so malum_install.py can reuse the HPKE key schedule
# and the WKMS parser on a stock macOS Python (it does ECDH and AES with the system tools).

IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallFCS/"
    "c202a724-db7e-4d56-917b-110aa0226507/"
    "UniversalMac_27.2.1_26B131_Restore.ipsw"
)
DEFAULT_OUT = Path(os.environ.get("MALUM_ROOTFS_DIR", "build/macos27-rootfs"))
USER_AGENT = "curl/8.0"

TARGETS = {
    "trustcaches": [
        "Firmware/022-22150-178.dmg.aea.trustcache",
        "Firmware/141-12228-174.dmg.aea.trustcache",
        "Firmware/141-12293-176.dmg.aea.trustcache",
        "Firmware/141-12233-179.dmg.trustcache",
    ],
    "basesystem": [
        "022-22150-178.dmg.aea",
    ],
    "appos": [
        "141-12233-179.dmg",
    ],
    "systemos": [
        "141-12293-176.dmg.aea",
    ],
    "os": [
        "141-12228-174.dmg.aea",
    ],
}


# ---------------------------------------------------------------------------
# RFC 9180 HPKE (DHKEM(P-256, HKDF-SHA256), AES-256-GCM)
# ---------------------------------------------------------------------------
def wkms_fields(auth_data: bytes) -> Tuple[str, bytes, bytes]:
    """(FCS key URL, HPKE encapsulated key, wrapped key) from AEA auth_data."""
    pos = 0
    kv: Dict[str, bytes] = {}
    while pos + 4 <= len(auth_data):
        entry_len = struct.unpack_from("<I", auth_data, pos)[0]
        if entry_len < 5 or pos + entry_len > len(auth_data):
            break
        entry = auth_data[pos + 4 : pos + entry_len]
        nul = entry.find(b"\x00")
        if nul > 0:
            kv[entry[:nul].decode("utf-8", errors="replace")] = entry[nul + 1 :]
        pos += entry_len

    fcs_url = kv["com.apple.wkms.fcs-key-url"].decode("utf-8").strip("\x00")
    fcs_resp = json.loads(kv["com.apple.wkms.fcs-response"].decode("utf-8"))
    return fcs_url, base64.b64decode(fcs_resp["enc-request"]), base64.b64decode(fcs_resp["wrapped-key"])


def fetch_fcs_key(fcs_url: str) -> bytes:
    if not fcs_url.startswith("https://"):
        raise ValueError(f"refusing non-HTTPS FCS key URL {fcs_url!r}")
    req = urllib.request.Request(fcs_url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=30) as resp:
        return resp.read()


def hpke_key_nonce(shared: bytes, enc_req: bytes, pub_raw: bytes) -> Tuple[bytes, bytes]:
    """RFC 9180 base-mode key schedule for DHKEM(P-256, HKDF-SHA256), HKDF-SHA256, AES-256-GCM."""
    kem_suite = b"KEM\x00\x10"
    eae_prk = hkdf_extract(b"", b"HPKE-v1" + kem_suite + b"eae_prk" + shared)
    ss = hkdf_expand(
        eae_prk,
        struct.pack(">H", 32) + b"HPKE-v1" + kem_suite + b"shared_secret" + enc_req + pub_raw,
        32,
    )
    hpke_suite = b"HPKE\x00\x10\x00\x01\x00\x02"
    ks_ctx = (
        b"\x00"
        + hkdf_extract(b"", b"HPKE-v1" + hpke_suite + b"psk_id_hash")
        + hkdf_extract(b"", b"HPKE-v1" + hpke_suite + b"info_hash")
    )
    secret = hkdf_extract(ss, b"HPKE-v1" + hpke_suite + b"secret")
    hpke_key = hkdf_expand(secret, struct.pack(">H", 32) + b"HPKE-v1" + hpke_suite + b"key" + ks_ctx, 32)
    hpke_nonce = hkdf_expand(secret, struct.pack(">H", 12) + b"HPKE-v1" + hpke_suite + b"base_nonce" + ks_ctx, 12)
    return hpke_key, hpke_nonce


def unwrap_wkms_fcs_key(auth_data: bytes) -> bytes:
    """Parse AEA auth_data TLV and unwrap the 32-byte symmetric key via Apple's public FCS key."""
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat, load_pem_private_key

    fcs_url, enc_req, wrapped = wkms_fields(auth_data)
    priv = load_pem_private_key(fetch_fcs_key(fcs_url), password=None)
    pub_raw = priv.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)
    ephem_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), enc_req)
    shared = priv.exchange(ec.ECDH(), ephem_pub)
    hpke_key, hpke_nonce = hpke_key_nonce(shared, enc_req, pub_raw)
    return AESGCM(hpke_key).decrypt(hpke_nonce, wrapped, b"")


# ---------------------------------------------------------------------------
# AEA Profile 1 decryption (HMAC-verified, see aea.py)
# ---------------------------------------------------------------------------
def decrypt_aea_file(src_path: Path, dst_path: Path) -> None:
    if dst_path.exists() and dst_path.stat().st_size > 0:
        print(f"[AEA-CACHED] {dst_path.name} ({dst_path.stat().st_size / (1024*1024):.1f} MiB)", flush=True)
        return

    t0 = last_report = time.monotonic()
    with src_path.open("rb") as f:
        head = f.read(1 << 20)
        archive = aea.Archive(head, unwrap_wkms_fcs_key(aea.auth_data(head)), src_path.stat().st_size)
        print(f"[AEA-DECRYPT] {src_path.name} -> {dst_path.name} | raw={archive.size/(1024*1024):.1f} MiB", flush=True)
        f.seek(archive.start.archive_offset)
        tmp_dst = dst_path.with_suffix(dst_path.suffix + ".part")
        with tmp_dst.open("wb") as out_f:
            for offset, data, _ in archive.clusters(f.read):
                out_f.write(data)
                now = time.monotonic()
                if now - last_report >= 5.0:
                    print(f"  [AEA] {dst_path.name}: {100.0 * offset / archive.size:5.1f}% "
                          f"({offset/(1024*1024):.0f} MiB)", flush=True)
                    last_report = now
        tmp_dst.replace(dst_path)
        dt = max(0.001, time.monotonic() - t0)
        print(f"[AEA-DONE] {dst_path.name}: {archive.size/(1024*1024):.1f} MiB in {dt:.1f}s "
              f"({archive.size/(1024*1024)/dt:.1f} MiB/s)", flush=True)


# ---------------------------------------------------------------------------
# ZIP64 HTTP Range Indexer & Resumable Chunked Downloader
# ---------------------------------------------------------------------------
def http_range(url: str, start: int, end: int) -> bytes:
    req = urllib.request.Request(url, headers={"Range": f"bytes={start}-{end}", "User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=120) as resp:
        if resp.status != 206:
            raise OSError(f"the server ignored the byte range (HTTP {resp.status})")
        return resp.read()


def load_zip64_directory(url: str) -> Dict[str, Tuple[int, int, int, int]]:
    req = urllib.request.Request(url, method="HEAD", headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=20) as resp:
        total = int(resp.headers["Content-Length"])

    tail = http_range(url, total - 65536, total - 1)
    z64loc = tail.rfind(b"PK\x06\x07")
    z64_off = struct.unpack_from("<Q", tail, z64loc + 8)[0]
    z64 = http_range(url, z64_off, z64_off + 56)
    cd_size, cd_off = struct.unpack_from("<QQ", z64, 40)
    cd = http_range(url, cd_off, cd_off + cd_size - 1)

    entries: Dict[str, Tuple[int, int, int, int]] = {}
    pos = 0
    while pos < len(cd) and cd[pos : pos + 4] == b"PK\x01\x02":
        m, _, _, _, cs, us, fnl, exl, cml, _, _, _, lho = struct.unpack_from(
            "<HHHIIIHHHHHII", cd, pos + 10
        )
        fn = cd[pos + 46 : pos + 46 + fnl].decode("utf-8", errors="replace")
        ex = cd[pos + 46 + fnl : pos + 46 + fnl + exl]
        if cs == 0xFFFFFFFF or us == 0xFFFFFFFF or lho == 0xFFFFFFFF:
            ep = 0
            while ep + 4 <= len(ex):
                eid, esz = struct.unpack_from("<HH", ex, ep)
                ep += 4
                if eid == 1:
                    o = ep
                    if us == 0xFFFFFFFF:
                        us = struct.unpack_from("<Q", ex, o)[0]
                        o += 8
                    if cs == 0xFFFFFFFF:
                        cs = struct.unpack_from("<Q", ex, o)[0]
                        o += 8
                    if lho == 0xFFFFFFFF:
                        lho = struct.unpack_from("<Q", ex, o)[0]
                        o += 8
                    break
                ep += esz
        entries[fn] = (m, cs, us, lho)
        pos += 46 + fnl + exl + cml
    return entries


def download_member(
    url: str,
    entries: Dict[str, Tuple[int, int, int, int]],
    member: str,
    out_dir: Path,
    chunk_bytes: int = 16 * 1024 * 1024,
) -> Path:
    method, comp_sz, uncomp_sz, lh_off = entries[member]
    dst = out_dir / Path(member).name
    if dst.exists() and dst.stat().st_size == uncomp_sz:
        print(f"[CACHED] {dst.name} ({uncomp_sz/(1024*1024):.2f} MiB)", flush=True)
        return dst

    lh = http_range(url, lh_off, lh_off + 256)
    lfn_len, lex_len = struct.unpack_from("<HH", lh, 26)
    data_off = lh_off + 30 + lfn_len + lex_len

    if method == 8:
        raw = http_range(url, data_off, data_off + comp_sz - 1)
        data = zlib.decompress(raw, -15)
        dst.write_bytes(data)
        print(f"[DOWNLOADED] {dst.name} ({len(data):,} B)", flush=True)
        return dst

    part = dst.with_suffix(dst.suffix + ".part")
    done = part.stat().st_size if part.exists() else 0
    if done > comp_sz:
        done = 0
        part.unlink(missing_ok=True)

    t0 = time.monotonic()
    start_done = done
    print(
        f"[DOWNLOAD] {dst.name} ({comp_sz/(1024*1024):.1f} MiB, resuming @ {done/(1024*1024):.1f} MiB)",
        flush=True,
    )
    with part.open("ab" if done > 0 else "wb") as f:
        while done < comp_sz:
            end = min(comp_sz - 1, done + chunk_bytes - 1)
            for attempt in range(5):
                try:
                    chunk = http_range(url, data_off + done, data_off + end)
                    if not chunk:
                        raise OSError("the server sent nothing")
                    break
                except Exception as exc:
                    if attempt == 4:
                        raise
                    print(f"  [RETRY {attempt+1}] {dst.name} @ {done}: {exc}", flush=True)
                    time.sleep(2 * (attempt + 1))
            f.write(chunk)
            done += len(chunk)
            dt = max(0.001, time.monotonic() - t0)
            rate = ((done - start_done) / (1024 * 1024)) / dt
            pct = 100.0 * done / comp_sz
            if done == comp_sz or (done // chunk_bytes) % 4 == 0:
                print(
                    f"  [DL] {dst.name}: {pct:5.1f}% ({done/(1024*1024):.0f}/{comp_sz/(1024*1024):.0f} MiB, {rate:.1f} MiB/s)",
                    flush=True,
                )
    part.replace(dst)
    return dst


def main() -> None:
    ap = argparse.ArgumentParser(description="Fetch & decrypt macOS 27.2.1 (26B131) OS rootfs images")
    ap.add_argument(
        "--groups",
        nargs="+",
        default=["trustcaches", "basesystem", "appos", "systemos", "os"],
        choices=list(TARGETS.keys()),
    )
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--no-decrypt", action="store_true")
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    entries = load_zip64_directory(IPSW_URL)
    for group in args.groups:
        for member in TARGETS[group]:
            local = download_member(IPSW_URL, entries, member, args.out)
            if not args.no_decrypt and local.suffix == ".aea":
                decrypt_aea_file(local, local.with_suffix(""))


if __name__ == "__main__":
    main()
