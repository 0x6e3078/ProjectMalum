#!/usr/bin/env python3
"""Package Apple macOS 27.2.1 (26B131) vma2 + Pure-EL1 (e)/GICv2 shim + 4-Core EL2 Stub
into a bare-metal Raspberry Pi 5 (BCM2712) netbootable kernel_2712.img!

Memory layout on physical Raspberry Pi 5 (8 GB, clean upper RAM 0x40000000..0x1ffffffff):
  - 0x00080000 : Pi 5 EEPROM loads kernel_2712.img (~78 MiB, ends < 0x05000000)
  - 0x06000000 : VideoCore Property Mailbox request/response buffer (144 B)
  - 0x40080000 : vma2_el2_pi5.bin (9.6 KiB, HCR_EL2.VM=0 pure-EL1 boot stub)
  - 0x42FE4000 : PHYS_BASE & External TrustCache (23.3 KiB, < segLOWEST!)
  - 0x43004000 : vma2_arm64_e.img (81.67 MB static arm64e->v8.2 + 3.2 KiB EL1 (e)/GICv2 shim)
  - 0x48200000 : vma2_pi5.dt (Apple DeviceTree patched for BCM2712 GIC-400 + PL011 + 24 MHz)
  - 0x48280000 : vma2_boot_args.bin (populated with real HDMI framebuffer from VC Mailbox!)
  - 0x48400000 : Optional APFS Restore RAMDisk (if --ramdisk passed via initramfs @ 0x10000000)
  - top - 5 MiB: 1 MiB /pram panic log (in dram-size, not VM-managed), then the 4 MiB fallback framebuffer
"""
import argparse, hashlib, os, shutil, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

if os.environ.get("MALUM_PROBES_DIR"): sys.path.insert(0, os.environ["MALUM_PROBES_DIR"])
from appledt import DeviceTree, Property
from build_armstub import NOTICES, STUB, verify_boot_files
from nvram import NVRAMBootSpec, empty_bank

SRC   = Path(__file__).resolve().parent
WORK  = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
DT_IN = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131")) / "DeviceTree.vma2macosap.bin"
KC_IMG = WORK / "vma2_arm64_e.img"
ROOT_MATCH_SYSTEM = (b"<dict><key>IOProviderClass</key><string>AppleAPFSVolume</string><key>IOPropertyMatch</key>"
                     b"<dict><key>Role</key><array><string>System</string></array></dict></dict>\x00")
TC_IMG = WORK / "ramdisk.trustcache.ext"
RD_IMG = WORK / "ramdisk_gpt.raw"

STAGE_ADDR      = 0x00080000
MBOX_BUF_PA     = 0x06000000
INITRD_STAGE_PA = 0x08000000  # Optional 358 MiB initramfs staging (if used)
CONSOLE_UART_PA = {"rp1": 0x1c00030000, "debug": 0x107d001000}  # RP1 UART0 (GPIO14/15), J14 debug UART
ARM_IO_BASE     = 0x1000000000
VC_MBOX_PA      = 0x107c013880

EL2_PA         = 0x40080000
WIFI_FW_PA     = 0x42E00000  # Optional external CYW43455 Wi-Fi firmware staging (below BT_HCD_PA)
BT_HCD_PA      = 0x42EF0000  # Optional external BCM4345C0.hcd staging (64 KiB max, below PHYS_BASE)
RADIO_FW_LIMIT = 0x42F00000
PHYS_BASE      = 0x42F04000
VIRT_BASE = 0xfffffe0006F04000
MEM_SIZE  = 0xBC000000        # ~2.93 GiB (safe on both 4 GB & 8 GB Pi 5; expandable to 7 GiB)
FB_RESERVE = 0x400000         # 4 MiB fallback framebuffer at the top of RAM, outside dram-size
PANIC_SIZE = 0x100000         # 1 MiB panic log (/pram) just below it, inside dram-size, outside /memory
TC_PA     = 0x42F04000
KC_PA     = 0x43004000
DT_PA     = 0x48200000
BA_PA     = 0x48280000
RD_PA     = 0x48400000


WIFI_FW_NAMES = ("brcmfmac43455-sdio.bin", "brcmfmac43455-sdio.txt", "brcmfmac43455-sdio.clm_blob")
# SHA-256 of the Raspberry Pi OS CYW43455 set the native driver was brought up on, in WIFI_FW_NAMES
# order. Same pins as Pectin's pi5_wifi_fw=1 check (github.com/Cosmo/pectin, kernel/pack.py, 3c57ff2).
WIFI_FW_SHA256 = (
    "d608f866582519c0a28d86db43040f4f1b98dd1d153e72e9752586546b4a36c3",
    "ca709be81a78bdb6932936374f39943acbd7af07fae6151011127599a3ce9e3d",
    "9823842cae9fb9a5dd1e5fb31f595516ec7deee341354bef30bb3026eee29cc1",
)


def load_wifi_firmware(directory: Path, require_pinned: bool = True) -> tuple[bytes, bytes]:
    """Load external CYW43455 Wi-Fi firmware (bin, txt, clm_blob) for native Wi-Fi boot handoff.

    With require_pinned, every file must match WIFI_FW_SHA256, so an image never carries a
    firmware set the driver was not tested with.

    Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
    """
    names = WIFI_FW_NAMES
    capacity = BT_HCD_PA - WIFI_FW_PA
    files: list[bytes] = []
    remaining = capacity
    for name in names:
        path = directory / name
        with path.open("rb") as source:
            contents = source.read(remaining + 1)
        if not contents or len(contents) > remaining:
            raise SystemExit(f"Empty or oversized Wi-Fi firmware file: {path}")
        digest = hashlib.sha256(contents).hexdigest()
        if require_pinned and digest != WIFI_FW_SHA256[len(files)]:
            raise SystemExit(f"{path} is not the pinned Pi 5 Wi-Fi firmware (sha256 {digest}); "
                             "use the Raspberry Pi OS set or pass --allow-unpinned-wifi-firmware")
        files.append(contents)
        remaining -= len(contents)
    payload = b"".join(files)
    checksum = zlib.crc32(payload) & 0xFFFFFFFF
    descriptor = struct.pack("<QQIIII", WIFI_FW_PA, len(payload), *map(len, files), checksum)
    return payload, descriptor

def align64(x): return (x + 63) & ~63


def load_bluetooth_hcd(path: Path) -> tuple[bytes, bytes]:
    """Load an external CYW43455 .hcd firmware blob and build its /chosen descriptor."""
    payload = path.read_bytes()
    max_bytes = RADIO_FW_LIMIT - BT_HCD_PA
    if not payload or align64(len(payload)) > max_bytes:
        raise SystemExit(
            f"Bluetooth HCD {path} must be 1..{max_bytes} bytes (aligned); got {len(payload)} bytes"
        )
    crc32 = zlib.crc32(payload) & 0xFFFFFFFF
    descriptor = struct.pack("<QQII", BT_HCD_PA, len(payload), crc32, 0)
    return payload, descriptor

