#!/usr/bin/env python3
"""Extract macOS 27.2.1 (26B131) BuildManifest, DeviceTrees, and kernelcaches (vma2, M1, J700, M6)
via HTTP Range requests and inspect their exact platform/SPTM/ISA requirements for Raspberry Pi 5."""
import os
import plistlib, struct, urllib.request, zlib
from pathlib import Path

URL = "https://updates.cdn-apple.com/2026FallFCS/c202a724-db7e-4d56-917b-110aa0226507/UniversalMac_27.2.1_26B131_Restore.ipsw"
OUT = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131"))
OUT.mkdir(parents=True, exist_ok=True)

req = urllib.request.Request(URL, method="HEAD", headers={"User-Agent": "curl/8.0"})
with urllib.request.urlopen(req, timeout=15) as r:
    total = int(r.headers["Content-Length"])

def fetch_range(start, end):
    req = urllib.request.Request(URL, headers={"Range": f"bytes={start}-{end}", "User-Agent": "curl/8.0"})
    with urllib.request.urlopen(req, timeout=90) as r:
        return r.read()

tail = fetch_range(total - 65536, total - 1)
z64loc = tail.rfind(b"PK\x06\x07")
z64_off = struct.unpack_from("<Q", tail, z64loc + 8)[0]
z64 = fetch_range(z64_off, z64_off + 56)
cd_size, cd_off = struct.unpack_from("<QQ", z64, 40)
cd = fetch_range(cd_off, cd_off + cd_size - 1)

pos = 0
entries = {}
while pos < len(cd):
    if cd[pos:pos+4] != b"PK\x01\x02":
        break
    comp_method, _, _, _, comp_sz, uncomp_sz, fn_len, ex_len, cm_len, _, _, _, lh_off = struct.unpack_from("<HHHIIIHHHHHII", cd, pos + 10)
    fn = cd[pos+46:pos+46+fn_len].decode("utf-8", errors="replace")
    ex = cd[pos+46+fn_len:pos+46+fn_len+ex_len]
    if comp_sz == 0xffffffff or uncomp_sz == 0xffffffff or lh_off == 0xffffffff:
        ep = 0
        while ep + 4 <= len(ex):
            eid, esz = struct.unpack_from("<HH", ex, ep)
            ep += 4
            if eid == 1:
                o = ep
                if uncomp_sz == 0xffffffff: uncomp_sz = struct.unpack_from("<Q", ex, o)[0]; o += 8
                if comp_sz == 0xffffffff: comp_sz = struct.unpack_from("<Q", ex, o)[0]; o += 8
                if lh_off == 0xffffffff: lh_off = struct.unpack_from("<Q", ex, o)[0]; o += 8
                break
            ep += esz
    entries[fn] = (comp_method, comp_sz, uncomp_sz, lh_off)
    pos += 46 + fn_len + ex_len + cm_len

def extract(fn):
    dest = OUT / Path(fn).name
    if dest.exists() and dest.stat().st_size > 0:
        print(f"[CACHED] {dest.name} ({dest.stat().st_size:,} B)", flush=True)
        return dest
    m, cs, us, off = entries[fn]
    lh = fetch_range(off, off + 256)
    lfn_len, lex_len = struct.unpack_from("<HH", lh, 26)
    data_off = off + 30 + lfn_len + lex_len
    raw = fetch_range(data_off, data_off + cs - 1)
    if m == 8:
        raw = zlib.decompress(raw, -15)
    dest.write_bytes(raw)
    print(f"[EXTRACTED] {dest.name} ({len(raw):,} B)", flush=True)
    return dest

targets = [
    "BuildManifest.plist",
    "Restore.plist",
    "SystemVersion.plist",
    "Firmware/all_flash/DeviceTree.vma2macosap.im4p",
    "Firmware/all_flash/DeviceTree.j274ap.im4p",
    "Firmware/all_flash/DeviceTree.j700ap.im4p",
    "Firmware/all_flash/DeviceTree.j873gap.im4p",
    "kernelcache.release.vma2",
    "kernelcache.release.mac13g",
    "kernelcache.release.mac17p",
    "kernelcache.release.mac18g",
]
for fn in targets:
    if fn in entries:
        extract(fn)

bm = plistlib.loads((OUT / "BuildManifest.plist").read_bytes())
print("\n=== SystemVersion.plist ===")
print(plistlib.loads((OUT / "SystemVersion.plist").read_bytes()))

print("\n=== BuildIdentities (Erase Install) for vma2 / j274 / j700 / j873 / j874 ===")
for bi in bm.get("BuildIdentities", []):
    info = bi.get("Info", {})
    dev = info.get("DeviceClass", "")
    var = info.get("Variant", "")
    if any(k in dev.lower() for k in ("vma2", "j274", "j700", "j873", "j874", "j773", "j774")) and "Erase" in var:
        man = bi.get("Manifest", {})
        kc = man.get("KernelCache", {}).get("Info", {}).get("Path")
        sptm = man.get("SPTM", {}).get("Info", {}).get("Path")
        txm = man.get("TXM", {}).get("Info", {}).get("Path")
        osdmg = man.get("OS", {}).get("Info", {}).get("Path")
        bs = man.get("RestoreRamDisk", {}).get("Info", {}).get("Path")
        print(f"  {dev:16s} | {var:28s} | KC={kc} | SPTM={sptm} | TXM={txm} | OS={osdmg} | RD={bs}")
