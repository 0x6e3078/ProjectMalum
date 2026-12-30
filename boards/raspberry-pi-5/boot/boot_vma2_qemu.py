#!/usr/bin/env python3
"""Boot the translated macOS 27.2.1 (26B131) vma2 kernelcache and its APFS restore ramdisk on
QEMU virt (-cpu cortex-a76, EL2, GICv3).

Memory layout, TrustCache container and ramdisk staging are malum_pack.py's, so the QEMU boot
exercises the same contracts as the Pi 5 image; only the peripherals differ (QEMU virt PL011,
PL031, GICv3 and its 62.5 MHz generic timer). Inputs come from extract_ipsw.py --ramdisk,
malum_xlate.py and inject_el1_shim.py. The serial log is written to --log.
"""
import argparse, os, struct, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import malum_paths  # noqa: E402,F401
if os.environ.get("MALUM_PROBES_DIR"): sys.path.insert(0, os.environ["MALUM_PROBES_DIR"])
from appledt import DeviceTree
from nvram import NVRAMBootSpec, empty_bank
from malum_pack import (BA_PA, DT_PA, KC_PA, MEM_SIZE, PHYS_BASE, RD_PA, TC_PA, VIRT_BASE,
                        unwrap_trustcache)

SRC = Path(__file__).resolve().parent
WORK = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
ROOTFS = Path(os.environ.get("MALUM_ROOTFS_DIR", "build/macos27-rootfs"))
DT_IN = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131")) / "DeviceTree.vma2macosap.bin"
KC_IMG = WORK / "vma2_arm64_e.img"
RD_IMG = WORK / "ramdisk_gpt.raw"
RD_TC = ROOTFS / "141-12288-179.dmg.trustcache"
RD_PREBOOT_UUID = b"D10C5F4D-49C2-499F-96A2-16C7463AC473\x00"  # as malum_pack.py
QEMU_FREQ = 62500000
QEMU_ARM_IO = 0x08000000
# Paravirtual vma2 devices QEMU virt does not provide; the same list malum_pack.py drops, minus
# pl031-rtc, which QEMU virt has at 0x09010000.
DROP_NODES = ("pcie", "aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx", "pl061-buttons",
              "pvpanic", "iosurface-mapper")


def build_el2() -> Path:
    elf, binary = WORK / "vma2_el2_qemu.elf", WORK / "vma2_el2_qemu.bin"
    subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror",
                    "-mcpu=cortex-a76", "-mgeneral-regs-only", "-mstrict-align",
                    "-fno-pic", "-fno-pie", "-no-pie", "-fno-stack-protector", "-Wl,--build-id=none",
                    "-DPANIC_NOTE_PA=0x400f0000ULL", "-Wl,-T," + str(SRC / "malum_el2.ld"),
                    str(SRC / "malum_el2.S"), str(SRC / "malum_el2.c"), "-o", str(elf)], check=True)
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binary)], check=True)
    return binary


def build_trustcache() -> bytes:
    raw = unwrap_trustcache(RD_TC.read_bytes())
    if len(raw) < 4 or struct.unpack_from("<I", raw, 0)[0] not in (1, 2):
        raise SystemExit(f"{RD_TC}: not a TrustCache v1/v2 payload")
    blob = struct.pack("<II", 1, 8) + raw  # kern_trustcache.c external container: 1 module at +8
    if len(blob) > KC_PA - TC_PA:
        raise SystemExit(f"TrustCache ({len(blob)} B) overlaps the kernelcache at {KC_PA:#x}")
    return blob


def drop(dt: DeviceTree, path: str) -> None:
    parent = path.rsplit("/", 1)[0]
    if path in dt.children.get(parent, []):
        dt.children[parent].remove(path)
        del dt.nodes[path]


def build_device_tree(tc_len: int, rd_len: int) -> bytes:
    dt = DeviceTree(DT_IN.read_bytes())
    dt.resolve_placeholders()
    dt.set_u32("/device-tree", "clock-frequency", QEMU_FREQ)
    dt.set("/device-tree", "platform-name", b"vma2macos\x00")
    dt.put_u64("/device-tree/chosen", "dram-base", PHYS_BASE)
    dt.put_u64("/device-tree/chosen", "dram-size", MEM_SIZE)
    dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
    dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
    dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
    for node, prop in (("defaults", "has-xart"), ("defaults", "force-sep-nonce"), ("filesystems-props", "isc_size")):
        dt.nodes.get(f"/device-tree/{node}", {}).pop(prop, None)
    nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
    dt.put("/device-tree/chosen", "nvram-proxy-data", empty_bank(nv_spec))
    dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
    dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
    dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
    dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))
    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, MEM_SIZE))
    dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, tc_len))
    dt.put("/device-tree/chosen", "boot-ramdmg-size", struct.pack("<Q", rd_len))
    dt.put("/device-tree/chosen", "boot-ramdmg-extents", struct.pack("<QQ", RD_PA, rd_len))
    dt.put("/device-tree/chosen", "apfs-preboot-uuid", RD_PREBOOT_UUID)

    for i in range(4, 32):
        drop(dt, f"/device-tree/cpus/cpu{i}")
    for i in range(4):
        cpu = f"/device-tree/cpus/cpu{i}"
        dt.set(cpu, "timebase-frequency", struct.pack("<Q", QEMU_FREQ))
        dt.set(cpu, "clock-frequency", struct.pack("<Q", QEMU_FREQ))
        dt.set(cpu, "fixed-frequency", struct.pack("<Q", QEMU_FREQ))
        dt.set(cpu, "state", b"running\x00" if i == 0 else b"waiting\x00")

    # /arm-io ranges must have a non-zero parent base (PE_get_soc_base_phys); QEMU virt MMIO from 0x08000000.
    dt.set("/device-tree/arm-io", "ranges", struct.pack("<QQQ", 0, QEMU_ARM_IO, 0x38000000))
    dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", 0x09000000 - QEMU_ARM_IO, 0x1000))
    # GICD 0x08000000, GICR 0x080a0000 (4 CPUs x 128 KiB, sized as QEMU's region), ITS 0x08080000.
    dt.set("/device-tree/arm-io/gic", "reg", struct.pack("<6Q", 0x0, 0x10000, 0xa0000, 0x400000, 0x80000, 0x10000))
    dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", 0x09010000 - QEMU_ARM_IO, 0x1000))
    for node in DROP_NODES:
        drop(dt, f"/device-tree/arm-io/{node}")
    drop(dt, "/device-tree/port-virtual-1")
    return dt.serialize()


