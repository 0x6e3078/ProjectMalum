#!/usr/bin/env python3
"""Test booting macOS 27.2.1 (26B131) BaseSystem / Full OS APFS disk image over
PCIe ECAM + GICv2m MSI + AppleVirtIOBlockStorageDevice (virtio-blk-pci) on Cortex-A76
with Pure-EL1 (e) shim (HCR_EL2.VM = 0)!"""
import argparse, os, struct, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import malum_paths  # noqa: E402,F401
if os.environ.get("MALUM_PROBES_DIR"): sys.path.insert(0, os.environ["MALUM_PROBES_DIR"])
from appledt import DeviceTree
from nvram import NVRAMBootSpec, empty_bank

SRC   = Path(__file__).resolve().parent
WORK  = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
DT_IN = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131")) / "DeviceTree.vma2macosap.bin"
KC_IMG = WORK / "vma2_arm64_e.img"

ap = argparse.ArgumentParser()
ap.add_argument("--disk", type=Path, required=True, help="Raw GPT/APFS disk image for virtio-blk-pci")
ap.add_argument("--trustcache", type=Path, required=True, help="Raw TrustCache v1/v2 file (unwrapped)")
ap.add_argument("--root-dev", default="disk0s1", help="BSD root device (e.g. disk0s1 or disk1s1)")
ap.add_argument("--extra-args", default="-s", help="Extra XNU boot-args")
ap.add_argument("--timeout", type=int, default=70)
ap.add_argument("--send-cmd", default="sw_vers; uname -a; ls -la /\n")
ARGS = ap.parse_args()

# 1. Wrap TrustCache with Apple's 8-byte external trust cache container header
tc_raw = ARGS.trustcache.read_bytes()
# Unwrap IM4P if present (check for raw v1/v2 version == 1 or 2)
tc_ver = struct.unpack_from("<I", tc_raw, 0)[0]
if tc_ver not in (1, 2):
    # Find IM4P payload marker "rtsc"/"trst" or version=1/2 header
    idx = tc_raw.find(b"\x01\x00\x00\x00")
    if idx < 0:
        idx = tc_raw.find(b"\x02\x00\x00\x00")
    assert idx >= 0, f"Cannot find TrustCache payload in {ARGS.trustcache}"
    tc_raw = tc_raw[idx:]
tc_ext = struct.pack("<II", 1, 8) + tc_raw
tc_path = WORK / "disk_boot.trustcache.ext"
tc_path.write_bytes(tc_ext)
TC_SZ = len(tc_ext)

# Align PHYS_BASE/TC_PA below KC_PA (0x43004000) with enough room for 444 KiB OS TrustCache!
# Must preserve (PHYS_BASE & 0x1ffffff) == (VIRT_BASE & 0x1ffffff)!
# Reserve 1 MiB (0x100000) before KC_PA = 0x43004000 -> PHYS_BASE = 0x42F04000, VIRT_BASE = 0xfffffe0006F04000!
PHYS_BASE = 0x42F04000
VIRT_BASE = 0xfffffe0006F04000
MEM_SIZE  = 0xBC000000
TC_PA     = PHYS_BASE
DT_PA     = 0x48200000
BA_PA     = 0x48280000
TOP_KD    = 0x48400000  # No RAMDisk needed — booting straight off virtio-blk-pci!

# 2. Patch Apple DeviceTree.vma2macosap.bin with QEMU virt GICv2 + GICv2m MSI + PCIe ECAM!
dt = DeviceTree(DT_IN.read_bytes())
dt.resolve_placeholders()

QEMU_FREQ = 62500000
dt.set_u32("/device-tree", "clock-frequency", QEMU_FREQ)
dt.set("/device-tree", "platform-name", b"vma2macos\x00")
dt.put_u64("/device-tree/chosen", "dram-base", PHYS_BASE)
dt.put_u64("/device-tree/chosen", "dram-size", MEM_SIZE)
dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
dt.put("/device-tree/chosen", "nvram-proxy-data", empty_bank(nv_spec))
dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))
dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, MEM_SIZE))
dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, TC_SZ))

for i in range(4, 32):
    p_cpu = f"/device-tree/cpus/cpu{i}"
    if p_cpu in dt.nodes:
        del dt.nodes[p_cpu]
        if p_cpu in dt.children.get("/device-tree/cpus", []):
            dt.children["/device-tree/cpus"].remove(p_cpu)
for i in range(4):
    p_cpu = f"/device-tree/cpus/cpu{i}"
    dt.set(p_cpu, "timebase-frequency", struct.pack("<Q", QEMU_FREQ))
    dt.set(p_cpu, "clock-frequency", struct.pack("<Q", QEMU_FREQ))
    dt.set(p_cpu, "fixed-frequency", struct.pack("<Q", QEMU_FREQ))
    dt.set(p_cpu, "state", b"running\x00" if i == 0 else b"waiting\x00")

