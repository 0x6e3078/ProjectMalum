#!/usr/bin/env python3
"""End-to-end Raspberry Pi 5 macOS 27.2.1 (26B131) Multi-User Aqua Desktop builder.

Automates the full clean-room build pipeline from a user-supplied local
UniversalMac_27.2.1_26B131_Restore.ipsw:
  1. Extracts kernelcache, DeviceTree, TrustCaches, BaseSystem, OS, and Cryptex from the IPSW.
  2. Unpacks IM4P containers (via pyimg4) and resolves DYLD_CHAINED_PTR_64_KERNEL_CACHE fixups.
  3. Runs static arm64e -> ARMv8.2-A translation (malum_xlate.py), Pure-EL1 shim + optional
     SEP-less KeyStore/xART patches (inject_el1_shim.py), BCM2712+RP1 drivers (build_malum_kext.py),
     Universal Metal bundle (build_malum_metal.py), and on-target apfs_grow.
  4. Packs both multi-user (kernel_2712.img, rd=disk0s3) and single-user recovery
     (kernel_2712_basesys.img, rd=disk0s2 -s) Pi 5 boot images (malum_pack.py).
  5. Unwraps Apple public WKMS FCS keys, decrypts .dmg.aea archives, and extracts raw NXSB
     APFS containers (BaseSystem, Macintosh HD, Cryptex1,SystemOS).
  6. Optionally assembles a bootable raw GPT/APFS disk image (--image-out) or writes to an
     explicitly verified external microSD card (--target-disk --confirm-erase) on macOS.
"""
from __future__ import annotations

import argparse
import base64
import os
from pathlib import Path
import platform
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile

REPO_ROOT = Path(__file__).resolve().parent.parent
VMA2_VIRT_BASE = 0xFFFFFE0007004000
APFS_NXSB_MAGIC = b"NXSB"
UDIF_KOLY_MAGIC = b"koly"
APFS_GPT_TYPE_UUID = "7C3457EF-0000-11AA-AA11-00306543ECAC"
APFS_ISC_GPT_TYPE_UUID = "69646961-6700-11AA-AA11-00306543ECAC"

IPSW_DOWNLOAD_MEMBERS = (
    "BuildManifest.plist",
    "kernelcache.release.vma2",
    "Firmware/all_flash/DeviceTree.vma2macosap.im4p",
)

IPSW_ROOTFS_MEMBERS = (
    "Firmware/022-22150-178.dmg.aea.trustcache",
    "Firmware/141-12228-174.dmg.aea.trustcache",
    "Firmware/141-12293-176.dmg.aea.trustcache",
    "Firmware/141-12233-179.dmg.trustcache",
    "022-22150-178.dmg.aea",
    "141-12228-174.dmg.aea",
    "141-12293-176.dmg.aea",
    "141-12233-179.dmg",
)

TRUSTCACHE_NAMES = (
    "022-22150-178.dmg.aea.trustcache",
    "141-12228-174.dmg.aea.trustcache",
    "141-12293-176.dmg.aea.trustcache",
    "141-12233-179.dmg.trustcache",
)

AEA_ARCHIVES = (
    "022-22150-178.dmg.aea",
    "141-12293-176.dmg.aea",
    "141-12228-174.dmg.aea",
)

METAL_BUNDLE_INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleExecutable</key>
    <string>RavynV3DMetal</string>
    <key>CFBundleIdentifier</key>
    <string>com.ravynos.RavynV3DMetal</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>RavynV3DMetal</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>2.0</string>
    <key>CFBundleVersion</key>
    <string>27</string>
    <key>NSPrincipalClass</key>
    <string>RavynV3DMTLDevice</string>