def build_boot_args(dt_len: int, rd_len: int, extra: str) -> bytes:
    top_kd = (RD_PA + rd_len + 0x3fffff) & ~0x3fffff
    ba = bytearray(0x1000)
    struct.pack_into("<HH", ba, 0, 2, 2)
    struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, PHYS_BASE, MEM_SIZE, top_kd)
    struct.pack_into("<Q", ba, 0x60, VIRT_BASE + (DT_PA - PHYS_BASE))
    struct.pack_into("<I", ba, 0x68, dt_len)
    parts = ["debug=0x14a serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw", extra.strip(), "rd=disk1s1 -s"]
    cmdline = " ".join(p for p in parts if p).encode()
    if len(cmdline) > 1023:
        raise SystemExit(f"boot-args are {len(cmdline)} bytes; XNU's CommandLine holds at most 1023 + NUL")
    ba[0x6c:0x6c + len(cmdline)] = cmdline
    struct.pack_into("<Q", ba, 0x478, MEM_SIZE)
    return bytes(ba)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--timeout", type=int, default=600, help="seconds before QEMU is stopped (default 600)")
    ap.add_argument("--log", type=Path, default=WORK / "qemu_boot.log")
    ap.add_argument("--extra-args", default="", help="extra XNU boot-args")
    ap.add_argument("--interactive", action="store_true", help="attach the serial console to this terminal")
    args = ap.parse_args()

    for path in (DT_IN, KC_IMG, RD_IMG, RD_TC):
        if not path.is_file():
            raise SystemExit(f"missing input {path}: run extract_ipsw.py --ramdisk, malum_xlate.py, inject_el1_shim.py")
    el2 = build_el2()
    tc_blob = build_trustcache()
    rd_len = RD_IMG.stat().st_size
    dt_blob = build_device_tree(len(tc_blob), rd_len)
    if len(dt_blob) > BA_PA - DT_PA:
        raise SystemExit(f"DeviceTree ({len(dt_blob)} B) overlaps boot_args at {BA_PA:#x}")
    files = {"tc": (WORK / "vma2_qemu.tc", tc_blob), "dt": (WORK / "vma2_qemu.dt", dt_blob),
             "ba": (WORK / "vma2_qemu_boot_args.bin", build_boot_args(len(dt_blob), rd_len, args.extra_args))}
    for path, blob in files.values():
        path.write_bytes(blob)
    print(f"[QEMU] TC={TC_PA:#x} ({len(tc_blob)} B) DT={DT_PA:#x} ({len(dt_blob)} B) RD={RD_PA:#x} ({rd_len >> 20} MiB)")

    cmd = ["qemu-system-aarch64", "-M", "virt,virtualization=on,gic-version=3", "-cpu", "cortex-a76",
           "-smp", "4", "-m", "4G", "-nographic", "-kernel", str(el2)]
    for pa, path in ((TC_PA, files["tc"][0]), (KC_PA, KC_IMG), (DT_PA, files["dt"][0]),
                     (BA_PA, files["ba"][0]), (RD_PA, RD_IMG)):
        cmd += ["-device", f"loader,file={path},addr={pa:#x},force-raw=on"]
    if args.interactive:
        return subprocess.run(cmd).returncode

    args.log.parent.mkdir(parents=True, exist_ok=True)
    start = time.monotonic()
    with args.log.open("wb") as log:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            rc = proc.wait(timeout=args.timeout)
            print(f"[QEMU] exited rc={rc} after {time.monotonic() - start:.0f} s; log {args.log}")
            return rc
        except subprocess.TimeoutExpired:
            proc.terminate()
            proc.wait(timeout=10)
            print(f"[QEMU] stopped after {args.timeout} s timeout; log {args.log}")
            return 0


if __name__ == "__main__":
    sys.exit(main())