# Expose QEMU virt GICv2 + GICv2m MSI (0x08020000) + PCIe ECAM (0x4010000000) + MMIO (0x10000000)
ARM_IO_BASE = 0x08000000
dt.set("/device-tree/arm-io", "ranges", struct.pack("<QQQ", 0, ARM_IO_BASE, 0x4020000000))
dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", 0x09000000 - ARM_IO_BASE, 0x1000))
dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", 0x09010000 - ARM_IO_BASE, 0x1000))
dt.set("/device-tree/arm-io/gic", "compatible", b"ARM,gicv2\x00")
dt.set("/device-tree/arm-io/gic", "reg", struct.pack("<QQQQQQ",
    0x0, 0x1000,        # reg[0]: GICD @ 0x08000000
    0x10000, 0x2000,    # reg[1]: GICC @ 0x08010000
    0x20000, 0x1000,    # reg[2]: GICv2m MSI frame @ 0x08020000 (msi-frame-index=2!)
))
# Wire /arm-io/pcie for QEMU virt PCIe ECAM (0x4010000000) & 32-bit MMIO (0x10000000..0x3efeffff)
dt.set("/device-tree/arm-io/pcie", "reg", struct.pack("<QQ", 0x4010000000 - ARM_IO_BASE, 0x10000000))
dt.set("/device-tree/arm-io/pcie", "ranges", struct.pack("<IQQQ",
    0x02000000,                 # 32-bit non-prefetchable MMIO
    0x10000000,                 # PCI bus address
    0x10000000 - ARM_IO_BASE,   # Child offset in /arm-io -> CPU PA 0x10000000
    0x2eff0000,                 # Size
))
dt.set("/device-tree/arm-io/pcie", "bus-range", struct.pack("<II", 0, 1))
dt.set("/device-tree/arm-io/pcie", "interrupt-base", struct.pack("<I", 80))  # GICv2m SPI 48 -> INTID 80!

for drop in ("aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx", "pl061-buttons", "pvpanic"):
    dp = f"/device-tree/arm-io/{drop}"
    if dp in dt.children.get("/device-tree/arm-io", []):
        dt.children["/device-tree/arm-io"].remove(dp)
        del dt.nodes[dp]
if "/device-tree/port-virtual-1" in dt.children.get("/device-tree", []):
    dt.children["/device-tree"].remove("/device-tree/port-virtual-1")
    del dt.nodes["/device-tree/port-virtual-1"]

dt_blob = dt.serialize()
dt_path = WORK / "vma2_qemu_pcie.dt"
dt_path.write_bytes(dt_blob)

ba = bytearray(0x1000)
struct.pack_into("<HH", ba, 0, 2, 2)
struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, PHYS_BASE, MEM_SIZE, TOP_KD)
dt_va = VIRT_BASE + (DT_PA - PHYS_BASE)
struct.pack_into("<Q", ba, 0x60, dt_va)
struct.pack_into("<I", ba, 0x68, len(dt_blob))
cmdline = f"debug=0x14a serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw rd={ARGS.root_dev} {ARGS.extra_args}".encode()
ba[0x6c:0x6c + len(cmdline)] = cmdline
struct.pack_into("<Q", ba, 0x470, 0)
struct.pack_into("<Q", ba, 0x478, MEM_SIZE)
ba_path = WORK / "vma2_boot_args_pcie.bin"
ba_path.write_bytes(ba)

print(f"[PCIe-BOOT] disk={ARGS.disk.name} ({ARGS.disk.stat().st_size>>20} MiB) | TC={TC_PA:#x} ({TC_SZ} B) | rd={ARGS.root_dev}", flush=True)

cmd = [
    "qemu-system-aarch64",
    "-M", "virt,virtualization=on,gic-version=2",
    "-cpu", "cortex-a76",
    "-smp", "4",
    "-m", "4G",
    "-nographic",
    "-kernel", str(WORK / "vma2_el2.bin"),
    "-device", f"loader,file={KC_IMG},addr=0x43004000,force-raw=on",
    "-device", f"loader,file={dt_path},addr={DT_PA:#x},force-raw=on",
    "-device", f"loader,file={ba_path},addr={BA_PA:#x},force-raw=on",
    "-device", f"loader,file={tc_path},addr={TC_PA:#x},force-raw=on",
    "-drive", f"if=none,id=hd0,file={ARGS.disk},format=raw,snapshot=on",
    "-device", "virtio-blk-pci,drive=hd0,disable-legacy=on,disable-modern=off",
]
log_f = open("/tmp/vma2_pcie_live.log", "wb")
proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=log_f, stderr=subprocess.STDOUT)
try:
    time.sleep(ARGS.timeout)
    if ARGS.send_cmd:
        proc.stdin.write(ARGS.send_cmd.encode())
        proc.stdin.flush()
        time.sleep(6)
finally:
    proc.terminate()
    try: proc.wait(timeout=5)
    except Exception: proc.kill()
    log_f.close()
txt = Path("/tmp/vma2_pcie_live.log").read_text(errors="replace")
print(txt[-12000:])