def add_v3d_node(dt: DeviceTree) -> None:
    # Register BCM2712 V3D 7.1 GPU node under /arm-io with its hardware GIC-400 SPIs
    # (verified from bcm2712-rpi-5-b.dtb & Linux drivers/gpu/drm/v3d/v3d_irq.c):
    #   source 0: HUB   (TFU + MMU) = GIC_SPI 250 -> INTID 282, level-high (kIOInterruptTypeLevel=1)
    #   source 1: CORE0 (CL + CSD)  = GIC_SPI 249 -> INTID 281, level-high (kIOInterruptTypeLevel=1)
    v3d_path = "/device-tree/arm-io/v3d"
    gic_phandle = dt.get("/device-tree/arm-io/gic", "AAPL,phandle")
    if v3d_path in dt.nodes or len(gic_phandle) != 4 or not any(gic_phandle):
        raise ValueError("unexpected vma2 V3D node or invalid GIC phandle")
    dt.nodes[v3d_path] = {
        "name": Property("name", b"v3d\x00"),
        "compatible": Property("compatible", b"ravyn,pi5-v3d\x00"),
        "reg": Property("reg", struct.pack("<QQQQ", 0x02000000, 0x4000, 0x02008000, 0x6000)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<IIII", 282, 1, 281, 1)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(v3d_path)
    dt.children[v3d_path] = []


def set_pi5_timebase(dt: DeviceTree) -> None:
    # The paired EL3 armstub measures the rate. EL2 checks CNTFRQ on each core.
    cpus = [f"/device-tree/cpus/cpu{i}" for i in range(4)]
    if not all(cpu in dt.nodes for cpu in cpus):
        raise ValueError("Missing Pi 5 CPU node in the vma2 DeviceTree")
    dt.set_u32("/device-tree", "clock-frequency", 24_000_000)
    for cpu in cpus:
        dt.put_u64(cpu, "timebase-frequency", 24_000_000)
        dt.put_u64(cpu, "fixed-frequency", 24_000_000)


def drop_product_util(dt: DeviceTree) -> bool:
    """Remove /product/util, the Apple Virtual Platform util-storage region map; True if it was there.

    Only AppleVirtIOUtilStorageDevice uses it, and that matches a VirtIO device the Pi does not have.
    But AppleNVMe.framework reports panic-log access as soon as IODeviceTree:/product/util exists, so
    DumpPanic asks for the NVMe panic-log namespace service, which no driver publishes, and _os_crash()es
    on every launch (KeepAlive restarts it about every 2 min). Without the node it looks for a panic-log
    partition in IOMedia, finds none and carries on. Ported from Pectin (github.com/Cosmo/pectin, 967b21c).
    """
    path = "/device-tree/product/util"
    if path not in dt.nodes:
        return False
    dt.children["/device-tree/product"].remove(path)
    pending = [path]
    while pending:
        current = pending.pop()
        pending.extend(dt.children.pop(current, ()))
        del dt.nodes[current]
    return True


DEBUG_ACK_PS = 1_000_000_000_000  # 1 s


def set_debug_ack_timeout(dt: DeviceTree) -> None:
    """Set the DebuggerXCallEnter ack timeout to 1 s in /chosen/machine-timeouts.

    Timebase-unit machine timeouts are u64 picoseconds (XNU converts them with
    nanoseconds_to_absolutetime); the -scale factors are u32. vma2's /machine-timeouts has
    debug-ack-scale = 0, so debug_ack_timeout resolves to 0 and DebuggerXCallEnter() falls back to
    24,000,000 timebase ticks: 1 s at 24 MHz, but only 0.44 s if the timebase is 54 MHz. Setting 1 s
    explicitly keeps it at 1 s whatever the timebase. The /chosen scale replaces the base 0 rather
    than multiplying it, so both properties are needed. Ported from Pectin (github.com/Cosmo/pectin, 967b21c).
    """
    chosen, path = "/device-tree/chosen", "/device-tree/chosen/machine-timeouts"
    if path not in dt.nodes:
        dt.nodes[path] = {"name": Property("name", b"machine-timeouts\x00")}
        dt.children[chosen].append(path)
        dt.children[path] = []
    dt.set(path, "debug-ack", struct.pack("<Q", DEBUG_ACK_PS))
    dt.set(path, "debug-ack-scale", struct.pack("<I", 1))


def panic_region_layout(mem_size: int, fb_reserve: int = FB_RESERVE) -> tuple[int, int, int]:
    """Return (panic_pa, managed_mem, dram_size) for a persistent panic log at the top of RAM.

    The region sits the way iBoot places it on a Mac: inside DRAM as XNU sees it (/chosen dram-base ..
    dram-base + dram-size) but outside the range the VM manages (boot_args memSize, /memory reg). Both
    matter. pmap maps VM_WIMG_WCOMB as Normal non-cacheable only when is_dram_addr(pa) and as Device-GRE
    otherwise, and check_for_panic_log() bzero()s the region early in PE_create_console(), where a DC ZVA
    on Device memory takes an alignment fault before there is a console. Inside the managed range it
    would be handed out as free pages. So it is carved from the top of the managed range, directly below
    the fallback framebuffer, which stays outside dram-size as before. arm_init checks that dram-size
    equals boot_args memSizeActual, so memSizeActual covers the region too.
    Ported from Pectin (github.com/Cosmo/pectin, 967b21c).
    """
    fb_pa = PHYS_BASE + mem_size - fb_reserve
    panic_pa = fb_pa - PANIC_SIZE
    managed_mem = panic_pa - PHYS_BASE
    dram_size = managed_mem + PANIC_SIZE
    if panic_pa % 0x4000 or panic_pa <= RD_PA:
        raise ValueError(f"panic region {panic_pa:#x} is misaligned or overlaps the boot payloads")
    return panic_pa, managed_mem, dram_size


def set_panic_region(dt: DeviceTree, panic_pa: int) -> None:
    """Point /pram at the panic region and size it in /chosen.

    XNU's check_for_panic_log() maps /pram reg[0] (u64 PA) for /chosen embedded-panic-log-size (u32)
    bytes and points gPanicBase/panic_info at it. vma2's template has /pram reg = 0 and no size, so both
    stay NULL, debug_buf_size is 0 and SavePanicInfo() faults writing the header through panic_info
    (a nested abort and no panic log). Ported from Pectin (github.com/Cosmo/pectin, 967b21c).
    """
    dt.set("/device-tree/pram", "reg", struct.pack("<QQ", panic_pa, PANIC_SIZE))
    dt.set("/device-tree/chosen", "embedded-panic-log-size", struct.pack("<I", PANIC_SIZE))


SERIAL_ARG = b"serial=3"


def quiet_patch_offset(cmdline: bytes) -> int | None:
    """Offset in boot_args of the digit Stage-1 turns into 0 when BOOT/cmdline.txt says quiet.

    Returns None when the command line does not hold exactly one serial= word, the packer's
    serial=3. A serial= that the caller added through --extra-args then wins as before.
    """
    words = cmdline.split()
    if words.count(SERIAL_ARG) != 1 or sum(w.startswith(b"serial=") for w in words) != 1:
        return None
    start = 0
    while True:
        i = cmdline.index(SERIAL_ARG, start)
        before_ok = i == 0 or cmdline[i - 1 : i].isspace()
        after = i + len(SERIAL_ARG)
        if before_ok and (after == len(cmdline) or cmdline[after : after + 1].isspace()):
            return 0x6C + after - 1
        start = i + 1


STAGE1_CONSOLE_C = SRC / "stage1_console.c"
STAGE1_CFLAGS = [
    "-Os", "-mstrict-align", "-mgeneral-regs-only", "-fno-pie", "-fno-stack-protector",
    "-fno-asynchronous-unwind-tables", "-fno-unwind-tables", "-fno-builtin", "-Wall", "-Wextra", "-Werror",
]
STAGE1_STACK = 0x400  # Stage-1 keeps at least this much of its 0x2000 slot free for the C call's stack


def build_stage1(asm: str, limit: int) -> bytes:
    """Assemble Stage-1 and link the firmware-bootargs reader (stage1_console.c) behind it."""
    with tempfile.TemporaryDirectory() as td:
        s_file = Path(td) / "stage1.S"
        c_obj = Path(td) / "stage1_console.o"
        elf_file = Path(td) / "stage1.elf"
        bin_file = Path(td) / "stage1.bin"
        s_file.write_text(asm)
        subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", *STAGE1_CFLAGS, "-c",
                        str(STAGE1_CONSOLE_C), "-o", str(c_obj)], check=True)
        ld_s1 = Path(td) / "s1.ld"
        ld_s1.write_text("ENTRY(_start) SECTIONS { . = 0x80000; .text : { *(.text.boot) *(.text*) *(.rodata*) } "
                         "/DISCARD/ : { *(.comment) *(.eh_frame*) } }")
        subprocess.run([
            "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib",
            "-Wl,-T," + str(ld_s1), str(s_file), str(c_obj), "-o", str(elf_file)
        ], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf_file), str(bin_file)],
                       check=True)
        blob = bin_file.read_bytes()
    if len(blob) + STAGE1_STACK > limit:
        raise SystemExit(f"stage1 too large: {len(blob)} bytes + {STAGE1_STACK:#x} stack > {limit:#x}")
    return blob


