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
import ctypes
import hashlib
import hmac
import json
import os
import struct
import time
import urllib.request
import zlib
from pathlib import Path
from typing import Dict, Tuple

# cryptography is imported where it is used, so malum_install.py can reuse the HPKE key schedule
# and the WKMS parser on a stock macOS Python (it does ECDH and AES with the system tools).

IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallFCS/"
    "c202a724-db7e-4d56-917b-110aa0226507/"
    "UniversalMac_27.2.1_26B131_Restore.ipsw"
)
DEFAULT_OUT = Path(os.environ.get("MALUM_ROOTFS_DIR", "build/macos27-rootfs"))
LZFSE_SO = Path(os.environ.get("MALUM_LZFSE_SO", "build/lzfse/liblzfse.so"))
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
# HKDF-SHA256 & RFC 9180 HPKE (DHKEM(P-256, HKDF-SHA256), AES-256-GCM)
# ---------------------------------------------------------------------------
def hkdf_extract(salt: bytes, ikm: bytes) -> bytes:
    return hmac.new(salt if salt else bytes(32), ikm, hashlib.sha256).digest()


def hkdf_expand(prk: bytes, info: bytes, length: int) -> bytes:
    out = bytearray()
    prev = b""
    counter = 1
    while len(out) < length:
        prev = hmac.new(prk, prev + info + bytes([counter]), hashlib.sha256).digest()
        out.extend(prev)
        counter += 1
    return bytes(out[:length])


def hkdf_sha256(ikm: bytes, salt: bytes, info: bytes, length: int) -> bytes:
    return hkdf_expand(hkdf_extract(salt, ikm), info, length)


def aea_hmac(key: bytes, data: bytes, salt: bytes = b"") -> bytes:
    mac = hmac.new(key, digestmod=hashlib.sha256)
    if salt:
        mac.update(salt)
    mac.update(data)
    mac.update(struct.pack("<Q", len(salt)))
    return mac.digest()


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
# Native liblzfse.so bindings
# ---------------------------------------------------------------------------
class LzfseDecoder:
    def __init__(self, so_path: Path = LZFSE_SO) -> None:
        self._lib = ctypes.CDLL(str(so_path))
        self._lib.lzfse_decode_scratch_size.restype = ctypes.c_size_t
        self._lib.lzfse_decode_buffer.argtypes = [
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_void_p,
        ]
        self._lib.lzfse_decode_buffer.restype = ctypes.c_size_t
        self._scratch = ctypes.create_string_buffer(self._lib.lzfse_decode_scratch_size())

    def decode(self, src: bytes, expected_len: int) -> bytes:
        dst = ctypes.create_string_buffer(expected_len + 1)
        out_n = self._lib.lzfse_decode_buffer(
            dst, expected_len + 1, src, len(src), self._scratch
        )
        if out_n != expected_len:
            raise RuntimeError(f"LZFSE decode size mismatch: got {out_n}, expected {expected_len}")
        return dst.raw[:expected_len]