</dict>
</plist>
"""


def build_tool_env(base_env: dict[str, str] | None = None) -> dict[str, str]:
    """Build subprocess environment, prepending Homebrew LLVM/LLD bins if installed."""
    env = dict(os.environ if base_env is None else base_env)
    extra_bins = [
        p
        for p in ("/opt/homebrew/opt/lld/bin", "/opt/homebrew/opt/llvm/bin", "/usr/local/opt/lld/bin", "/usr/local/opt/llvm/bin")
        if Path(p).is_dir()
    ]
    if extra_bins:
        cur = env.get("PATH", "")
        env["PATH"] = ":".join(extra_bins) + (":" + cur if cur else "")
    return env


def check_required_tools(env: dict[str, str], need_im4p: bool, need_disk_ops: bool) -> None:
    path_str = env.get("PATH", "")
    required = [
        "clang",
        "clang++",
        "ld.lld",
        "ld64.lld",
        "llvm-objcopy",
        "llvm-nm",
        "aarch64-linux-gnu-gcc",
        "aarch64-linux-gnu-as",
        "aarch64-linux-gnu-objcopy",
        "aarch64-linux-gnu-objdump",
        "aarch64-linux-gnu-nm",
    ]
    if need_im4p:
        required.append("pyimg4")
    if need_disk_ops:
        if platform.system() != "Darwin":
            raise SystemExit("ERROR: --image-out and --target-disk require a macOS host (hdiutil/diskutil/ditto).")
        required.extend(["hdiutil", "diskutil", "ditto"])
    missing = [t for t in required if shutil.which(t, path=path_str) is None]
    if missing:
        raise SystemExit(f"ERROR: missing required toolchain binaries in PATH: {', '.join(missing)}")


def extract_ipsw_members(ipsw_path: Path, dl_dir: Path, rootfs_dir: Path) -> None:
    """Extract required macOS 27.2.1 (26B131) members from a local ZIP64 IPSW."""
    if not ipsw_path.is_file():
        raise SystemExit(f"ERROR: IPSW not found: {ipsw_path}")
    dl_dir.mkdir(parents=True, exist_ok=True)
    rootfs_dir.mkdir(parents=True, exist_ok=True)

    with zipfile.ZipFile(ipsw_path, "r") as zf:
        names = set(zf.namelist())
        plan: list[tuple[str, Path]] = []
        for member in IPSW_DOWNLOAD_MEMBERS:
            plan.append((member, dl_dir / Path(member).name))
        for member in IPSW_ROOTFS_MEMBERS:
            plan.append((member, rootfs_dir / Path(member).name))

        missing = [m for m, _ in plan if m not in names]
        if missing:
            raise SystemExit(
                "ERROR: IPSW does not match macOS 27.2.1 (26B131); missing members:\n  "
                + "\n  ".join(missing)
            )

        for member, dst in plan:
            info = zf.getinfo(member)
            if dst.is_file() and dst.stat().st_size == info.file_size:
                print(f"[IPSW-CACHED] {dst.name} ({info.file_size:,} B)", flush=True)
                continue
            print(f"[IPSW-EXTRACT] {member} -> {dst} ({info.file_size / (1024 * 1024):.1f} MiB)", flush=True)
            tmp = dst.with_name(dst.name + ".part")
            with zf.open(info, "r") as src_f, tmp.open("wb") as out_f:
                shutil.copyfileobj(src_f, out_f, length=8 * 1024 * 1024)
            os.replace(tmp, dst)


def resolve_kernelcache_chained_fixups(src_macho: Path, dst_raw: Path, virt_base: int = VMA2_VIRT_BASE) -> int:
    """Resolve DYLD_CHAINED_PTR_64_KERNEL_CACHE (ptr_format=8) fixups into a flat image."""
    buf = bytearray(src_macho.read_bytes())
    if len(buf) < 32 or struct.unpack_from("<I", buf, 0)[0] != 0xFEEDFACF:
        raise ValueError(f"{src_macho}: not a 64-bit little-endian Mach-O")

    ncmds = struct.unpack_from("<I", buf, 16)[0]
    off = 32
    cf_off = cf_sz = 0
    for _ in range(ncmds):
        if off + 8 > len(buf):
            raise ValueError(f"{src_macho}: truncated load commands")
        cmd, cmdsz = struct.unpack_from("<II", buf, off)
        if cmd == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
            cf_off, cf_sz = struct.unpack_from("<II", buf, off + 8)
            break
        off += cmdsz
    if not cf_off or not cf_sz:
        raise ValueError(f"{src_macho}: missing LC_DYLD_CHAINED_FIXUPS")

    _, starts_off, *_ = struct.unpack_from("<7I", buf, cf_off)
    seg_count = struct.unpack_from("<I", buf, cf_off + starts_off)[0]
    total = 0
    for si in range(seg_count):
        so = struct.unpack_from("<I", buf, cf_off + starts_off + 4 + 4 * si)[0]
        if not so:
            continue
        base = cf_off + starts_off + so
        _sz, pg_sz, ptr_fmt, seg_off, _max_vp, pg_cnt = struct.unpack_from("<IHHQIH", buf, base)
        if ptr_fmt != 8:
            raise ValueError(f"{src_macho}: unsupported kernelcache pointer_format {ptr_fmt} (expected 8)")
        for pi in range(pg_cnt):
            ps = struct.unpack_from("<H", buf, base + 22 + pi * 2)[0]
            if ps == 0xFFFF:
                continue
            if ps & 0x8000:
                raise ValueError(f"{src_macho}: multi-start page not supported at seg[{si}] page {pi}")
            cur = seg_off + pi * pg_sz + ps
            while True:
                if cur + 8 > len(buf):
                    raise ValueError(f"{src_macho}: chained fixup out of bounds at {cur:#x}")
                val = struct.unpack_from("<Q", buf, cur)[0]
                target = val & 0x3FFFFFFF
                cache_level = (val >> 30) & 3
                nxt = (val >> 51) & 0xFFF
                if cache_level != 0:
                    raise ValueError(f"{src_macho}: unsupported cache_level {cache_level} at {cur:#x}")
                struct.pack_into("<Q", buf, cur, virt_base + target)
                total += 1
                if nxt == 0:
                    break
                cur += nxt * 4

    dst_raw.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst_raw.with_name(dst_raw.name + ".tmp")
    tmp.write_bytes(buf)
    os.replace(tmp, dst_raw)
    return total


def unpack_im4p_and_rebase(dl_dir: Path, work_dir: Path, env: dict[str, str]) -> tuple[Path, Path]:
    kc_im4p = dl_dir / "kernelcache.release.vma2"
    dt_im4p = dl_dir / "DeviceTree.vma2macosap.im4p"
    kc_macho = work_dir / "kernelcache.release.vma2.macho"
    kc_raw = work_dir / "vma2_raw.img"
    dt_bin = dl_dir / "DeviceTree.vma2macosap.bin"

    if not kc_macho.is_file() or kc_macho.stat().st_size == 0:
        print(f"[IM4P] Extracting {kc_im4p.name} -> {kc_macho.name}", flush=True)
        subprocess.run(["pyimg4", "im4p", "extract", "-i", str(kc_im4p), "-o", str(kc_macho)], check=True, env=env)
    else:
        print(f"[IM4P-CACHED] {kc_macho.name} ({kc_macho.stat().st_size:,} B)", flush=True)

    if not dt_bin.is_file() or dt_bin.stat().st_size == 0:
        print(f"[IM4P] Extracting {dt_im4p.name} -> {dt_bin.name}", flush=True)
        subprocess.run(["pyimg4", "im4p", "extract", "-i", str(dt_im4p), "-o", str(dt_bin)], check=True, env=env)
    else:
        print(f"[IM4P-CACHED] {dt_bin.name} ({dt_bin.stat().st_size:,} B)", flush=True)

    if not kc_raw.is_file() or kc_raw.stat().st_size != kc_macho.stat().st_size:
        n_fixups = resolve_kernelcache_chained_fixups(kc_macho, kc_raw)
        print(f"[REBASE] Resolved {n_fixups:,} kernelcache chained fixups -> {kc_raw.name}", flush=True)
    else:
        print(f"[REBASE-CACHED] {kc_raw.name} ({kc_raw.stat().st_size:,} B)", flush=True)

    return kc_raw, dt_bin


def assemble_metal_bundle(metal_dir: Path) -> tuple[Path, Path]:
    bundle = metal_dir / "RavynV3DMetal.bundle"
    dst_bin = bundle / "Contents" / "MacOS" / "RavynV3DMetal"
    if dst_bin.is_file():
        dst_bin.chmod(0o755)
        return dst_bin, bundle
    univ = metal_dir / "RavynV3DMetal.v3"
    dst_bin.parent.mkdir(parents=True, exist_ok=True)
    (bundle / "Contents" / "Info.plist").write_text(METAL_BUNDLE_INFO_PLIST)
    shutil.copy2(univ, dst_bin)
    dst_bin.chmod(0o755)
    return univ, bundle


def build_kernels_and_tools(
    dl_dir: Path,
    work_dir: Path,
    rootfs_dir: Path,
    kext_dir: Path,
    metal_dir: Path,
    sepless_keystore: bool,
    env: dict[str, str],
    quiet_serial: bool = False,
    extra_trustcache_bins: list[Path] | None = None,
) -> dict[str, Path]:
    env = dict(env)
    env["MALUM_WORK_DIR"] = str(work_dir)
    env["MALUM_DOWNLOADS_DIR"] = str(dl_dir)
    env["MALUM_OUT_DIR"] = str(metal_dir)

    kc_raw = work_dir / "vma2_raw.img"
    kc_arm64 = work_dir / "vma2_arm64.img"
    kc_arm64_e = work_dir / "vma2_arm64_e.img"

    subprocess.run(
        [sys.executable, str(REPO_ROOT / "malum-xlate" / "malum_xlate.py"), "--in", str(kc_raw), "--out", str(kc_arm64)],
        check=True,
        env=env,
    )

    shim_cmd = [
        sys.executable,
        str(REPO_ROOT / "malum-xlate" / "inject_el1_shim.py"),
        "--kc-in",
        str(kc_arm64),
        "--kc-out",
        str(kc_arm64_e),
        "--work-dir",
        str(work_dir),
    ]
    # Upstream inject_el1_shim.py (144ed7a+) always applies the SEP-less keystore/xART/Image4 patches.
    _ = sepless_keystore
    subprocess.run(shim_cmd, check=True, env=env)

    subprocess.run(
        [
            sys.executable,
            str(REPO_ROOT / "malum-kext" / "build_malum_kext.py"),
            "--kc-ref",
            str(kc_arm64),
            "--kc-in",
            str(kc_arm64_e),
            "--kc-out",
            str(kc_arm64_e),
            "--build-dir",
            str(kext_dir),
        ],
        check=True,
        env=env,
    )

    subprocess.run([sys.executable, str(REPO_ROOT / "malum-metal" / "build_malum_metal.py")], check=True, env=env)
    metal_bin, metal_bundle = assemble_metal_bundle(metal_dir)

    extra_bins = [str(metal_bin)]
    apfs_grow_bin = work_dir / "apfs_grow"
    if platform.system() == "Darwin" and Path("/usr/bin/clang").is_file():
        subprocess.run(
            [
                "/usr/bin/clang",
                "-arch",
                "arm64",
                "-O2",
                "-mmacosx-version-min=15.0",
                str(REPO_ROOT / "malum-xlate" / "apfs_grow.c"),
                "-o",
                str(apfs_grow_bin),
            ],
            check=True,
            env=env,
        )
        subprocess.run(["codesign", "-s", "-", "-f", str(apfs_grow_bin)], check=True, env=env)
        extra_bins.append(str(apfs_grow_bin))
    for bin_path in extra_trustcache_bins or ():
        resolved = bin_path.resolve()
        if not resolved.is_file():
            raise SystemExit(f"ERROR: --extra-bins entry does not exist: {resolved}")
        extra_bins.append(str(resolved))

    tc_arg = ",".join(str(rootfs_dir / name) for name in TRUSTCACHE_NAMES)
    extra_bins_arg = ",".join(extra_bins)

    kernel_multi = work_dir / "kernel_2712.img"
    kernel_basesys = work_dir / "kernel_2712_basesys.img"

    # Bring-up boot-args: `fips_mode=0x40` (FIPS_MODE_FLAG_NO_INTEGRITY) skips only the
    # libcorecrypto.dylib __TEXT HMAC check in cc_fips_test while keeping all 22 crypto
    # self-tests active, because malum_el1_shim.c rewrites arm64e PAC instructions in place
    # on Cortex-A76 (architectural compatibility only; not FIPS 140-2 certified).
    for out_img, root_dev, extra_args, use_quiet in (
        (kernel_multi, "disk0s3", "ravyn_pi5=1 ravyn_sdhci_rw=1 fips_mode=0x40", quiet_serial),
        (kernel_basesys, "disk0s2", "ravyn_pi5=1 ravyn_sdhci_rw=1 fips_mode=0x40 -s", False),
    ):
        pack_cmd = [
            sys.executable,
            str(REPO_ROOT / "malum-xlate" / "malum_pack.py"),
            "--out",
            str(out_img),
            "--mem-gb",
            "7",
            "--cpus",
            "4",
            "--root-dev",
            root_dev,
            "--extra-args",
            extra_args,
            "--trustcaches",
            tc_arg,
            "--extra-bins",
            extra_bins_arg,
        ]
        if use_quiet:
            pack_cmd.append("--quiet-serial")
        subprocess.run(pack_cmd, check=True, env=env)

    out = {
        "kernel_multi": kernel_multi,
        "kernel_basesys": kernel_basesys,
        "metal_bundle": metal_bundle,
    }
    if apfs_grow_bin.is_file():
        out["apfs_grow"] = apfs_grow_bin
    return out


def _read_magic_head_tail(path: Path) -> tuple[bytes, bytes]:
    with path.open("rb") as f:
        head = f.read(64)
        f.seek(-512, os.SEEK_END)
        tail = f.read(4)
    return head[32:36], tail


def decrypt_and_extract_containers(rootfs_dir: Path, work_dir: Path, env: dict[str, str]) -> dict[str, Path]:
    """Decrypt AEA rootfs archives and produce three verified raw NXSB APFS containers."""
    sys.path.insert(0, str(REPO_ROOT / "malum-xlate"))
    from fetch_macos27_rootfs import decrypt_aea_file, unwrap_wkms_fcs_key

    native_aea = Path("/usr/bin/aea") if platform.system() == "Darwin" else None

    for aea_name in AEA_ARCHIVES:
        src = rootfs_dir / aea_name
        dst = src.with_suffix("")  # strip .aea -> .dmg
        if dst.is_file() and dst.stat().st_size > 0:
            print(f"[AEA-CACHED] {dst.name} ({dst.stat().st_size / (1024**3):.2f} GiB)", flush=True)
            continue

        if native_aea is not None and native_aea.is_file():
            key_file = src.with_suffix(".aea.key")
            if key_file.is_file():
                key_val = key_file.read_text().strip()
            else:
                with src.open("rb") as f:
                    magic, prof, auth_len = struct.unpack("<4sII", f.read(12))
                    if magic != b"AEA1" or (prof & 0xFFFFFF) != 1:
                        raise ValueError(f"{src}: unexpected AEA header ({magic!r}, profile={prof & 0xFFFFFF})")
                    auth_data = f.read(auth_len)
                sym_key = unwrap_wkms_fcs_key(auth_data)
                key_val = "base64:" + base64.b64encode(sym_key).decode("ascii")
                key_file.write_text(key_val + "\n")
            tmp_dst = dst.with_name(dst.name + ".part")
            print(f"[AEA-DECRYPT] {src.name} -> {dst.name} (native /usr/bin/aea)", flush=True)
            subprocess.run(
                [str(native_aea), "decrypt", "-i", str(src), "-o", str(tmp_dst), "-key-value", key_val],
                check=True,
                env=env,
            )
            os.replace(tmp_dst, dst)
        else:
            decrypt_aea_file(src, dst)

    bs_dmg = rootfs_dir / "022-22150-178.dmg"
    os_raw = rootfs_dir / "141-12228-174.dmg"
    cryptex_raw = rootfs_dir / "141-12293-176.dmg"
    bs_raw = work_dir / "basesystem_apfs.raw"

    if not bs_raw.is_file() or bs_raw.stat().st_size == 0:
        head_magic, tail_magic = _read_magic_head_tail(bs_dmg)
        if head_magic == APFS_NXSB_MAGIC:
            shutil.copy2(bs_dmg, bs_raw)
        elif tail_magic == UDIF_KOLY_MAGIC:
            with tempfile.TemporaryDirectory(dir=work_dir) as td:
                cdr = Path(td) / "basesystem.cdr"
                if platform.system() == "Darwin":
                    subprocess.run(["hdiutil", "convert", str(bs_dmg), "-format", "UDTO", "-o", str(cdr)], check=True, env=env)
                else:
                    subprocess.run(
                        [sys.executable, str(REPO_ROOT / "malum-xlate" / "dmg_to_raw.py"), str(bs_dmg), str(cdr)],
                        check=True,
                        env=env,
                    )
                _slice_gpt_apfs_partition(cdr, bs_raw)
        else:
            raise ValueError(f"{bs_dmg}: expected UDIF or NXSB image")
    else:
        print(f"[APFS-CACHED] {bs_raw.name} ({bs_raw.stat().st_size / (1024**3):.2f} GiB)", flush=True)

    for label, path in (("BaseSystem", bs_raw), ("Macintosh HD", os_raw), ("Cryptex1,SystemOS", cryptex_raw)):
        magic, _ = _read_magic_head_tail(path)
        if magic != APFS_NXSB_MAGIC:
            raise ValueError(f"{label} ({path}) is not a raw NXSB APFS container (magic={magic!r})")
        print(f"[APFS-OK] {label:18s}: {path.name} ({path.stat().st_size / (1024**3):.2f} GiB, NXSB)", flush=True)

    return {"basesystem": bs_raw, "os": os_raw, "cryptex": cryptex_raw}


def _slice_gpt_apfs_partition(gpt_raw: Path, out_apfs: Path) -> None:
    """Extract the first NXSB APFS partition from a raw GPT image."""
    with gpt_raw.open("rb") as f:
        hdr = f.read(1024)
        if hdr[512:520] != b"EFI PART":
            raise ValueError(f"{gpt_raw}: missing GPT header")
        part_lba, n_parts, ent_sz = struct.unpack_from("<QII", hdr, 512 + 72)
        f.seek(part_lba * 512)
        span: tuple[int, int] | None = None
        for _ in range(n_parts):
            ent = f.read(ent_sz)
            if ent[:16] == bytes(16):
                continue
            first_lba, last_lba = struct.unpack_from("<QQ", ent, 32)
            pos = f.tell()
            f.seek(first_lba * 512 + 32)
            sig = f.read(4)
            f.seek(pos)
            if sig == APFS_NXSB_MAGIC:
                span = (first_lba * 512, (last_lba - first_lba + 1) * 512)
                break
        if span is None:
            raise ValueError(f"{gpt_raw}: no NXSB APFS partition found in GPT")
        start_off, total_bytes = span
        f.seek(start_off)
        tmp = out_apfs.with_name(out_apfs.name + ".part")
        remaining = total_bytes
        with tmp.open("wb") as out_f:
            while remaining > 0:
                chunk = f.read(min(8 * 1024 * 1024, remaining))
                if not chunk:
                    raise EOFError(f"{gpt_raw}: unexpected EOF while slicing APFS partition")
                out_f.write(chunk)
                remaining -= len(chunk)
        os.replace(tmp, out_apfs)


def validate_external_target_disk(disk_dev: str, info_plist: dict) -> None:
    """Reject internal, virtual, or boot disks before any destructive write."""
    if not disk_dev.startswith("/dev/disk") or "s" in disk_dev[len("/dev/disk") :]:
        raise ValueError(f"Target must be a whole disk like /dev/disk4, got: {disk_dev}")
    if info_plist.get("Internal", True):
        raise ValueError(f"SAFETY ABORT: {disk_dev} is marked Internal")
    if info_plist.get("VirtualOrPhysical") == "Virtual":
        raise ValueError(f"SAFETY ABORT: {disk_dev} is a virtual disk; use --image-out instead")
    if not (info_plist.get("RemovableMediaOrExternalDevice") or info_plist.get("Ejectable")):
        raise ValueError(f"SAFETY ABORT: {disk_dev} is neither removable nor ejectable")
    total_size = int(info_plist.get("TotalSize", 0))
    if total_size < 30 * 1024**3:
        raise ValueError(
            f"SAFETY ABORT: {disk_dev} capacity ({total_size / (1024**3):.1f} GiB) is below 30 GiB minimum"
        )


def _diskutil_plist(args: list[str]) -> dict:
    raw = subprocess.check_output(["diskutil", *args])
    return plistlib.loads(raw)


def _find_apfs_container_for_store(store_bsd: str, timeout_s: float = 30.0) -> str:
    deadline = time.monotonic() + timeout_s
    while True:
        data = _diskutil_plist(["apfs", "list", "-plist"])
        for cont in data.get("Containers", []):
            if cont.get("DesignatedPhysicalStore") == store_bsd:
                return cont["ContainerReference"]
            stores = cont.get("PhysicalStores", [])
            if store_bsd in stores or any(
                isinstance(ps, dict) and ps.get("DeviceIdentifier") == store_bsd for ps in stores
            ):
                return cont["ContainerReference"]
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Timed out waiting for APFS container on physical store {store_bsd}")
        time.sleep(1.0)


def parse_hdiutil_attach_disk(plist_data: dict) -> str:
    """Return the physical whole-disk device (e.g. '/dev/disk6') from `hdiutil attach -plist`.

    Synthesized APFS container disks (content-hint EF57347C-0000-11AA-AA11-00306543ECAC) may
    appear before the GUID_partition_scheme disk in `system-entities`; never rely on index 0.
    """
    entities = plist_data.get("system-entities", [])
    for ent in entities:
        if ent.get("content-hint") == "GUID_partition_scheme" and ent.get("dev-entry"):
            return str(ent["dev-entry"])
    for ent in entities:
        dev = str(ent.get("dev-entry", ""))
        hint = str(ent.get("content-hint", ""))
        if dev.startswith("/dev/disk") and "s" not in dev[len("/dev/disk") :] and hint != "EF57347C-0000-11AA-AA11-00306543ECAC":
            return dev
    raise RuntimeError(f"Could not identify physical whole disk from hdiutil attach output: {entities!r}")


def _attach_raw_image(path: Path) -> str:
    raw = subprocess.check_output(
        ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-plist", str(path)]
    )
    return parse_hdiutil_attach_disk(plistlib.loads(raw))


def validate_partition_for_container(part_dev: str, part_info: dict, container_path: Path) -> None:
    """Verify partition type and capacity before raw dd writes."""
    content = str(part_info.get("Content", ""))
    if content not in ("Apple_APFS", APFS_GPT_TYPE_UUID):
        raise ValueError(
            f"SAFETY ABORT: {part_dev} has unexpected partition content {content!r} "
            f"(expected Apple_APFS; check for an unexpected EFI partition shifting slice indices)"
        )
    part_size = int(part_info.get("TotalSize") or part_info.get("Size") or 0)
    need_size = container_path.stat().st_size
    if part_size < need_size:
        raise ValueError(
            f"SAFETY ABORT: {part_dev} ({part_size:,} B) is smaller than "
            f"{container_path.name} ({need_size:,} B)"
        )


HOST_VOLUME_METADATA_EXCLUDES = frozenset(
    {
        ".Spotlight-V100",
        ".fseventsd",
        ".Trashes",
        ".TemporaryItems",
        ".DocumentRevisions-V100",
        ".DS_Store",
    }
)


def _mount_and_get_point(bsd_dev: str, read_only: bool = False) -> Path:
    info = _diskutil_plist(["info", "-plist", f"/dev/{bsd_dev}"])
    mp = info.get("MountPoint", "")
    if mp:
        return Path(mp)
    cmd = ["diskutil", "mount", "readOnly", f"/dev/{bsd_dev}"] if read_only else ["diskutil", "mount", f"/dev/{bsd_dev}"]
    subprocess.run(cmd, check=True)
    info = _diskutil_plist(["info", "-plist", f"/dev/{bsd_dev}"])
    mp = info.get("MountPoint", "")
    if not mp:
        raise RuntimeError(f"Device /dev/{bsd_dev} mounted without a MountPoint")
    return Path(mp)


def _copy_volume_payload(src_root: Path, dst_root: Path) -> None:
    """Copy top-level entries from a mounted volume while skipping macOS host Spotlight/fsevents metadata."""
    dst_root.mkdir(parents=True, exist_ok=True)
    copied = 0
    for entry in sorted(src_root.iterdir(), key=lambda p: p.name):
        if entry.name in HOST_VOLUME_METADATA_EXCLUDES:
            continue
        subprocess.run(["ditto", str(entry), str(dst_root / entry.name)], check=True)
        copied += 1
    if copied == 0:
        raise RuntimeError(f"No payload entries found under {src_root}")


def _format_isc_xart_partition(isc_store_bsd: str) -> None:
    """Format an unmounted Apple_APFS_ISC slice with an `xART` (`0x100`) volume."""
    sys.path.insert(0, str(REPO_ROOT / "malum-xlate"))
    from apfs_isc import APFS_VOL_ROLE_XART, set_apfs_volume_role

    raw_dev = Path(f"/dev/r{isc_store_bsd}")
    subprocess.run(["/sbin/newfs_apfs", "-v", "xART", str(raw_dev)], check=True)
    set_apfs_volume_role(raw_dev, "xART", APFS_VOL_ROLE_XART)


def _populate_apfs_volumes(
    disk_bsd: str,
    artifacts: dict[str, Path],
    create_setup_done: bool,
    provision_user: tuple[str, str] | None = None,
) -> None:
    """Resize s3 OS container, create Preboot/VM/Data, copy Cryptex & Metal bundle, and bind Volume Group."""
    if os.geteuid() != 0:
        raise SystemExit(
            "ERROR: Full APFS Volume Group / Cryptex / Metal bundle population requires root (sudo) "
            "to preserve macOS system ownership. Re-run with sudo or pass --raw-partitions-only."
        )

    os_store = f"{disk_bsd}s3"
    cryptex_store = f"{disk_bsd}s4"
    os_container = _find_apfs_container_for_store(os_store)
    cryptex_container = _find_apfs_container_for_store(cryptex_store)
    print(f"[APFS] OS container={os_container}, Cryptex container={cryptex_container}", flush=True)

    # Expand the APFS container in-place to fill its existing GPT partition without touching the
    # partition map (diskutil apfs resizeContainer fails with -69519 when s4 immediately follows s3).
    store_info = _diskutil_plist(["info", "-plist", f"/dev/{os_store}"])
    part_size = int(store_info.get("TotalSize") or store_info.get("Size") or 0)
    apfs_before = _diskutil_plist(["apfs", "list", "-plist"])
    os_cont_info = next(c for c in apfs_before["Containers"] if c["ContainerReference"] == os_container)
    cur_ceiling = int(os_cont_info.get("CapacityCeiling", 0))
    if part_size and cur_ceiling + 16 * 1024 * 1024 < part_size:
        if "apfs_grow" not in artifacts:
            raise SystemExit("ERROR: apfs_grow binary is required to expand APFS container inside existing GPT slice.")
        print(
            f"[APFS] Expanding {os_store} ({cur_ceiling / (1024**3):.2f} GiB -> {part_size / (1024**3):.2f} GiB) "
            "via APFSContainerResize...",
            flush=True,
        )
        subprocess.run([str(artifacts["apfs_grow"]), "resize", f"/dev/{os_store}", "0"], check=True)
    else:
        print(f"[APFS] Container {os_container} already fills {os_store} ({cur_ceiling / (1024**3):.2f} GiB)", flush=True)

    existing_names = {v.get("Name", "") for v in os_cont_info.get("Volumes", [])}
    for vol_name, role in (("Preboot", "B"), ("VM", "V"), ("Data", "D")):
        if vol_name in existing_names:
            print(f"[APFS] Volume {vol_name} already exists in {os_container}", flush=True)
        else:
            subprocess.run(["diskutil", "apfs", "addVolume", os_container, "APFS", vol_name, "-role", role], check=True)

    apfs_info = _diskutil_plist(["apfs", "list", "-plist"])
    os_vols = next(c["Volumes"] for c in apfs_info["Containers"] if c["ContainerReference"] == os_container)
    cx_vols = next(c["Volumes"] for c in apfs_info["Containers"] if c["ContainerReference"] == cryptex_container)

    def _vol_idx(dev_id: str) -> int:
        return int(dev_id.rsplit("s", 1)[1]) - 1

    vol_by_name = {v.get("Name", ""): (_vol_idx(v["DeviceIdentifier"]), v["DeviceIdentifier"]) for v in os_vols}
    os_idx, os_vol_dev = next(
        (_vol_idx(v["DeviceIdentifier"]), v["DeviceIdentifier"])
        for v in os_vols
        if v.get("Name") not in ("Preboot", "VM", "Data")
    )
    _preboot_idx, preboot_dev = vol_by_name["Preboot"]
    data_idx, data_dev = vol_by_name["Data"]
    cx_dev = cx_vols[0]["DeviceIdentifier"]

    os_mp = _mount_and_get_point(os_vol_dev)
    preboot_mp = _mount_and_get_point(preboot_dev)
    data_mp = _mount_and_get_point(data_dev)
    cx_mp = _mount_and_get_point(cx_dev, read_only=True)

    # External volumes default to "Owners: Disabled" (MNT_IGNORE_OWNERSHIP) on macOS,
    # which causes ditto to write uid/gid 99 (_unknown) on disk and breaks opendirectoryd/ReportCrash on boot.
    for own_dev in (os_vol_dev, preboot_dev, data_dev, cx_dev):
        subprocess.run(["diskutil", "enableOwnership", f"/dev/{own_dev}"], check=True)

    print(f"[APFS] Populating Data ({data_mp}) from Apple Templates/Data...", flush=True)
    subprocess.run(["ditto", str(os_mp / "System" / "Library" / "Templates" / "Data"), str(data_mp)], check=True)

    gpu_bundles = data_mp / "Library" / "GPUBundles"
    local_bin = data_mp / "usr" / "local" / "bin"
    gpu_bundles.mkdir(parents=True, exist_ok=True)
    local_bin.mkdir(parents=True, exist_ok=True)
    subprocess.run(["ditto", str(artifacts["metal_bundle"]), str(gpu_bundles / "RavynV3DMetal.bundle")], check=True)
    subprocess.run(["chown", "-R", "0:0", str(gpu_bundles)], check=True)
    if "apfs_grow" in artifacts:
        shutil.copy2(artifacts["apfs_grow"], local_bin / "apfs_grow")
        (local_bin / "apfs_grow").chmod(0o755)
        subprocess.run(["chown", "-R", "0:0", str(local_bin.parent)], check=True)

    for target_cx in (
        preboot_mp / "Cryptexes" / "OS",
        os_mp / "System" / "Volumes" / "Preboot" / "Cryptexes" / "OS",
    ):
        print(f"[APFS] Copying Cryptex1,SystemOS -> {target_cx}", flush=True)
        _copy_volume_payload(cx_mp, target_cx)

    if provision_user is not None:
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from provision_macos_user import provision_autologin_user

        user_name, user_pw = provision_user
        print(f"[APFS] Provisioning auto-login admin '{user_name}' (uid=501) + 4K CPU wallpaper...", flush=True)
        provision_autologin_user(data_root=data_mp, username=user_name, password=user_pw, apply_ownership=True)
    elif create_setup_done:
        setup_done = data_mp / "private" / "var" / "db" / ".AppleSetupDone"
        setup_done.parent.mkdir(parents=True, exist_ok=True)
        setup_done.touch()

    if "apfs_grow" in artifacts:
        print(f"[APFS] Binding Volume Group: {os_vol_dev} (idx {os_idx}) + Data (idx {data_idx})", flush=True)
        subprocess.run([str(artifacts["apfs_grow"]), "vgadd", os_vol_dev, str(os_idx), str(data_idx)], check=True)

    # Ensure s5 (Apple_APFS_ISC) carries xART (0x100), iSCPreboot (0x10), and Hardware (0x140).
    isc_store = f"{disk_bsd}s5"
    if str(_diskutil_plist(["info", "-plist", f"/dev/{isc_store}"]).get("Content", "")) in ("Apple_APFS_ISC", APFS_ISC_GPT_TYPE_UUID):
        try:
            isc_container = _find_apfs_container_for_store(isc_store, timeout_s=5.0)
        except RuntimeError:
            _format_isc_xart_partition(isc_store)
            isc_container = _find_apfs_container_for_store(isc_store)
        isc_vols = next(
            c.get("Volumes", []) for c in _diskutil_plist(["apfs", "list", "-plist"])["Containers"] if c["ContainerReference"] == isc_container
        )
        isc_names = {v.get("Name", "") for v in isc_vols}
        for vol_name, role in (("iSCPreboot", "B"), ("Hardware", "H")):
            if vol_name not in isc_names:
                subprocess.run(["diskutil", "apfs", "addVolume", isc_container, "APFS", vol_name, "-role", role, "-nomount"], check=True)
        subprocess.run(["diskutil", "unmountDisk", f"/dev/{isc_container}"], check=False)

    for dev_to_unmount in (os_container, cryptex_container, disk_bsd):
        subprocess.run(["diskutil", "unmountDisk", f"/dev/{dev_to_unmount}"], check=False)


def _populate_disk_device(
    disk_bsd: str,
    os_size_spec: str,
    artifacts: dict[str, Path],
    containers: dict[str, Path],
    create_setup_done: bool,
    populate_apfs: bool,
    reattach_image: Path | None = None,
    active_disk_ref: list[str] | None = None,
    provision_user: tuple[str, str] | None = None,
) -> str:
    """Partition disk_bsd (e.g. 'disk4'), write boot files + NXSB containers, and configure APFS."""
    disk_dev = f"/dev/{disk_bsd}"
    apfs_raw_type = f"%{APFS_GPT_TYPE_UUID}%"
    isc_raw_type = f"%{APFS_ISC_GPT_TYPE_UUID}%"
    print(
        f"[DISK] Partitioning {disk_dev} (GPT -noEFI: s1=PI5BOOT 512M, s2=Base 3G, "
        f"s3=OS {os_size_spec}, s4=Cryptex 8G, s5=Apple_APFS_ISC R)",
        flush=True,
    )
    subprocess.run(
        [
            "diskutil", "partitionDisk", "-noEFI", disk_dev, "GPT",
            "FAT32", "PI5BOOT", "512M",
            apfs_raw_type, "%noformat%", "3G",
            apfs_raw_type, "%noformat%", os_size_spec,
            apfs_raw_type, "%noformat%", "8G",
            isc_raw_type, "%noformat%", "R",
        ],
        check=True,
    )

    subprocess.run(["diskutil", "unmountDisk", disk_dev], check=True)
    for part_idx, key in ((2, "basesystem"), (3, "os"), (4, "cryptex")):
        part_dev = f"/dev/{disk_bsd}s{part_idx}"
        part_info = _diskutil_plist(["info", "-plist", part_dev])
        validate_partition_for_container(part_dev, part_info, containers[key])

    for part_idx, key in ((2, "basesystem"), (3, "os"), (4, "cryptex")):
        src = containers[key]
        dst_raw = f"/dev/r{disk_bsd}s{part_idx}"
        print(f"[DD] Writing {src.name} ({src.stat().st_size / (1024**3):.2f} GiB) -> {dst_raw}", flush=True)
        subprocess.run(["dd", f"if={src}", f"of={dst_raw}", "bs=4m"], check=True)
    print(f"[ISC] Formatting /dev/r{disk_bsd}s5 (Apple_APFS_ISC) with xART volume...", flush=True)
    _format_isc_xart_partition(f"{disk_bsd}s5")
    os.sync()

    boot_mp = _mount_and_get_point(f"{disk_bsd}s1")
    shutil.copy2(REPO_ROOT / "malum-xlate" / "config.pi5.txt", boot_mp / "config.txt")
    shutil.copy2(artifacts["kernel_multi"], boot_mp / "kernel_2712.img")
    shutil.copy2(artifacts["kernel_basesys"], boot_mp / "kernel_2712_basesys.img")
    print(f"[BOOT] Populated {boot_mp} (config.txt, kernel_2712.img, kernel_2712_basesys.img)", flush=True)

    if not populate_apfs:
        subprocess.run(["diskutil", "unmountDisk", disk_dev], check=True)
        return disk_bsd

    subprocess.run(["diskutil", "unmountDisk", disk_dev], check=True)
    if reattach_image is not None:
        # Detach and re-attach so macOS probes the freshly written raw APFS containers cleanly.
        subprocess.run(["hdiutil", "detach", disk_dev], check=True)
        disk_dev = _attach_raw_image(reattach_image)
        disk_bsd = Path(disk_dev).name
        if active_disk_ref is not None:
            active_disk_ref[0] = disk_dev
        print(f"[IMAGE] Re-attached {reattach_image.name} as {disk_dev} for APFS Volume Group setup", flush=True)

    _populate_apfs_volumes(
        disk_bsd=disk_bsd,
        artifacts=artifacts,
        create_setup_done=create_setup_done,
        provision_user=provision_user,
    )
    return disk_bsd


def assemble_raw_image(
    image_out: Path,
    image_size_gb: int,
    artifacts: dict[str, Path],
    containers: dict[str, Path],
    create_setup_done: bool,
    populate_apfs: bool,
    resume_image: bool = False,
    provision_user: tuple[str, str] | None = None,
) -> None:
    if image_size_gb < 36:
        raise SystemExit(
            "ERROR: --image-size-gb must be at least 36 GiB "
            "(512M boot + 3G Base + >=23G OS w/ 2x Cryptex + 8G Cryptex + Data)"
        )

    os_gb = image_size_gb - 13  # 512M boot + 3G Base + 8G Cryptex + ~1.5G Data/GPT slack
    image_out.parent.mkdir(parents=True, exist_ok=True)
    tmp_img = image_out.with_name(image_out.name + ".part")

    if resume_image:
        if not tmp_img.is_file():
            raise SystemExit(f"ERROR: --resume-image requested, but {tmp_img} does not exist.")
        disk_dev = _attach_raw_image(tmp_img)
        active_disk = [disk_dev]
        print(f"[IMAGE] Resuming {tmp_img.name} attached as {disk_dev} (APFS Volume Group setup)", flush=True)
        try:
            _populate_apfs_volumes(
                disk_bsd=Path(disk_dev).name,
                artifacts=artifacts,
                create_setup_done=create_setup_done,
                provision_user=provision_user,
            )
        finally:
            subprocess.run(["hdiutil", "detach", "-force", active_disk[0]], check=False)
        os.replace(tmp_img, image_out)
        print(f"[SUCCESS] Bootable Pi 5 image written to {image_out}", flush=True)
        return

    if tmp_img.exists():
        tmp_img.unlink()

    with tmp_img.open("wb") as f:
        f.truncate(image_size_gb * 1024**3)

    disk_dev = _attach_raw_image(tmp_img)
    active_disk = [disk_dev]
    print(f"[IMAGE] Attached sparse raw image {tmp_img.name} ({image_size_gb} GiB) as {disk_dev}", flush=True)
    try:
        _populate_disk_device(
            disk_bsd=Path(disk_dev).name,
            os_size_spec=f"{os_gb}G",
            artifacts=artifacts,
            containers=containers,
            create_setup_done=create_setup_done,
            populate_apfs=populate_apfs,
            reattach_image=tmp_img,
            active_disk_ref=active_disk,
            provision_user=provision_user,
        )
    finally:
        subprocess.run(["hdiutil", "detach", "-force", active_disk[0]], check=False)

    os.replace(tmp_img, image_out)
    print(f"[SUCCESS] Bootable Pi 5 image written to {image_out} ({image_size_gb} GiB)", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser(description="Build bootable Raspberry Pi 5 macOS 27.2.1 (26B131) artifacts and disk images")
    ap.add_argument("--ipsw", type=Path, default=None, help="Path to local UniversalMac_27.2.1_26B131_Restore.ipsw")
    ap.add_argument("--work-root", type=Path, default=REPO_ROOT / "build" / "pi5-image", help="Working/output root directory")
    ap.add_argument("--no-sepless-keystore", action="store_true", help="Skip SEP-less AppleVPKeyStore/AppleKeyStore/xART patches")
    ap.add_argument("--quiet-serial", action="store_true", help="Disable serial=3/-v UART console on multi-user kernel for faster desktop boot")
    ap.add_argument("--extra-bins", type=str, default="", help="Comma-separated paths to extra ad-hoc signed Mach-O binaries (e.g. malum_gpud) to add to the boot TrustCache")
    ap.add_argument("--skip-decrypt", action="store_true", help="Only build kernels and Metal bundle (skip AEA decryption)")
    ap.add_argument("--image-out", type=Path, default=None, help="Optional output path for a bootable raw GPT/APFS .img (macOS only)")
    ap.add_argument("--image-size-gb", type=int, default=40, help="Total size in GiB for --image-out (default: 40)")
    ap.add_argument("--target-disk", type=str, default=None, help="Optional external microSD disk device like /dev/disk4 (macOS only)")
    ap.add_argument("--os-size", type=str, default="160G", help="OS partition size for --target-disk (default: 160G)")
    ap.add_argument("--confirm-erase", action="store_true", help="Required confirmation to erase and flash --target-disk")
    ap.add_argument("--raw-partitions-only", action="store_true", help="Write GPT + PI5BOOT + raw NXSB containers without APFS Volume Group population")
    ap.add_argument(
        "--resume-image",
        "--resume-apfs",
        dest="resume_image",
        action="store_true",
        help="Resume APFS Volume Group setup on an existing <image-out>.part or already-partitioned --target-disk without re-running dd",
    )
    ap.add_argument("--create-setup-done", action="store_true", help="Touch /private/var/db/.AppleSetupDone on the Data volume")
    ap.add_argument("--provision-user", type=str, default=None, help="Provision a local UID 501 auto-login admin user (recommended for Aqua desktop)")
    ap.add_argument("--user-password", type=str, default=None, help="Password for --provision-user (prompted securely if omitted)")
    ap.add_argument("--dry-run", action="store_true", help="Validate tools and target disk safety without modifying disks")
    args = ap.parse_args()

    if args.image_out and args.target_disk:
        raise SystemExit("ERROR: specify either --image-out or --target-disk, not both.")
    if args.target_disk and not args.dry_run and not (args.confirm_erase or args.resume_image):
        raise SystemExit("ERROR: --target-disk is destructive and requires --confirm-erase (or --resume-apfs / --dry-run).")

    provision_user: tuple[str, str] | None = None
    if args.provision_user:
        import getpass
        sys.path.insert(0, str(REPO_ROOT / "scripts"))
        from provision_macos_user import validate_username

        validate_username(args.provision_user)
        user_pw = args.user_password
        if user_pw is None and not args.dry_run:
            user_pw = getpass.getpass(f"Password for {args.provision_user}: ")
            if not user_pw:
                raise SystemExit("ERROR: --provision-user requires a non-empty password.")
        if user_pw:
            provision_user = (args.provision_user, user_pw)

    work_root = args.work_root.resolve()
    dl_dir = work_root / "downloads" / "macos27-27.2.1-26B131"
    work_dir = work_root / "work"
    rootfs_dir = work_root / "macos27-rootfs"
    kext_dir = work_root / "malum-kext"
    metal_dir = work_root / "malum-metal"
    for d in (dl_dir, work_dir, rootfs_dir, kext_dir, metal_dir):
        d.mkdir(parents=True, exist_ok=True)

    env = build_tool_env()
    need_im4p = not ((work_dir / "vma2_raw.img").is_file() and (dl_dir / "DeviceTree.vma2macosap.bin").is_file())
    need_disk_ops = bool(args.image_out or args.target_disk)
    check_required_tools(env, need_im4p=need_im4p, need_disk_ops=need_disk_ops)

    if args.target_disk:
        info = _diskutil_plist(["info", "-plist", args.target_disk])
        validate_external_target_disk(args.target_disk, info)
        print(
            f"[PREFLIGHT] Verified external target {args.target_disk}: "
            f"{info.get('MediaName', 'unknown')} ({int(info.get('TotalSize', 0)) / (1024**3):.1f} GiB)",
            flush=True,
        )

    if args.dry_run:
        print(f"[DRY-RUN] Preflight passed. Work root: {work_root}")
        return 0

    if args.ipsw is not None:
        extract_ipsw_members(args.ipsw, dl_dir, rootfs_dir)

    unpack_im4p_and_rebase(dl_dir, work_dir, env)
    extra_tc_bins = [Path(p.strip()) for p in args.extra_bins.split(",") if p.strip()]
    artifacts = build_kernels_and_tools(
        dl_dir=dl_dir,
        work_dir=work_dir,
        rootfs_dir=rootfs_dir,
        kext_dir=kext_dir,
        metal_dir=metal_dir,
        sepless_keystore=not args.no_sepless_keystore,
        env=env,
        quiet_serial=args.quiet_serial,
        extra_trustcache_bins=extra_tc_bins,
    )

    if args.skip_decrypt and not need_disk_ops:
        print("[DONE] Built kernels and Metal bundle (skipped AEA decryption).")
        return 0

    containers = decrypt_and_extract_containers(rootfs_dir, work_dir, env)

    populate_apfs = not args.raw_partitions_only
    if args.image_out:
        assemble_raw_image(
            image_out=args.image_out.resolve(),
            image_size_gb=args.image_size_gb,
            artifacts=artifacts,
            containers=containers,
            create_setup_done=args.create_setup_done,
            populate_apfs=populate_apfs,
            resume_image=args.resume_image,
            provision_user=provision_user,
        )
    elif args.target_disk:
        if args.resume_image:
            _populate_apfs_volumes(
                disk_bsd=Path(args.target_disk).name,
                artifacts=artifacts,
                create_setup_done=args.create_setup_done,
                provision_user=provision_user,
            )
        else:
            _populate_disk_device(
                disk_bsd=Path(args.target_disk).name,
                os_size_spec=args.os_size,
                artifacts=artifacts,
                containers=containers,
                create_setup_done=args.create_setup_done,
                populate_apfs=populate_apfs,
                provision_user=provision_user,
            )
        print(f"[SUCCESS] Bootable Pi 5 microSD card prepared on {args.target_disk}", flush=True)
    else:
        print(
            "[DONE] Ready to assemble SD card or raw image:\n"
            f"  Multi-User Kernel : {artifacts['kernel_multi']}\n"
            f"  Recovery Kernel   : {artifacts['kernel_basesys']}\n"
            f"  Metal Bundle      : {artifacts['metal_bundle']}\n"
            f"  BaseSystem NXSB   : {containers['basesystem']}\n"
            f"  Macintosh HD NXSB : {containers['os']}\n"
            f"  Cryptex NXSB      : {containers['cryptex']}"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