def build_parser():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", type=Path, default=WORK / "kernel_2712_macos27.img")
    ap.add_argument("--deploy-tftp", action="store_true", help="Deploy kernel to MALUM_TFTP_DIR with matching 24 MHz firmware already staged")
    ap.add_argument("--with-ramdisk", action="store_true", help="Stage 358 MiB APFS ramdisk via initramfs @ 0x10000000")
    ap.add_argument("--el2-ramdisk-check", action="store_true",
                    help="EL2 verifies the staged ramdisk copy at boot (diagnostic; off by default)")
    ap.add_argument("--cpus", type=int, default=4)
    ap.add_argument("--keep-rtc", action=argparse.BooleanOptionalAction, default=True,
                    help="Keep pl031-rtc mapped to BCM2712 SYS_TIMER (required by bsd_init)")
    ap.add_argument("--mem-gb", type=int, default=7, choices=[3, 7], help="3 GiB (safe) or 7 GiB (Pi 5 8 GB full RAM)")
    ap.add_argument("--trustcache", type=Path, default=None, help="Single raw or IM4P TrustCache file (default: WORK/ramdisk.trustcache.ext)")
    ap.add_argument("--trustcaches", default="", help="Comma-separated list of raw/IM4P TrustCache files to combine into a multi-module External TrustCache")
    ap.add_argument("--extra-bins", default="", help="Comma-separated list of ad-hoc signed Mach-O binaries whose CDHashes are injected into TrustCache v2 Module 0")
    ap.add_argument("--extra-cdhashes", default="", help="Comma-separated list of raw 40-hex-char SHA-256 CDHashes to inject into TrustCache v2 Module 0")
    ap.add_argument("--root-dev", default="",
                    help="BSD root device, e.g. disk0s3, or 'system' to match the APFS System-role volume")
    ap.add_argument("--console", choices=sorted(CONSOLE_UART_PA), default="rp1",
                    help="serial console: rp1 (GPIO14/15, default) or debug (J14 3-pin connector)")
    ap.add_argument("--wifi-firmware-dir", type=Path, default=None,
                    help="Stage external CYW43455 bin/txt/clm_blob at 0x42e00000 for malum_wifi=native")
    ap.add_argument("--allow-unpinned-wifi-firmware", action="store_true",
                    help="stage a CYW43455 set from --wifi-firmware-dir that does not match the pinned SHA-256s")
    ap.add_argument("--extra-args", default="ravyn_pi5=1", help="Extra XNU boot-args (default: ravyn_pi5=1)")
    ap.add_argument("--bt-hcd", type=Path, default=None,
                    help="Optional path to external BCM4345C0.hcd firmware blob (staged at 0x42ef0000 for malum_bt=1)")
    return ap