# ---------------------------------------------------------------------------
# AEA Profile 1 Streaming Decryptor (HMAC-verified)
# ---------------------------------------------------------------------------
def decrypt_aea_file(src_path: Path, dst_path: Path) -> None:
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

    if dst_path.exists() and dst_path.stat().st_size > 0:
        print(f"[AEA-CACHED] {dst_path.name} ({dst_path.stat().st_size / (1024*1024):.1f} MiB)", flush=True)
        return

    archive_size = src_path.stat().st_size
    lzfse = LzfseDecoder()
    t0 = time.monotonic()

    with src_path.open("rb") as f:
        hdr = f.read(12)
        magic, prof_scrypt, auth_len = struct.unpack("<4sII", hdr)
        if magic != b"AEA1":
            raise ValueError(f"{src_path}: bad AEA magic {magic!r}")
        profile = prof_scrypt & 0xFFFFFF
        if profile != 1:
            raise ValueError(f"{src_path}: unsupported AEA profile {profile} (expected 1)")

        auth_data = f.read(auth_len)
        sym_key = unwrap_wkms_fcs_key(auth_data)
        main_salt = f.read(32)

        main_key = hkdf_sha256(sym_key, main_salt, b"AEA_AMK" + struct.pack("<I", prof_scrypt), 32)
        rhk = hkdf_sha256(main_key, b"", b"AEA_RHEK", 80)
        rh_mac_key, rh_aes_key, rh_iv = rhk[:32], rhk[32:64], rhk[64:80]

        root_hmac = f.read(32)
        root_enc = f.read(48)
        cluster_mac = f.read(32)

        # Verify root header HMAC
        mac_ctx = hmac.new(rh_mac_key, digestmod=hashlib.sha256)
        mac_ctx.update(cluster_mac)
        mac_ctx.update(auth_data)
        mac_ctx.update(root_enc)
        mac_ctx.update(struct.pack("<Q", 32 + auth_len))
        if not hmac.compare_digest(mac_ctx.digest(), root_hmac):
            raise RuntimeError(f"{src_path}: AEA root header HMAC verification failed")

        rh_plain = Cipher(algorithms.AES(rh_aes_key), modes.CTR(rh_iv)).decryptor().update(root_enc)
        file_size, enc_size, seg_size, segs_per_cluster, comp_id, csum_id = struct.unpack_from(
            "<QQIIBB", rh_plain, 0
        )
        if enc_size != archive_size:
            raise RuntimeError(f"{src_path}: encrypted size mismatch ({enc_size} != {archive_size})")

        csum_bytes = {0: 0, 1: 8, 2: 32}[csum_id]
        entry_size = 8 + csum_bytes
        headers_size = entry_size * segs_per_cluster
        comp_char = chr(comp_id)
        print(
            f"[AEA-DECRYPT] {src_path.name} -> {dst_path.name} | "
            f"raw={file_size/(1024*1024):.1f} MiB seg={seg_size//1024}K spc={segs_per_cluster} comp='{comp_char}'",
            flush=True,
        )

        tmp_dst = dst_path.with_suffix(dst_path.suffix + ".part")
        written = 0
        cluster_idx = 0
        last_report = time.monotonic()

        with tmp_dst.open("wb") as out_f:
            while written < file_size:
                ck = hkdf_sha256(main_key, b"", b"AEA_CK" + struct.pack("<I", cluster_idx), 32)
                chek = hkdf_sha256(ck, b"", b"AEA_CHEK", 80)
                ch_mac_key, ch_aes_key, ch_iv = chek[:32], chek[32:64], chek[64:80]

                raw_hdrs = f.read(headers_size)
                macs = f.read(32 + 32 * segs_per_cluster)
                if not hmac.compare_digest(aea_hmac(ch_mac_key, raw_hdrs, macs), cluster_mac):
                    raise RuntimeError(f"Cluster {cluster_idx} HMAC mismatch")
                cluster_mac = macs[:32]
                hdrs = Cipher(algorithms.AES(ch_aes_key), modes.CTR(ch_iv)).decryptor().update(raw_hdrs)
                ck_prk = hkdf_extract(b"", ck)

                for seg_idx in range(segs_per_cluster):
                    if written >= file_size:
                        break
                    e_off = seg_idx * entry_size
                    decomp_sz, comp_sz = struct.unpack_from("<II", hdrs, e_off)
                    if decomp_sz == 0:
                        continue
                    seg_mac = macs[32 + 32 * seg_idx : 32 + 32 * (seg_idx + 1)]
                    sk = hkdf_expand(ck_prk, b"AEA_SK" + struct.pack("<I", seg_idx), 80)
                    s_mac_key, s_aes_key, s_iv = sk[:32], sk[32:64], sk[64:80]

                    seg_enc = f.read(comp_sz)
                    if not hmac.compare_digest(aea_hmac(s_mac_key, seg_enc), seg_mac):
                        raise RuntimeError(f"Cluster {cluster_idx} seg {seg_idx} HMAC mismatch")

                    seg_dec = Cipher(algorithms.AES(s_aes_key), modes.CTR(s_iv)).decryptor().update(seg_enc)
                    if comp_sz == decomp_sz or comp_char == "-":
                        plain = seg_dec
                    elif comp_char == "e":
                        plain = lzfse.decode(seg_dec, decomp_sz)
                    elif comp_char == "z":
                        plain = zlib.decompress(seg_dec)
                    else:
                        raise RuntimeError(f"Unsupported AEA compression '{comp_char}'")

                    if csum_id == 2:
                        expected_sha = hdrs[e_off + 8 : e_off + 40]
                        if hashlib.sha256(plain).digest() != expected_sha:
                            raise RuntimeError(f"Cluster {cluster_idx} seg {seg_idx} SHA-256 mismatch")

                    out_f.write(plain)
                    written += len(plain)

                cluster_idx += 1
                now = time.monotonic()
                if now - last_report >= 5.0:
                    pct = 100.0 * written / file_size
                    rate = (written / (1024 * 1024)) / max(0.001, now - t0)
                    print(f"  [AEA] {dst_path.name}: {pct:5.1f}% ({written/(1024*1024):.0f} MiB, {rate:.1f} MiB/s)", flush=True)
                    last_report = now

        tmp_dst.rename(dst_path)
        dt = time.monotonic() - t0
        print(
            f"[AEA-DONE] {dst_path.name}: {written/(1024*1024):.1f} MiB in {dt:.1f}s "
            f"({(written/(1024*1024))/max(0.001, dt):.1f} MiB/s)",
            flush=True,
        )


# ---------------------------------------------------------------------------
# ZIP64 HTTP Range Indexer & Resumable Chunked Downloader
# ---------------------------------------------------------------------------
def http_range(url: str, start: int, end: int) -> bytes:
    req = urllib.request.Request(url, headers={"Range": f"bytes={start}-{end}", "User-Agent": USER_AGENT})
    with urllib.request.urlopen(req, timeout=120) as resp:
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
    part.rename(dst)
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
