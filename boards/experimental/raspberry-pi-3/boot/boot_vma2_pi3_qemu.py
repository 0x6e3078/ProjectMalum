#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build malum_el2_pi3.bin, patch DeviceTree.vma2macosap + boot_args for BCM2837 (QEMU raspi3b),
and boot macOS 27.2.1 (26B131) kernelcache.release.vma2 under QEMU raspi3b."""
from __future__ import annotations

import argparse
import hashlib
import os
import selectors
import time
import tempfile
import struct
import subprocess
import sys
from pathlib import Path

SRC = Path(__file__).resolve().parent
REPO_ROOT = SRC.parents[3]
XLATE_DIR = REPO_ROOT / "core/kernel"
DRIVER = REPO_ROOT / "drivers/experimental/bcm2837"
sys.path.insert(0, str(XLATE_DIR))

from appledt import DeviceTree  # noqa: E402
import clang_tools  # noqa: E402
from nvram import NVRAMBootSpec, empty_bank  # noqa: E402

WORK = Path(os.environ.get("MALUM_WORK_DIR", REPO_ROOT / "build/pi3"))
DOWNLOADS = Path(os.environ.get("MALUM_DOWNLOADS_DIR", REPO_ROOT / "build/downloads/macos27-27.2.1-26B131"))
DT_IN = DOWNLOADS / "DeviceTree.vma2macosap.bin"
KC_DEFAULT = WORK / "vma2_arm64_pi3_e.img"
TC_DEFAULT = Path(os.environ.get("MALUM_ROOTFS_DIR", REPO_ROOT / "build/macos27-rootfs")) / "141-12288-179.dmg.trustcache"
RD_DEFAULT = WORK / "ramdisk_gpt.raw"

# Must match pi3_layout.h
PHYS_BASE = 0x02F04000
VIRT_BASE = 0xFFFFFE0006F04000
TC_PA = 0x02F04000
KC_PA = 0x03004000
DT_PA = 0x07E00000
BA_PA = 0x07E80000
RD_PA = 0x08000000

MEM_TOP = 0x3E000000
FB_SIZE = 0x00400000
PANIC_SIZE = 0x00100000
FB_PA = MEM_TOP - FB_SIZE
PANIC_PA = FB_PA - PANIC_SIZE
MANAGED_MEM = PANIC_PA - PHYS_BASE
DRAM_SIZE = MANAGED_MEM + PANIC_SIZE

ARM_IO_BASE = 0x3F000000
UART0_OFF = 0x00201000
SYS_TIMER_OFF = 0x00003000
VGICD_OFF = 0x00F00000
VGICC_OFF = 0x00F01000


def unwrap_tc(raw_tc: bytes) -> bytes:
    if len(raw_tc) >= 4 and struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2):
        return raw_tc
    if raw_tc[:1] == b"\x30":
        from extract_ipsw import unwrap_im4p
        return unwrap_im4p(raw_tc)
    return raw_tc


def build_el2(work: Path, out_name: str = "vma2_el2_pi3.bin", extra_flags: tuple[str, ...] = ()) -> bytes:
    el2_work = work / ("el2_pi3_sd" if extra_flags else "el2_pi3")
    el2_work.mkdir(parents=True, exist_ok=True)
    sources = [SRC / "malum_el2_pi3.S", SRC / "malum_el2_pi3.c", SRC / "shadow_mmu.c", DRIVER / "vgic_bcm2837.c",
               DRIVER / "bcm2837_hw.c"]
    revision = subprocess.check_output(["git", "rev-parse", "--short=12", "HEAD"], cwd=REPO_ROOT, text=True).strip()
    if subprocess.check_output(["git", "status", "--porcelain"], cwd=REPO_ROOT):
        revision += "-dirty"
    flags = [
        f'-DPI3_COMMIT="{revision}"',
        "-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror",
        "-mcpu=cortex-a53", "-mgeneral-regs-only", "-mstrict-align",
        f"-I{SRC}", f"-I{DRIVER}", *extra_flags,
    ]
    script = (SRC / "malum_el2_pi3.ld").read_text()
    if clang_tools.enabled():
        blob = clang_tools.build(el2_work, sources, flags, script).binary()
    else:
        elf = el2_work / "malum_el2_pi3.elf"
        binf = el2_work / "malum_el2_pi3.bin"
        subprocess.run([
            "aarch64-linux-gnu-gcc", *flags, "-Wl,-T," + str(SRC / "malum_el2_pi3.ld"),
            *map(str, sources), "-o", str(elf),
        ], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binf)], check=True)
        blob = binf.read_bytes()
    out = work / out_name
    out.write_bytes(blob)
    return blob


def patch_devicetree(tc_len: int, rd_sz: int, freq_hz: int) -> bytes:
    dt = DeviceTree(DT_IN.read_bytes())
    dt.resolve_placeholders()

    dt.set_u32("/device-tree", "clock-frequency", freq_hz)
    dt.set("/device-tree", "platform-name", b"vma2macos\x00")
    dt.put_u64("/device-tree/chosen", "dram-base", PHYS_BASE)
    dt.put_u64("/device-tree/chosen", "dram-size", DRAM_SIZE)
    dt.put("/device-tree/chosen", "dram-type", b"LPDDR2\x00")
    dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
    dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
    dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
    dt.nodes.get("/device-tree/defaults", {}).pop("has-xart", None)
    dt.nodes.get("/device-tree/defaults", {}).pop("force-sep-nonce", None)
    dt.nodes.get("/device-tree/filesystems-props", {}).pop("isc_size", None)

    nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
    bank = empty_bank(nv_spec)
    dt.put("/device-tree/chosen", "nvram-proxy-data", bank)
    dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
    dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
    dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
    dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))

    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, MANAGED_MEM))
    dt.set("/device-tree/pram", "reg", struct.pack("<QQ", PANIC_PA, PANIC_SIZE))
    dt.set("/device-tree/chosen", "embedded-panic-log-size", struct.pack("<I", PANIC_SIZE))
    dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, tc_len))
    dt.put("/device-tree/chosen/memory-map", "Framebuffer", struct.pack("<QQ", FB_PA, FB_SIZE))

    if rd_sz:
        dt.put("/device-tree/chosen", "boot-ramdmg-size", struct.pack("<Q", rd_sz))
        dt.put("/device-tree/chosen", "boot-ramdmg-extents", struct.pack("<QQ", RD_PA, rd_sz))
        dt.put("/device-tree/chosen", "apfs-preboot-uuid", b"D10C5F4D-49C2-499F-96A2-16C7463AC473\x00")

    dt.set("/device-tree/product", "product-name", b"Raspberry Pi 3\x00")
    dt.set("/device-tree/product", "product-description", b"Raspberry Pi 3 running Project Malum\x00")
    dt.put("/device-tree/product", "product-soc-name", b"Broadcom BCM2837\x00")

    if "/device-tree/product/util" in dt.nodes:
        dt.children["/device-tree/product"].remove("/device-tree/product/util")
        del dt.nodes["/device-tree/product/util"]

    for i in range(4, 32):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        if p_cpu in dt.nodes:
            del dt.nodes[p_cpu]
            if p_cpu in dt.children.get("/device-tree/cpus", []):
                dt.children["/device-tree/cpus"].remove(p_cpu)
    for i in range(4):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        dt.set(p_cpu, "timebase-frequency", struct.pack("<Q", freq_hz))
        dt.set(p_cpu, "clock-frequency", struct.pack("<Q", 1200000000))
        dt.set(p_cpu, "fixed-frequency", struct.pack("<Q", freq_hz))
        dt.set(p_cpu, "state", b"running\x00" if i == 0 else b"waiting\x00")

    dt.set("/device-tree/arm-io", "ranges", struct.pack("<QQQ", 0, ARM_IO_BASE, 0x02000000))
    dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", UART0_OFF, 0x1000))
    dt.set("/device-tree/arm-io/gic", "compatible", b"ARM,gicv2\x00")
    dt.set("/device-tree/arm-io/gic", "reg", struct.pack("<QQQQ", VGICD_OFF, 0x1000, VGICC_OFF, 0x2000))
    dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", SYS_TIMER_OFF, 0x1000))

    for drop in ("pcie", "aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx",
                 "pl061-buttons", "pvpanic", "iosurface-mapper"):
        dp = f"/device-tree/arm-io/{drop}"
        if dp in dt.children.get("/device-tree/arm-io", []):
            dt.children["/device-tree/arm-io"].remove(dp)
            del dt.nodes[dp]
    if "/device-tree/port-virtual-1" in dt.children.get("/device-tree", []):
        dt.children["/device-tree"].remove("/device-tree/port-virtual-1")
        del dt.nodes["/device-tree/port-virtual-1"]

    return dt.serialize()


def build_boot_args(dt_len: int, top_kd: int, extra_args: str, serial: bool = True) -> bytes:
    ba = bytearray(0x1000)
    struct.pack_into("<HH", ba, 0, 2, 2)
    struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, PHYS_BASE, MANAGED_MEM, top_kd)
    # 800x480x32 matching Perch LCDWiki MPI5008 HDMI panel
    # The second field is the display mode: 0 makes XNU draw its boot text.
    struct.pack_into("<6Q", ba, 40, FB_PA, 0, 800 * 4, 800, 480, 32)
    dt_va = VIRT_BASE + (DT_PA - PHYS_BASE)
    struct.pack_into("<Q", ba, 0x60, dt_va)
    struct.pack_into("<I", ba, 0x68, dt_len)
    cmdline = f"debug=0x14e serial={3 if serial else 0} -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw cpus=1 {extra_args}".strip().encode()
    if len(cmdline) > 1023:
        raise SystemExit("cmdline too long")
    ba[0x6C : 0x6C + len(cmdline)] = cmdline
    struct.pack_into("<Q", ba, 0x470, 0)
    struct.pack_into("<Q", ba, 0x478, DRAM_SIZE)
    return bytes(ba)


def build_trustcache(work: Path) -> Path:
    raw_tc = unwrap_tc(TC_DEFAULT.read_bytes())
    path = work / "pi3_trustcache.ext"
    path.write_bytes(struct.pack("<II", 1, 8) + raw_tc if struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2) else raw_tc)
    return path


def build_tables(tc_len: int, rd_sz: int, freq_hz: int, serial: bool = True) -> tuple[bytes, bytes]:
    """The DeviceTree and boot_args blobs."""
    top_kd = (((RD_PA + rd_sz) if rd_sz else (BA_PA + 0x10000)) + 0x3FFFFF) & ~0x3FFFFF
    dt_blob = patch_devicetree(tc_len, rd_sz, freq_hz)
    return dt_blob, build_boot_args(len(dt_blob), top_kd, "rd=disk0s1 -s" if rd_sz else "", serial)


PROMPT = b"localhost:/ root#"
CHECK = b"echo START$((6*7)); /usr/bin/uname -a; /bin/ls /; /usr/sbin/sysctl hw.ncpu hw.activecpu; echo FINISH$((6*7))\n"


def check_shell(data: bytes) -> bool:
    _, start, body = data.partition(b"START42\n")
    output, end, rest = body.partition(b"FINISH42\n")
    if not start or not end or PROMPT not in rest:
        return False
    if (b"Darwin Kernel Version 27.2.0" not in output or b"arm64" not in output
            or not {b"System", b"bin", b"usr"}.issubset(output.split())
            or not {b"hw.ncpu: 1", b"hw.activecpu: 1"}.issubset(output.splitlines())):
        raise RuntimeError("unexpected uname, root listing or CPU count")
    return True


def smoke(cmd: list[str], timeout: int, log_path: Path) -> None:
    deadline = time.monotonic() + timeout
    data = bytearray()
    sent = False
    with log_path.open("xb", buffering=0) as log, selectors.DefaultSelector() as monitor:
        with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
            try:
                monitor.register(proc.stdout, selectors.EVENT_READ)
                while time.monotonic() < deadline and monitor.select(max(0, deadline - time.monotonic())):
                    block = os.read(proc.stdout.fileno(), 16384)
                    if not block:
                        raise RuntimeError(f"QEMU exited before shell verification: {proc.poll()}")
                    log.write(block)
                    data.extend(block.replace(b"\0", b"").replace(b"\r", b""))
                    if any(tag in data for tag in (b"panic(cpu", b"UNHANDLED]", b"[PI3-EL2 SYNC]")):
                        raise RuntimeError("guest panic or unhandled trap")
                    if not sent and PROMPT in data:
                        proc.stdin.write(CHECK)
                        proc.stdin.flush()
                        sent = True
                        data.clear()
                    elif sent and check_shell(bytes(data)):
                        return
                    if len(data) > 1024 * 1024:
                        raise RuntimeError("serial output exceeded 1 MiB")
                raise TimeoutError(f"shell verification exceeded {timeout}s")
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        proc.kill()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kc", type=Path, default=KC_DEFAULT)
    ap.add_argument("--qemu", default="qemu-system-aarch64")
    ap.add_argument("--timeout", type=int, default=120)
    ap.add_argument("--freq-hz", type=int, default=62500000)
    args = ap.parse_args()

    if args.timeout <= 0:
        ap.error("timeout must be positive")
    WORK.mkdir(parents=True, exist_ok=True)
    el2_blob = build_el2(WORK)
    print(f"[PI3-BUILD] vma2_el2_pi3.bin: {len(el2_blob)} bytes")

    tc_path = build_trustcache(WORK)
    rd_sz = RD_DEFAULT.stat().st_size
    dt_blob, ba_blob = build_tables(tc_path.stat().st_size, rd_sz, args.freq_hz)
    dt_path = WORK / "vma2_pi3.dt"
    dt_path.write_bytes(dt_blob)
    ba_path = WORK / "vma2_pi3_boot_args.bin"
    ba_path.write_bytes(ba_blob)

    cmd = [
        args.qemu,
        "-M", "raspi3b",
        "-display", "none",
        "-serial", "stdio",
        "-kernel", str(WORK / "vma2_el2_pi3.bin"),
        "-device", f"loader,file={tc_path},addr={TC_PA:#x},force-raw=on",
        "-device", f"loader,file={args.kc},addr={KC_PA:#x},force-raw=on",
        "-device", f"loader,file={dt_path},addr={DT_PA:#x},force-raw=on",
        "-device", f"loader,file={ba_path},addr={BA_PA:#x},force-raw=on",
    ]
    cmd += ["-device", f"loader,file={RD_DEFAULT},addr={RD_PA:#x},force-raw=on"]
    files = [(tc_path, TC_PA, KC_PA), (args.kc, KC_PA, DT_PA), (dt_path, DT_PA, BA_PA),
             (ba_path, BA_PA, RD_PA), (RD_DEFAULT, RD_PA, PANIC_PA)]
    for path, start, end in files:
        if not 0 < path.stat().st_size <= end - start or "," in str(path):
            raise ValueError(f"invalid loader size or path: {path}")
    log_path = Path(tempfile.mkdtemp(prefix="boot-", dir=WORK)) / "serial.log"
    with log_path.with_name("SHA256SUMS").open("x") as hashes:
        for path in [WORK / "vma2_el2_pi3.bin", *(f[0] for f in files)]:
            sha = hashlib.sha256()
            with path.open("rb") as image:
                for block in iter(lambda: image.read(1024 * 1024), b""):
                    sha.update(block)
            print(sha.hexdigest(), path.name, sep="  ", file=hashes)
    print(f"[QEMU-PI3] {log_path}", flush=True)
    smoke(cmd, args.timeout, log_path)
    print("[QEMU-PI3] verified uname, root listing and one CPU")


if __name__ == "__main__":
    main()