def main():
    args = build_parser().parse_args()
    if args.deploy_tftp:
        tftp = Path(os.environ.get("MALUM_TFTP_DIR", "build/tftp"))
        verify_boot_files(tftp, WORK)

    uart_pa = CONSOLE_UART_PA[args.console]
    mem_size = 0x1BC000000 if args.mem_gb == 7 else MEM_SIZE
    fb_width, fb_height, fb_stride, fb_reserve = 1024, 768, 4096, FB_RESERVE
    fb_fallback_pa = PHYS_BASE + mem_size - fb_reserve
    panic_pa, managed_mem, dram_size = panic_region_layout(mem_size, fb_reserve)

    # 1. Compile vma2_el2_pi5.bin with -DTARGET_PI5 (RP1 UART0 @ 0x1c00030000 + Aff1 PSCI)
    ld_script = SRC / "malum_el2.ld"
    subprocess.run([
        "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror", "-mcpu=cortex-a76",
        "-DTARGET_PI5", f"-DMALUM_UART_BASE={uart_pa:#x}ULL", "-Wl,-T," + str(ld_script),
        *(["-DMALUM_EL2_RAMDISK_CHECK"] if args.el2_ramdisk_check else []),
        str(SRC / "malum_el2.S"), str(SRC / "malum_el2.c"),
        "-o", str(WORK / "vma2_el2_pi5.elf")
    ], check=True)
    subprocess.run([
        "aarch64-linux-gnu-objcopy", "-O", "binary",
        str(WORK / "vma2_el2_pi5.elf"), str(WORK / "vma2_el2_pi5.bin")
    ], check=True)
    el2_blob = (WORK / "vma2_el2_pi5.bin").read_bytes()
    print(f"[PI5-M27] Built vma2_el2_pi5.bin: {len(el2_blob)} bytes")

    # 2. Patch Apple DeviceTree.vma2macosap.bin for REAL Raspberry Pi 5 (BCM2712)
    dt = DeviceTree(DT_IN.read_bytes())
    for line in dt.resolve_placeholders():
        print(f"[PI5-M27] DT placeholder {line}")

    def _unwrap_tc(raw_tc: bytes) -> bytes:
        if len(raw_tc) >= 4 and struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2):
            return raw_tc
        if raw_tc[:1] == b"\x30":
            def _tlv(b, o):
                t = b[o]; o += 1; length = b[o]; o += 1
                if length & 0x80:
                    nb = length & 0x7f; length = int.from_bytes(b[o:o+nb], "big"); o += nb
                return t, o, o + length
            _, pos, end = _tlv(raw_tc, 0)
            elems = []
            while pos < end:
                t, vs, ve = _tlv(raw_tc, pos); elems.append((t, raw_tc[vs:ve])); pos = ve
            assert len(elems) >= 4 and elems[0][1] == b"IM4P" and elems[3][0] == 0x04
            return elems[3][1]
        return raw_tc

    def _macho_cdhashes(bin_path: Path) -> list:
        import hashlib
        b = bin_path.read_bytes()
        magic = struct.unpack_from("<I", b, 0)[0]
        slices = []
        if magic in (0xBEBAFECA, 0xCAFEBABE):  # FAT_MAGIC (big-endian on disk)
            nfat = struct.unpack_from(">I", b, 4)[0]
            for i in range(nfat):
                _cpu, _sub, soff, ssz, _al = struct.unpack_from(">IIIII", b, 8 + i * 20)
                slices.append(b[soff : soff + ssz])
        elif magic == 0xFEEDFACF:
            slices.append(b)
        else:
            raise AssertionError(f"Not 64-bit LE or Fat Mach-O: {bin_path} (magic={magic:#x})")

        hashes = []
        for sb in slices:
            assert struct.unpack_from("<I", sb, 0)[0] == 0xFEEDFACF, f"Slice not 64-bit LE Mach-O: {bin_path}"
            ncmds = struct.unpack_from("<I", sb, 16)[0]
            off = 32
            cs_off = cs_sz = 0
            for _ in range(ncmds):
                cmd, cmdsz = struct.unpack_from("<II", sb, off)
                if cmd == 0x1D:  # LC_CODE_SIGNATURE
                    cs_off, cs_sz = struct.unpack_from("<II", sb, off + 8)
                    break
                off += cmdsz
            assert cs_off and cs_sz, f"No LC_CODE_SIGNATURE in {bin_path}"
            sb_magic, sb_len, sb_cnt = struct.unpack_from(">III", sb, cs_off)
            assert sb_magic == 0xFADE0CC0, f"Not CSMAGIC_EMBEDDED_SIGNATURE in {bin_path}"
            found = False
            for i in range(sb_cnt):
                btype, boff = struct.unpack_from(">II", sb, cs_off + 12 + i * 8)
                cd_pos = cs_off + boff
                cd_magic, cd_len = struct.unpack_from(">II", sb, cd_pos)
                if cd_magic == 0xFADE0C02:  # CSMAGIC_CODEDIRECTORY
                    hashes.append(hashlib.sha256(sb[cd_pos : cd_pos + cd_len]).digest()[:20])
                    found = True
                    break
            if not found:
                raise RuntimeError(f"No CodeDirectory found in {bin_path}")
        return hashes

    if args.trustcaches:
        mods = [_unwrap_tc(Path(p.strip()).read_bytes()) for p in args.trustcaches.split(",") if p.strip()]
        # Merge all TrustCache v2 entry tables into ONE sorted Module 0 so XNU loads 100%
        # of entries (XNU skips external module indices >= 2 as engineering trustcaches).
        versions = [struct.unpack_from("<I", m, 0)[0] if len(m) >= 24 else None for m in mods]
        print(f"[PI5-M27] TrustCache module versions: {versions}")
        if all(v in (1, 2) for v in versions):
            by_hash = {}
            base_uuid = mods[0][4:20]
            for m, ver in zip(mods, versions):
                cnt = struct.unpack_from("<I", m, 20)[0]
                esz = 24 if ver == 2 else 22  # v1 entry: cdhash[20], hash_type, flags
                assert len(m) == 24 + cnt * esz, f"Unexpected TCv{ver} size {len(m)} for {cnt} entries"
                for i in range(cnt):
                    ent = m[24 + i * esz : 24 + (i + 1) * esz]
                    cdhash = ent[:20]
                    if cdhash not in by_hash:
                        # Clear constraint_category (byte 22) so unsealed Macintosh HD binaries
                        # never hit AMFI Launch Constraint Violations while keeping platform trust.
                        by_hash[cdhash] = ent[:22] + b"\x00\x00"
            if args.extra_bins:
                for bp in [Path(x.strip()) for x in args.extra_bins.split(",") if x.strip()]:
                    for cdh in _macho_cdhashes(bp):
                        # TrustCache v2 entry: 20B cdhash + hash_type(2=SHA256) + flags(0) + constraint(0) + pad(0)
                        by_hash[cdh] = cdh + bytes([2, 0, 0, 0])
                        print(f"[PI5-M27] Added TrustCache CDHash for {bp.name}: {cdh.hex()}")
            if args.extra_cdhashes:
                for hx in [x.strip() for x in args.extra_cdhashes.split(",") if x.strip()]:
                    cdh = bytes.fromhex(hx)
                    assert len(cdh) == 20, f"Invalid 20-byte CDHash hex: {hx}"
                    by_hash[cdh] = cdh + bytes([2, 0, 0, 0])
                    print(f"[PI5-M27] Added raw TrustCache CDHash: {cdh.hex()}")
            sorted_entries = [by_hash[k] for k in sorted(by_hash.keys())]
            merged = struct.pack("<I", 2) + base_uuid + struct.pack("<I", len(sorted_entries)) + b"".join(sorted_entries)
            tc_blob = struct.pack("<II", 1, 8) + merged
            print(f"[PI5-M27] Merged {len(mods)} TrustCache files -> 1 module ({len(sorted_entries):,} entries, {len(tc_blob):,} B)")
        else:
            hdr_sz = 4 + 4 * len(mods)
            offs = []
            body = bytearray()
            for m in mods:
                while (hdr_sz + len(body)) % 16 != 0:
                    body.append(0)
                offs.append(hdr_sz + len(body))
                body.extend(m)
            tc_blob = struct.pack(f"<I{len(mods)}I", len(mods), *offs) + bytes(body)
            print(f"[PI5-M27] Packed {len(mods)} TrustCache modules ({len(tc_blob):,} B)")
    elif args.trustcache is not None:
        raw_tc = _unwrap_tc(args.trustcache.read_bytes())
        tc_blob = struct.pack("<II", 1, 8) + raw_tc if (len(raw_tc) >= 4 and struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2)) else raw_tc
    else:
        tc_blob = TC_IMG.read_bytes()
    assert len(tc_blob) <= (KC_PA - TC_PA), f"TrustCache too large: {len(tc_blob)}"
    kc_blob = KC_IMG.read_bytes()
    rd_sz = RD_IMG.stat().st_size if args.with_ramdisk else 0
    top_kd = (((RD_PA + rd_sz) if rd_sz else (BA_PA + 0x10000)) + 0x3fffff) & ~0x3fffff
    if top_kd + 0x1000000 > panic_pa:
        raise SystemExit(f"Boot payloads end at {top_kd:#x}, too close to the panic region at {panic_pa:#x}")

    set_pi5_timebase(dt)
    dt.set("/device-tree", "platform-name", b"vma2macos\x00")
    dt.put_u64("/device-tree/chosen", "dram-base", PHYS_BASE)
    dt.put_u64("/device-tree/chosen", "dram-size", dram_size)
    # System Information > Memory reads /chosen "dram-type". Every BCM2712 Pi 5 ships LPDDR4X.
    dt.put("/device-tree/chosen", "dram-type", b"LPDDR4X\x00")
    dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
    dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
    dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
    set_debug_ack_timeout(dt)
    # Pi 5 has no Apple SEP / iBoot System Container (iSC): DELETE has-xart completely
    # (IOKit deserializes 4-byte DT props as non-NULL OSData even if 0x00000000!) so
    # apfs_boot_util (mount-phase-1) cleanly skips the iSC xART volume mount!
    dt.nodes.get("/device-tree/defaults", {}).pop("has-xart", None)
    dt.nodes.get("/device-tree/defaults", {}).pop("force-sep-nonce", None)
    dt.nodes.get("/device-tree/filesystems-props", {}).pop("isc_size", None)
    nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
    dt.put("/device-tree/chosen", "nvram-proxy-data", empty_bank(nv_spec))
    dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
    dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
    dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
    dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))
    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, managed_mem))
    set_panic_region(dt, panic_pa)
    print(f"[PI5-M27] DT: /pram reg={panic_pa:#x}+{PANIC_SIZE:#x} (top of DRAM, unmanaged), "
          f"dram-size=memSizeActual={dram_size:#x}, memSize={managed_mem:#x}")
    dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, len(tc_blob)))
    dt.put("/device-tree/chosen/memory-map", "Framebuffer", struct.pack("<QQ", fb_fallback_pa, fb_reserve))

    if rd_sz:
        dt.put("/device-tree/chosen", "boot-ramdmg-size", struct.pack("<Q", rd_sz))
        dt.put("/device-tree/chosen", "boot-ramdmg-extents", struct.pack("<QQ", RD_PA, rd_sz))
        dt.put("/device-tree/chosen", "apfs-preboot-uuid", b"D10C5F4D-49C2-499F-96A2-16C7463AC473\x00")
    if args.root_dev == "system":
        # IOFindBSDRoot prefers this over rd=; APFS container numbering (iSC vs main) varies between boots
        dt.put("/device-tree/chosen", "root-matching", ROOT_MATCH_SYSTEM)

    # About This Mac name and Chip; put: the stock /product node has no product-soc-name
    dt.set("/device-tree/product", "product-name", b"Raspberry Pi 5\x00")
    dt.set("/device-tree/product", "product-description", b"Raspberry Pi 5 running Project Malum\x00")
    dt.put("/device-tree/product", "product-soc-name", b"Broadcom BCM2712\x00")
    if drop_product_util(dt):
        print("[PI5-M27] DT: dropped /product/util (no AVP util storage on Pi 5)")

    # 4 Cortex-A76 cores (vmpidr_el2 virtualizes MPIDR=0..3 so cpuN/reg stays 0..3!)
    for i in range(4, 32):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        if p_cpu in dt.nodes:
            del dt.nodes[p_cpu]
            if p_cpu in dt.children.get("/device-tree/cpus", []):
                dt.children["/device-tree/cpus"].remove(p_cpu)
    for i in range(4):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        dt.set(p_cpu, "clock-frequency", struct.pack("<Q", 2700000000))
        dt.set(p_cpu, "state", b"running\x00" if i == 0 else b"waiting\x00")

    # BCM2712 + RP1 high-MMIO /arm-io window: 0x10_0000_0000 .. 0x1f_ffff_ffff
    dt.set("/device-tree/arm-io", "ranges", struct.pack("<QQQ", 0, 0x1000000000, 0x1000000000))
    dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", uart_pa - ARM_IO_BASE, 0x1000))
    dt.set("/device-tree/arm-io/gic", "compatible", b"ARM,gicv2\x00")
    dt.set("/device-tree/arm-io/gic", "reg", struct.pack("<QQQQ", 0x7fff9000, 0x1000, 0x7fffa000, 0x2000))  # GIC-400!

    drops = ["pcie", "aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx", "pl061-buttons", "pvpanic",
             # Paravirt IOSurface mapper: its reg (0x20210000) lands on real BCM2712 MMIO through the arm-io
             # ranges, and the APV-IOSFC driver writing there stops every core from seeing GIC-400 nIRQ.
             "iosurface-mapper"]
    if not args.keep_rtc:
        drops.append("pl031-rtc")
    else:
        dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", 0x7c003000, 0x1000))
    for drop in drops:
        dp = f"/device-tree/arm-io/{drop}"
        if dp in dt.children.get("/device-tree/arm-io", []):
            dt.children["/device-tree/arm-io"].remove(dp)
            del dt.nodes[dp]
    if "/device-tree/port-virtual-1" in dt.children.get("/device-tree", []):
        dt.children["/device-tree"].remove("/device-tree/port-virtual-1")
        del dt.nodes["/device-tree/port-virtual-1"]

    extra_tokens = (args.extra_args or "").split()
    wifi_native_mode = "malum_wifi=native" in extra_tokens
    wifi_payload, wifi_descriptor = b"", b""
    if args.wifi_firmware_dir is not None:
        wifi_payload, wifi_descriptor = load_wifi_firmware(args.wifi_firmware_dir,
                                                           not args.allow_unpinned_wifi_firmware)
        print(f"[PI5-M27] Wi-Fi firmware: PA={WIFI_FW_PA:#x}, bytes={len(wifi_payload)}, "
              f"CRC32={zlib.crc32(wifi_payload) & 0xFFFFFFFF:08x}")
    if wifi_native_mode or args.wifi_firmware_dir is not None:
        gic_phandle = dt.get("/device-tree/arm-io/gic", "AAPL,phandle")
        wifi_path = "/device-tree/arm-io/sdio2"
        dt.nodes[wifi_path] = {
            "name": Property("name", b"sdio2\x00"),
            "compatible": Property("compatible", b"brcm,bcm2712-sdhci\x00"),
            "reg": Property("reg", struct.pack("<QQ", 0x01100000, 0x600)),
            "interrupt-parent": Property("interrupt-parent", gic_phandle),
            "interrupts": Property("interrupts", struct.pack("<II", 306, 1)),
        }
        dt.children.setdefault("/device-tree/arm-io", []).append(wifi_path)
        dt.children[wifi_path] = []
    if wifi_descriptor:
        dt.put("/device-tree/chosen", "pi5-wifi-firmware", wifi_descriptor)

    # Register display-subsystem node under /arm-io so IOMobileFramebuffer.framework's
    # getDisplayListNumber() counts the reference framebuffer.
    disp_path = "/device-tree/arm-io/disp0"
    dt.nodes[disp_path] = {
        "name": Property("name", b"disp0\x00"),
        "device_type": Property("device_type", b"display-subsystem\x00"),
        "compatible": Property("compatible", b"ravyn,pi5-display\x00"),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(disp_path)
    dt.children[disp_path] = []
    add_v3d_node(dt)

    # BCM2712 MIP0 (RP1 MSI-X) interrupt controller node: 6 edge-triggered GIC-400 SPIs
    # starting at INTID 160 (SPI 128). Ported from Pectin (github.com/Cosmo/pectin, 60541f9).
    gic_phandle = dt.nodes["/device-tree/arm-io/gic"]["AAPL,phandle"].value
    rp1_msi_path = "/device-tree/arm-io/rp1-msi"
    dt.nodes[rp1_msi_path] = {
        "name": Property("name", b"rp1-msi\x00"),
        "compatible": Property("compatible", b"brcm,bcm2712-mip\x00"),
        "reg": Property("reg", struct.pack("<QQ", 0x130000, 0xc0)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<12I", 160, 0, 161, 0, 162, 0, 163, 0, 164, 0, 165, 0)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(rp1_msi_path)
    dt.children[rp1_msi_path] = []

    hcd_blob, hcd_descriptor = (load_bluetooth_hcd(args.bt_hcd) if args.bt_hcd else (b"", b""))
    if hcd_blob:
        print(f"[PI5-M27] Bluetooth HCD: PA={BT_HCD_PA:#x}, bytes={len(hcd_blob)}, CRC32={zlib.crc32(hcd_blob) & 0xFFFFFFFF:08x}")
        dt.put("/device-tree/chosen", "pi5-bluetooth-hcd", hcd_descriptor)

    # Stage-1 records the firmware FDT passed in x0 here: <u64 pa, u64 totalsize>, both 0 if
    # x0 held no valid FDT. Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo.
    dt.put("/device-tree/chosen", "firmware-fdt", bytes(16))
    dt_blob, dt_offs = dt.serialize_indexed()
    off_fdt, fdt_len = dt_offs["/device-tree/chosen/firmware-fdt"]
    if off_fdt % 4 or fdt_len != 16 or dt_blob[off_fdt : off_fdt + fdt_len] != bytes(16):
        raise ValueError("Invalid /chosen/firmware-fdt reservation in DeviceTree")
    (WORK / "vma2_pi5.dt").write_bytes(dt_blob)

    # 3. Build macOS 27 boot_args (4 KiB)
    ba = bytearray(0x1000)
    struct.pack_into("<HH", ba, 0, 2, 2)
    struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, PHYS_BASE, managed_mem, top_kd)
    # Pre-populate 1024x768x32 fallback RAM framebuffer (display_bcm2712 upgrades to live VideoCore HDMI FB if plugged in)
    struct.pack_into("<6Q", ba, 40, fb_fallback_pa, 1, fb_stride, fb_width, fb_height, 32)
    dt_va = VIRT_BASE + (DT_PA - PHYS_BASE)
    struct.pack_into("<Q", ba, 0x60, dt_va)
    struct.pack_into("<I", ba, 0x68, len(dt_blob))
    parts = ["debug=0x14e", "serial=3", "-v", "-noprogressonce", "keepsyms=1", "-vm_compressor_wk_sw"]
    if args.cpus != 4:
        parts.append(f"cpus={args.cpus}")
    if args.extra_args:
        parts.append(args.extra_args.strip())
    if args.root_dev and args.root_dev != "system":
        parts.append(f"rd={args.root_dev}")
    elif rd_sz:
        parts.append("rd=disk1s1 -s")
    cmdline = " ".join(parts).encode()
    # boot_args.CommandLine is char[BOOT_LINE_LENGTH=1024] at 0x6c; 0x470 onward are later fields.
    if len(cmdline) > 1023:
        raise SystemExit(f"boot-args are {len(cmdline)} bytes; XNU's CommandLine holds at most 1023 + NUL")
    ba[0x6c:0x6c + len(cmdline)] = cmdline
    quiet_off = quiet_patch_offset(cmdline)
    if quiet_off is None:
        print("[PI5-M27] --extra-args sets serial=; Stage-1 will not apply cmdline.txt quiet")
    struct.pack_into("<Q", ba, 0x470, 0)
    struct.pack_into("<Q", ba, 0x478, dram_size)  # memSizeActual must equal /chosen dram-size

    # 4. Pack Stage-1 ARM64 Linux Image header + payloads into kernel_2712.img
    stage1_sz = 0x2000
    el2_off = stage1_sz
    tc_off  = el2_off + align64(len(el2_blob))
    dt_off  = tc_off  + align64(len(tc_blob))
    ba_off  = dt_off  + align64(len(dt_blob))
    kc_off  = ba_off  + align64(len(ba))
    hcd_off  = kc_off  + align64(len(kc_blob))
    wifi_off = hcd_off + align64(len(hcd_blob))
    total_sz = wifi_off + (align64(len(wifi_payload)) if wifi_payload else 0)
    wifi_copy_asm = (
        f"""    /* Copy external Wi-Fi firmware -> {hex(WIFI_FW_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(wifi_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(WIFI_FW_PA)}
    ldr     x2, ={hex(align64(len(wifi_payload)))}
    bl      copy64
"""
        if wifi_payload else ""
    )
    wifi_flush_asm = (
        f"""    ldr     x0, ={hex(WIFI_FW_PA)}
    ldr     x1, ={hex(WIFI_FW_PA + align64(len(wifi_payload)))}
fl_wifi:
    dc      cvac, x0
    add     x0, x0, #64
    cmp     x0, x1
    b.lo    fl_wifi
"""
        if wifi_payload else ""
    )
    assert STAGE_ADDR + total_sz < MBOX_BUF_PA, f"Image overlaps MBOX_BUF_PA: {hex(STAGE_ADDR + total_sz)}"
    quiet_asm = (
        f"""    /* BOOT/cmdline.txt said quiet: boot_args serial=3 -> serial=0 (no XNU serial console) */
    cbz     x15, quiet_done
    ldr     x0, ={hex(BA_PA + quiet_off)}
    mov     w1, #0x30
    strb    w1, [x0]
    adr     x0, msg_quiet
    bl      puts
quiet_done:
"""
        if quiet_off is not None else ""
    )

    asm = f"""
.section .text.boot, "ax"
.global _start
_start:
    b       real_start
    .word   0
    .quad   0x80000
    .quad   {hex(total_sz)}
    .quad   0x0a
    .quad   0, 0, 0
    .ascii  "ARM\\x64"
    .word   0

real_start:
    mov     x17, x0                     /* save Pi firmware FDT pointer (Linux arm64 boot ABI) */
    mov     x15, #0                     /* 1 once the firmware bootargs say quiet */
    msr     daifset, #0xf
    ldr     x20, ={hex(uart_pa)}
    adr     x0, msg_banner
    bl      puts

    /* Copy vma2_el2_pi5.bin -> {hex(EL2_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(el2_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(EL2_PA)}
    ldr     x2, ={hex(align64(len(el2_blob)))}
    bl      copy64

    /* Copy TrustCache -> {hex(TC_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(tc_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(TC_PA)}
    ldr     x2, ={hex(align64(len(tc_blob)))}
    bl      copy64

{wifi_copy_asm}
    /* Copy DeviceTree -> {hex(DT_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(dt_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(DT_PA)}
    ldr     x2, ={hex(align64(len(dt_blob)))}
    bl      copy64

    /* Record firmware FDT <pa, totalsize> into /chosen/firmware-fdt if valid and below EL2_PA.
     * MMU is off: aligned 32-bit accesses only. */
    ldr     x9, ={hex(DT_PA)}
    ldr     x1, ={hex(off_fdt)}
    add     x9, x9, x1
    cbz     x17, fdt_none
    tst     x17, #7
    b.ne    fdt_none
    ldr     x2, ={hex(EL2_PA)}
    cmp     x17, x2
    b.hs    fdt_none
    ldr     w3, [x17, #0]
    ldr     w4, =0xedfe0dd0             /* 0xd00dfeed big-endian */
    cmp     w3, w4
    b.ne    fdt_none
    ldr     w5, [x17, #4]
    rev     w5, w5                      /* totalsize */
    cmp     w5, #0x28
    b.lo    fdt_none
    mov     w6, #0x100000
    cmp     w5, w6
    b.hi    fdt_none
    add     x6, x17, w5, uxtw
    cmp     x6, x2
    b.hi    fdt_none
    str     w17, [x9, #0]
    lsr     x7, x17, #32
    str     w7, [x9, #4]
    str     w5, [x9, #8]
    str     wzr, [x9, #12]
    /* Does /chosen/bootargs (BOOT/cmdline.txt) hold the word quiet? The C reader needs a
     * stack: use the free top of this 0x2000-byte Stage-1 slot. */
    adr     x0, _start
    add     x0, x0, #{hex(stage1_sz)}
    mov     sp, x0
    mov     x0, x17
    uxtw    x1, w5
    bl      malum_stage1_quiet
    mov     x15, x0
    adr     x0, msg_fdt_ok
    bl      puts
    b       fdt_done
fdt_none:
    adr     x0, msg_fdt_none
    bl      puts
fdt_done:

    /* Copy boot_args -> {hex(BA_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(ba_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(BA_PA)}
    ldr     x2, ={hex(align64(len(ba)))}
    bl      copy64
{quiet_asm}
    /* Copy vma2_arm64_e.img (81.67 MB) -> {hex(KC_PA)} */
    adr     x0, msg_copy_kc
    bl      puts
    adr     x10, _start
    ldr     x11, ={hex(kc_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(KC_PA)}
    ldr     x2, ={hex(align64(len(kc_blob)))}
    bl      copy64

    /* Optional: copy external Bluetooth HCD firmware -> {hex(BT_HCD_PA)} */
    ldr     x2, ={hex(align64(len(hcd_blob)))}
    cbz     x2, skip_bt_hcd
    adr     x10, _start
    ldr     x11, ={hex(hcd_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(BT_HCD_PA)}
    bl      copy64
skip_bt_hcd:

    /* Optional: copy 358 MiB initramfs -> {hex(RD_PA)} */
    ldr     x2, ={hex(align64(rd_sz))}
    cbz     x2, skip_rd
    adr     x0, msg_copy_rd
    bl      puts
    ldr     x0, ={hex(INITRD_STAGE_PA)}
    ldr     x1, ={hex(RD_PA)}
    ldr     x2, ={hex(align64(rd_sz))}  /* puts clobbers x2 */
    bl      copy64
skip_rd:

    /* Query Pi 5 VideoCore Property Mailbox for real 1024x768x32 HDMI framebuffer */
    ldr     x21, ={hex(MBOX_BUF_PA)}
    adr     x22, mbox_req
    mov     x23, #0
mbox_cp:
    ldr     w0, [x22, x23]
    str     w0, [x21, x23]
    add     x23, x23, #4
    cmp     x23, #144
    b.lo    mbox_cp
    dc      civac, x21
    add     x0, x21, #64
    dc      civac, x0
    add     x0, x21, #128
    dc      civac, x0
    dsb     sy

    ldr     x24, ={hex(VC_MBOX_PA)}
    mov     w25, #0x40000
mbox_wait_tx:
    ldr     w0, [x24, #0x18]
    tbz     w0, #31, mbox_send
    subs    w25, w25, #1
    b.ne    mbox_wait_tx
    b       mbox_done
mbox_send:
    orr     w0, w21, #8
    str     w0, [x24, #0x20]
    dsb     sy

    mov     w25, #0x100000
mbox_wait_rx:
    ldr     w0, [x24, #0x18]
    tbnz    w0, #30, mbox_rx_spin
    ldr     w1, [x24, #0x00]
    and     w2, w1, #0xf
    cmp     w2, #8
    b.eq    mbox_got_rx
mbox_rx_spin:
    subs    w25, w25, #1
    b.ne    mbox_wait_rx
    b       mbox_done
mbox_got_rx:
    dc      ivac, x21
    add     x0, x21, #64
    dc      ivac, x0
    add     x0, x21, #128
    dc      ivac, x0
    dsb     sy
    ldr     w0, [x21, #4]
    ldr     w1, =0x80000000
    cmp     w0, w1
    b.ne    mbox_done
    ldr     w26, [x21, #112]
    and     w26, w26, #0x3fffffff
    ldr     w27, [x21, #132]
    cbz     w26, mbox_done
    /* Patch boot_args.Video at {hex(BA_PA)} + 40 */
    ldr     x1, ={hex(BA_PA)}
    uxtw    x2, w26
    str     x2, [x1, #40]
    mov     x2, #1
    str     x2, [x1, #48]
    uxtw    x2, w27
    str     x2, [x1, #56]
    mov     x2, #1024
    str     x2, [x1, #64]
    mov     x2, #768
    str     x2, [x1, #72]
    mov     x2, #32
    str     x2, [x1, #80]
    adr     x0, msg_fb_ok
    bl      puts
mbox_done:

    /* Clean D-cache to PoC over EL2 stub + kernel + DT + boot_args */
    adr     x0, msg_jump
    bl      puts
    ldr     x0, ={hex(EL2_PA)}
    ldr     x1, ={hex(EL2_PA + 0x10000)}
fl_el2:
    dc      cvac, x0
    add     x0, x0, #64
    cmp     x0, x1
    b.lo    fl_el2

    ldr     x0, ={hex(BT_HCD_PA)}
    ldr     x1, ={hex(BT_HCD_PA + align64(len(hcd_blob)))}
fl_hcd:
    cmp     x0, x1
    b.hs    fl_hcd_done
    dc      cvac, x0
    add     x0, x0, #64
    b       fl_hcd
fl_hcd_done:

{wifi_flush_asm}
    ldr     x0, ={hex(PHYS_BASE)}
    ldr     x1, ={hex(top_kd)}
fl_kc:
    dc      cvac, x0
    add     x0, x0, #64
    cmp     x0, x1
    b.lo    fl_kc
    dsb     sy
    ic      iallu
    dsb     sy
    isb

    /* Jump into vma2_el2_pi5.bin at EL2! */
    ldr     x1, ={hex(EL2_PA)}
    br      x1

copy64:
    cbz     x2, copy_done
copy_loop:
    ldp     x3, x4, [x0], #16
    ldp     x5, x6, [x0], #16
    stp     x3, x4, [x1], #16
    stp     x5, x6, [x1], #16
    ldp     x3, x4, [x0], #16
    ldp     x5, x6, [x0], #16
    stp     x3, x4, [x1], #16
    stp     x5, x6, [x1], #16
    subs    x2, x2, #64
    b.hi    copy_loop
copy_done:
    ret

puts:
    ldrb    w1, [x0], #1
    cbz     w1, 2f
1:  ldr     w2, [x20, #0x18]
    tbnz    w2, #5, 1b
    str     w1, [x20, #0x00]
    b       puts
2:  ret

.balign 16
mbox_req:
    .word 144, 0
    .word 0x00048003, 8, 8, 1024, 768
    .word 0x00048004, 8, 8, 1024, 768
    .word 0x00048009, 8, 8, 0, 0
    .word 0x00048005, 4, 4, 32
    .word 0x00048006, 4, 4, 0
    .word 0x00040001, 8, 4, 4096, 0
    .word 0x00040008, 4, 4, 0
    .word 0, 0

msg_banner:  .asciz "\\r\\n[PI5-SILICON-M27] Stage-1 Relocator Online on BCM2712!\\r\\n"
msg_copy_kc: .asciz "[PI5-SILICON-M27] Relocating Apple macOS 27.2.1 (26B131) vma2 (81.67 MB) -> 0x43004000...\\r\\n"
msg_copy_rd: .asciz "[PI5-SILICON-M27] Relocating APFS Restore RAMDisk (358 MiB) -> 0x48400000...\\r\\n"
msg_fdt_ok:  .asciz "[PI5-SILICON-M27] Firmware FDT recorded in /chosen/firmware-fdt\\r\\n"
msg_fdt_none: .asciz "[PI5-SILICON-M27] No firmware FDT in x0 (leaving /chosen/firmware-fdt empty)\\r\\n"
msg_fb_ok:   .asciz "[PI5-SILICON-M27] VideoCore HDMI 1024x768x32 Framebuffer Active!\\r\\n"
msg_jump:    .asciz "[PI5-SILICON-M27] Flushing caches & jumping to Pure-EL1 EL2 Stub @ 0x40080000...\\r\\n"
msg_quiet:   .asciz "[PI5-SILICON-M27] cmdline.txt says quiet: XNU serial console off (serial=0)\\r\\n"
.balign 4
"""

    stage1_blob = build_stage1(asm, stage1_sz)

    out = bytearray(total_sz)
    out[0:len(stage1_blob)] = stage1_blob
    out[el2_off:el2_off + len(el2_blob)] = el2_blob
    out[tc_off:tc_off + len(tc_blob)] = tc_blob
    out[dt_off:dt_off + len(dt_blob)] = dt_blob
    out[ba_off:ba_off + len(ba)] = ba
    out[kc_off:kc_off + len(kc_blob)] = kc_blob
    if hcd_blob:
        out[hcd_off:hcd_off + len(hcd_blob)] = hcd_blob
    if wifi_payload:
        out[wifi_off:wifi_off + len(wifi_payload)] = wifi_payload
    args.out.write_bytes(out)
    print(f"[PI5-M27] Packed {args.out} ({len(out) / (1024*1024):.2f} MiB) | MEM={mem_size >> 30} GiB | RD={rd_sz >> 20} MiB")
    print(f"[PI5-M27] Boot requires armstub={STUB} in config.txt. Install {STUB} and {NOTICES} at the boot root.")

    if args.deploy_tftp:
        bak = tftp / "kernel_2712.bigsur.img"
        if not bak.exists() and (tftp / "kernel_2712.img").exists():
            shutil.copy2(tftp / "kernel_2712.img", bak)
            print(f"[BACKUP] Saved Big Sur kernel -> {bak}")
        cfg_bak = tftp / "config.bigsur.txt"
        if not cfg_bak.exists() and (tftp / "config.txt").exists():
            shutil.copy2(tftp / "config.txt", cfg_bak)
            print(f"[BACKUP] Saved Big Sur config -> {cfg_bak}")
        shutil.copy2(args.out, tftp / "kernel_2712.img")
        print(f"[DEPLOY] Deployed macOS 27.2.1 -> {tftp / 'kernel_2712.img'}")

if __name__ == "__main__":
    main()
