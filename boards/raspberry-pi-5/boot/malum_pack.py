#!/usr/bin/env python3
"""Package Apple macOS 27.2.1 (26B131) vma2 + Pure-EL1 (e)/GICv2 shim + 4-Core EL2 Stub
into a bare-metal Raspberry Pi 5 (BCM2712) netbootable kernel_2712.img!

Memory layout on physical Raspberry Pi 5 (clean upper RAM from 0x40000000 to the end of RAM, which stage1_ram.c
finds at boot):
  - 0x00080000 : Pi 5 EEPROM loads kernel_2712.img (~78 MiB, ends < 0x05000000)
  - 0x06000000 : VideoCore Property Mailbox request/response buffer (144 B)
  - 0x06001000 : Stage-1 EL2 4 KiB L1 identity page table (1 GiB blocks, torn down before EL2 entry)
  - 0x06100000 : received frames, only while the Wake on LAN listener runs (520 KiB, stage1_wol.c)
  - 0x0b000040, 0x20000040 : note of a shutdown with Wake on LAN (20 B each, wol_packet.h)
  - 0x20000000 : how many kernel panics in a row (12 B, panic_restart.h says why here). Leave it alone: it has to
                 survive the restart and the next run of macOS
  - 0x40080000 : vma2_el2_pi5.bin (9.6 KiB, HCR_EL2.VM=0 pure-EL1 boot stub)
  - 0x42FE4000 : PHYS_BASE & External TrustCache (23.3 KiB, < segLOWEST!)
  - 0x43004000 : vma2_arm64_e.img (81.67 MB static arm64e->v8.2 + 3.2 KiB EL1 (e)/GICv2 shim)
  - 0x48200000 : vma2_pi5.dt (Apple DeviceTree patched for BCM2712 GIC-400 + PL011 + 24 MHz)
  - 0x48280000 : vma2_boot_args.bin (populated with real HDMI framebuffer from VC Mailbox!)
  - 0x48400000 : Optional APFS Restore RAMDisk (if --ramdisk passed via initramfs @ 0x10000000)
  - top - 5 MiB: 1 MiB /pram panic log (in dram-size, not VM-managed), then the 4 MiB fallback framebuffer
"""
from __future__ import annotations

import argparse, hashlib, os, re, shutil, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import malum_paths  # noqa: E402,F401
if os.environ.get("MALUM_PROBES_DIR"): sys.path.insert(0, os.environ["MALUM_PROBES_DIR"])
from appledt import DeviceTree, Property
import clang_tools
import elflink
import radio_firmware
from build_armstub import NOTICES, STUB, verify_boot_files
from nvram import NVRAMBootSpec, empty_bank
from radio_firmware import WIFI_FW_PA, align64, load_bluetooth_hcd, load_wifi_firmware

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
STAGE1_PT_PA    = MBOX_BUF_PA + 0x1000  # 4 KiB-aligned L1 identity page table (torn down before EL2 entry)
# EL2 Non-VHE (HCR_EL2.E2H=0) Stage-1 4 KiB granule, 39-bit VA (T0SZ=25 -> 512 x 1 GiB L1 blocks):
#   - Attr0 = 0xFF: Normal Memory, Outer/Inner Write-Back Non-transient Read/Write-Allocate
#   - Attr1 = 0x00: Device-nGnRnE
#   - Entries 0..15  (0x00_0000_0000..0x03_FFFF_FFFF, 16 GiB): Normal WB WA, ISH, RW, X (BCM2712 4/8/16 GB DRAM;
#     unlike BCM2711, BCM2712 has no MMIO at 0xFC000000..0xFFFF_FFFF — verified in stage1_ram.c & malum_platform.hpp)
#   - Entries 64..127 (0x10_0000_0000..0x1F_FFFF_FFFF, 64 GiB): Device-nGnRnE, RW, XN (BCM2712 /arm-io + RP1 MMIO)
STAGE1_MAIR_EL2       = 0x00000000000000FF
STAGE1_TCR_EL2        = 0x80823519  # RES1(31,23) | PS=40b(2<<16) | TG0=4K | SH0=ISH | ORGN0=WBWA | IRGN0=WBWA | T0SZ=25
STAGE1_L1_DRAM_ATTR   = 0x0000000000000741  # Valid|Block | AttrIndx=0 | AP[1]=1(RES1) | SH=ISH | AF=1 | XN=0
STAGE1_L1_MMIO_ATTR   = 0x0040000000000445  # Valid|Block | AttrIndx=1 | AP[1]=1(RES1) | SH=0   | AF=1 | XN=1
STAGE1_DRAM_GIB_COUNT = 16
STAGE1_MMIO_GIB_START = 64
STAGE1_MMIO_GIB_COUNT = 64
INITRD_STAGE_PA = 0x08000000  # Optional 358 MiB initramfs staging (if used)
PANIC_NOTE_PA   = 0x20000000  # panic_restart.h
CONSOLE_UART_PA = {"rp1": 0x1c00030000, "debug": 0x107d001000}  # RP1 UART0 (GPIO14/15), J14 debug UART
ARM_IO_BASE     = 0x1000000000
VC_MBOX_PA      = 0x107c013880

EL2_PA         = 0x40080000
PHYS_BASE      = 0x42F04000  # radio_firmware.py uses the 1 MiB below 0x42F00000
VIRT_BASE = 0xfffffe0006F04000
MEM_SIZE  = 0xBC000000        # ~2.93 GiB (safe on both 4 GB & 8 GB Pi 5; expandable to 7 GiB)
# --mem-gb: RAM from PHYS_BASE up. Each ends 0x10FC000 below the end of a 4, 8 or 16 GB board's RAM.
MEM_PROFILES = {3: MEM_SIZE, 7: 0x1BC000000, 15: 0x3BC000000}
FB_RESERVE = 0x400000         # 4 MiB fallback framebuffer at the top of RAM, outside dram-size
PANIC_SIZE = 0x100000         # 1 MiB panic log (/pram) just below it, inside dram-size, outside /memory
TC_PA     = 0x42F04000
KC_PA     = 0x43004000
DT_PA     = 0x48200000
BA_PA     = 0x48280000
RD_PA     = 0x48400000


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
        "compatible": Property("compatible", b"malum,pi5-v3d\x00"),
        "reg": Property("reg", struct.pack("<QQQQ", 0x02000000, 0x4000, 0x02008000, 0x6000)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<IIII", 282, 1, 281, 1)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(v3d_path)
    dt.children[v3d_path] = []


def add_bt_uart_node(dt: DeviceTree) -> None:
    """The UART behind Bluetooth, for its interrupt: serial@7d50c000 in bcm2712-rpi-5-b.dtb, GIC SPI 276, level-high."""
    path = "/device-tree/arm-io/bt-uart"
    gic_phandle = dt.get("/device-tree/arm-io/gic", "AAPL,phandle")
    if path in dt.nodes or len(gic_phandle) != 4 or not any(gic_phandle):
        raise ValueError("unexpected Bluetooth UART node or invalid GIC phandle")
    # /arm-io maps 0x10_0000_0000 upwards.
    dt.nodes[path] = {
        "name": Property("name", b"bt-uart\x00"),
        "compatible": Property("compatible", b"malum,pi5-bt-uart\x00"),
        "reg": Property("reg", struct.pack("<QQ", 0x7d50c000, 0x20)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<II", 276 + 32, 1)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(path)
    dt.children[path] = []


def add_watchdog_node(dt: DeviceTree) -> None:
    """The interrupt that feeds the hardware watchdog: system timer 7c003000, channel 3, GIC SPI 67, level-high."""
    path = "/device-tree/arm-io/watchdog"
    gic_phandle = dt.get("/device-tree/arm-io/gic", "AAPL,phandle")
    if path in dt.nodes or len(gic_phandle) != 4 or not any(gic_phandle):
        raise ValueError("unexpected watchdog node or invalid GIC phandle")
    # /arm-io maps 0x10_0000_0000 upwards.
    dt.nodes[path] = {
        "name": Property("name", b"watchdog\x00"),
        "compatible": Property("compatible", b"malum,pi5-watchdog\x00"),
        "reg": Property("reg", struct.pack("<QQQQ", 0x7d200000, 0x28, 0x7c003000, 0x1c)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<II", 67 + 32, 1)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(path)
    dt.children[path] = []


def add_sd_card_node(dt: DeviceTree) -> None:
    """The microSD controller, for its interrupt: sdio1, mmc@fff000 in bcm2712-rpi-5-b.dtb, GIC SPI 273, level-high."""
    path = "/device-tree/arm-io/sd-card"
    gic_phandle = dt.get("/device-tree/arm-io/gic", "AAPL,phandle")
    if path in dt.nodes or len(gic_phandle) != 4 or not any(gic_phandle):
        raise ValueError("unexpected SD controller node or invalid GIC phandle")
    dt.nodes[path] = {
        "name": Property("name", b"sd-card\x00"),
        "compatible": Property("compatible", b"malum,pi5-sd-card\x00"),
        "reg": Property("reg", struct.pack("<QQ", 0xfff000, 0x600)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<II", 273 + 32, 1)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(path)
    dt.children[path] = []


def add_nvme_msi_node(dt: DeviceTree) -> None:
    """MIP1 turns PCIe1's first MSI vector into GIC SPI 255, an edge. From Pectin b4afe8d by Cosmo."""
    path = "/device-tree/arm-io/nvme-msi"
    gic_phandle = dt.get("/device-tree/arm-io/gic", "AAPL,phandle")
    if path in dt.nodes or len(gic_phandle) != 4 or not any(gic_phandle):
        raise ValueError("unexpected NVMe MSI node or invalid GIC phandle")
    dt.nodes[path] = {
        "name": Property("name", b"nvme-msi\x00"),
        "compatible": Property("compatible", b"brcm,bcm2712-mip\x00"),
        "reg": Property("reg", struct.pack("<QQ", 0x131000, 0xc0)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<II", 255 + 32, 0)),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(path)
    dt.children[path] = []


def add_apple_usb(dt: DeviceTree, layout: Path) -> DeviceTree:
    """The tree with the /arm-io/pcie bridge of an --apple-usb kernelcache (docs/APPLE-USB-STACK.md)."""
    import apple_usb_dt

    frame_pa = apple_usb_dt.frame_phys(apple_usb_dt.layout_frame_va(layout), VIRT_BASE, PHYS_BASE)
    return DeviceTree(apple_usb_dt.add_usb_to_blob(dt.serialize(), frame_pa))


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


def unwrap_trustcache(raw_tc: bytes) -> bytes:
    """Return the raw TrustCache v1/v2 payload of a raw or IM4P-wrapped TrustCache file."""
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
NATIVE_IRQ_ARG = b"malum_native_irq=1"


def digit_patch_offset(cmdline: bytes, arg: bytes) -> int | None:
    """Offset in boot_args of the last digit of `arg`, which Stage-1 can turn into 0.

    Returns None when the command line does not hold that key exactly once, with that value.
    """
    words = cmdline.split()
    key = arg[: arg.index(b"=") + 1]
    if words.count(arg) != 1 or sum(w.startswith(key) for w in words) != 1:
        return None
    start = 0
    while True:
        i = cmdline.index(arg, start)
        before_ok = i == 0 or cmdline[i - 1 : i].isspace()
        after = i + len(arg)
        if before_ok and (after == len(cmdline) or cmdline[after : after + 1].isspace()):
            return 0x6C + after - 1
        start = i + 1


def quiet_patch_offset(cmdline: bytes) -> int | None:
    """The digit of the packer's serial=3, for BOOT/cmdline.txt's quiet. A serial= that the caller added
    through --extra-args wins: then there is nothing to patch."""
    return digit_patch_offset(cmdline, SERIAL_ARG)


def verbose_patch_offset(cmdline: bytes) -> int | None:
    """Offset of the packer's '-v' flag inside boot_args, blanked to spaces when BOOT/cmdline.txt says quiet."""
    hits = [m.start() for m in re.finditer(rb"(?:^| )(-v)(?:$| )", cmdline)]
    if len(hits) != 1:
        return None
    pos = cmdline.find(b"-v", hits[0])
    return 0x6C + pos if pos >= 0 else None


def digit_patch_asm(bit: int, offset: int | None, name: str) -> str:
    """Stage-1 code that writes '0' over one boot_args digit when bit `bit` of malum_stage1_words() is set."""
    if offset is None:
        return ""
    return f"""    tbz     x15, #{bit}, {name}_done
    ldr     x0, ={hex(BA_PA + offset)}
    mov     w1, #0x30
    strb    w1, [x0]
    adr     x0, msg_{name}
    bl      puts
{name}_done:
"""


def verbose_patch_asm(bit: int, offset: int | None, name: str) -> str:
    """Stage-1 code that blanks '-v' with spaces when bit `bit` of malum_stage1_words() is set."""
    if offset is None:
        return ""
    return f"""    tbz     x15, #{bit}, {name}_done
    ldr     x0, ={hex(BA_PA + offset)}
    mov     w1, #0x20
    strb    w1, [x0]
    strb    w1, [x0, #1]
{name}_done:
"""


def ram_detect_asm(table: list[int], stage1_sz: int) -> tuple[str, str]:
    """Stage-1's call of stage1_ram.c, after DeviceTree and boot_args are in place, and the table it reads."""
    code = f"""
    /* Size boot_args and the DeviceTree for the RAM the firmware reports */
    adr     x0, _start
    add     x0, x0, #{stage1_sz:#x}
    mov     sp, x0
    sub     sp, sp, #32
    stp     x15, x17, [sp]
    str     x20, [sp, #16]
    adr     x0, ram_layout
    bl      malum_stage1_ram
    ldp     x15, x17, [sp]
    ldr     x20, [sp, #16]
    add     sp, sp, #32
    adr     x1, msg_ram_ok
    adr     x2, msg_ram_packed
    cmp     w0, #16
    csel    x0, x1, x2, lo
    bl      puts
"""
    data = f"""
msg_ram_ok:     .asciz "[PI5-SILICON-M27] RAM size taken from the firmware\\r\\n"
msg_ram_packed: .asciz "[PI5-SILICON-M27] RAM size unclear: keeping the packed size\\r\\n"
.balign 8
ram_layout: .quad {', '.join(f'{v:#x}' for v in table)}
"""
    return code, data



def stage1_l1_descriptors() -> list[int]:
    """Reference 512-entry EL2 Stage-1 L1 1 GiB-block page table for BCM2712 (4/8/16 GB Pi 5)."""
    table = [0] * 512
    for i in range(STAGE1_DRAM_GIB_COUNT):
        table[i] = (i << 30) | STAGE1_L1_DRAM_ATTR
    for i in range(STAGE1_MMIO_GIB_START, STAGE1_MMIO_GIB_START + STAGE1_MMIO_GIB_COUNT):
        table[i] = (i << 30) | STAGE1_L1_MMIO_ATTR
    return table


def stage1_dcache_helpers_asm() -> str:
    """Leaf ARM64 helpers (zero stack writes) for temporary EL2 identity-mapped D-cache around bulk copy64."""
    mmio_base_desc = (STAGE1_MMIO_GIB_START << 30) | STAGE1_L1_MMIO_ATTR
    return f"""
stage1_mmu_enable:
    /* Build 4 KiB L1 identity page table (512 x 1 GiB blocks) at x0 (STAGE1_PT_PA) */
    mov     x1, x0
    add     x2, x0, #0x1000
1:  stp     xzr, xzr, [x1], #16
    cmp     x1, x2
    b.lo    1b

    /* DRAM 0x00_0000_0000..0x03_FFFF_FFFF (entries 0..15): Normal WB RW-Allocate, ISH, RW, X */
    mov     x1, x0
    movz    x2, #{hex(STAGE1_L1_DRAM_ATTR)}
    mov     x3, #{STAGE1_DRAM_GIB_COUNT}
    mov     x4, #0x40000000
2:  str     x2, [x1], #8
    add     x2, x2, x4
    subs    x3, x3, #1
    b.ne    2b

    /* BCM2712 /arm-io + RP1 MMIO 0x10_0000_0000..0x1F_FFFF_FFFF (entries 64..127): Device-nGnRnE, XN */
    add     x1, x0, #{STAGE1_MMIO_GIB_START * 8}
    ldr     x2, ={hex(mmio_base_desc)}
    mov     x3, #{STAGE1_MMIO_GIB_COUNT}
3:  str     x2, [x1], #8
    add     x2, x2, x4
    subs    x3, x3, #1
    b.ne    3b

    dsb     sy
    movz    x1, #{hex(STAGE1_MAIR_EL2)}
    msr     mair_el2, x1
    ldr     x1, ={hex(STAGE1_TCR_EL2)}
    msr     tcr_el2, x1
    msr     ttbr0_el2, x0
    tlbi    alle2
    dsb     sy
    isb

    mrs     x28, sctlr_el2
    bic     x1, x28, #(1 << 19)         /* clear WXN so writable identity-mapped Stage-1 text stays executable */
    orr     x1, x1, #(1 << 0)           /* SCTLR_EL2.M */
    orr     x1, x1, #(1 << 2)           /* SCTLR_EL2.C */
    orr     x1, x1, #(1 << 12)          /* SCTLR_EL2.I */
    bic     x28, x28, #(1 << 0)         /* ensure teardown always clears M */
    bic     x28, x28, #(1 << 2)         /* ensure teardown always clears C */
    msr     sctlr_el2, x1
    isb
    ret

stage1_dc_civac:
    cbz     x1, 2f
    add     x1, x0, x1
    bic     x0, x0, #63
1:  dc      civac, x0
    add     x0, x0, #64
    cmp     x0, x1
    b.lo    1b
2:  ret

stage1_mmu_disable:
    dsb     sy
    isb
    msr     sctlr_el2, x28              /* clear SCTLR_EL2.M | SCTLR_EL2.C (restore pre-MMU state) */
    dsb     sy
    isb
    tlbi    alle2
    ic      iallu
    dsb     sy
    isb
    ret
"""


def stage1_dcache_copy_asm(kc_off: int, kc_len: int, rd_sz: int, enabled: bool = True) -> str:
    """Stage-1 bulk copy64 sequence for kernelcache + optional ramdisk, with EL2 D-cache when enabled."""
    kc_aligned = align64(kc_len)
    rd_aligned = align64(rd_sz)
    if not enabled:
        return f"""
    /* Copy vma2_arm64_e.img (81.67 MB) -> {hex(KC_PA)} (uncached: --no-stage1-dcache) */
    adr     x0, msg_copy_kc
    bl      puts
    adr     x10, _start
    ldr     x11, ={hex(kc_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(KC_PA)}
    ldr     x2, ={hex(kc_aligned)}
    bl      copy64

    /* Optional: copy 358 MiB initramfs -> {hex(RD_PA)} */
    ldr     x2, ={hex(rd_aligned)}
    cbz     x2, skip_rd
    adr     x0, msg_copy_rd
    bl      puts
    ldr     x0, ={hex(INITRD_STAGE_PA)}
    ldr     x1, ={hex(RD_PA)}
    ldr     x2, ={hex(rd_aligned)}  /* puts clobbers x2 */
    bl      copy64
skip_rd:
"""
    return f"""
    /* Copy vma2_arm64_e.img (81.67 MB) -> {hex(KC_PA)} with temporary EL2 identity-mapped D-cache */
    adr     x0, msg_copy_kc
    bl      puts
    ldr     x0, ={hex(STAGE1_PT_PA)}
    bl      stage1_mmu_enable

    adr     x10, _start
    ldr     x11, ={hex(kc_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(KC_PA)}
    ldr     x2, ={hex(kc_aligned)}
    bl      copy64
    ldr     x0, ={hex(KC_PA)}
    ldr     x1, ={hex(kc_aligned)}
    bl      stage1_dc_civac

    /* Optional: copy 358 MiB initramfs -> {hex(RD_PA)} while EL2 D-cache is active */
    ldr     x2, ={hex(rd_aligned)}
    cbz     x2, skip_rd
    adr     x0, msg_copy_rd
    bl      puts
    ldr     x0, ={hex(INITRD_STAGE_PA)}
    ldr     x1, ={hex(RD_PA)}
    ldr     x2, ={hex(rd_aligned)}  /* puts clobbers x2 */
    bl      copy64
    ldr     x0, ={hex(RD_PA)}
    ldr     x1, ={hex(rd_aligned)}
    bl      stage1_dc_civac
skip_rd:
    bl      stage1_mmu_disable
"""

STAGE1_CONSOLE_C = SRC / "stage1_console.c"
STAGE1_RANDOM_C = SRC / "stage1_random.c"
STAGE1_RAM_C = SRC / "stage1_ram.c"
STAGE1_WOL_C = SRC / "stage1_wol.c"
WOL_RAM_PA = 0x06100000  # stage1_wol.c receives frames from here on
STAGE1_CFLAGS = [
    "-Os", "-mstrict-align", "-mgeneral-regs-only", "-fno-pic", "-fno-pie", "-fno-stack-protector",
    "-fno-asynchronous-unwind-tables", "-fno-unwind-tables", "-fno-builtin", "-Wall", "-Wextra", "-Werror",
]
STAGE1_STACK = 0x400  # Stage-1 keeps at least this much of its 0x2000 slot free for the C call's stack


def build_stage1(asm: str, limit: int) -> bytes:
    """Assemble Stage-1 and link the firmware-bootargs reader (stage1_console.c), the RNG200 seed
    mixer (stage1_random.c) and the RAM size detection (stage1_ram.c) behind it."""
    with tempfile.TemporaryDirectory() as td:
        s_file = Path(td) / "stage1.S"
        c_obj = Path(td) / "stage1_console.o"
        r_obj = Path(td) / "stage1_random.o"
        m_obj = Path(td) / "stage1_ram.o"
        elf_file = Path(td) / "stage1.elf"
        bin_file = Path(td) / "stage1.bin"
        s_file.write_text(asm)
        script = ("ENTRY(_start) SECTIONS { . = 0x80000; .text : { *(.text.boot) *(.text*) *(.rodata*) } "
                  "/DISCARD/ : { *(.comment) *(.eh_frame*) } }")
        if clang_tools.enabled():
            c_flags = ["-ffreestanding", *STAGE1_CFLAGS]
            objects = clang_tools.compile_objects(Path(td), [s_file], ["-ffreestanding"])
            objects += clang_tools.compile_objects(Path(td), [STAGE1_CONSOLE_C, STAGE1_RANDOM_C, STAGE1_RAM_C], c_flags)
            return checked_stage1(clang_tools.text_only(elflink.link(objects, script), "stage 1"), limit)
        for src, obj in ((STAGE1_CONSOLE_C, c_obj), (STAGE1_RANDOM_C, r_obj), (STAGE1_RAM_C, m_obj)):
            subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", *STAGE1_CFLAGS, "-c",
                            str(src), "-o", str(obj)], check=True)
        ld_s1 = Path(td) / "s1.ld"
        ld_s1.write_text(script)
        subprocess.run([
            "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-no-pie", "-Wl,--build-id=none",
            "-Wl,--no-warn-rwx-segments", "-Wl,-T," + str(ld_s1), str(s_file), str(c_obj), str(r_obj), str(m_obj), "-o", str(elf_file)
        ], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf_file), str(bin_file)],
                       check=True)
        return checked_stage1(bin_file.read_bytes(), limit)


def build_wol(address: int) -> bytes:
    """The Wake on LAN listener (stage1_wol.c) for this place in RAM. Its first instruction is malum_wol()."""
    script = f"ENTRY(malum_wol) SECTIONS {{ . = {address:#x}; .text : {{ *(.text.boot) *(.text*) *(.rodata*) }} " \
             "/DISCARD/ : { *(.comment) *(.eh_frame*) } }"
    with tempfile.TemporaryDirectory() as td:
        if clang_tools.enabled():
            objects = clang_tools.compile_objects(Path(td), [STAGE1_WOL_C], ["-ffreestanding", *STAGE1_CFLAGS])
            return clang_tools.text_only(elflink.link(objects, script), "Wake on LAN")
        ld, elf, out = (Path(td) / f"wol.{suffix}" for suffix in ("ld", "elf", "bin"))
        ld.write_text(script)
        subprocess.run(["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", *STAGE1_CFLAGS, f"-Wl,-T,{ld}",
                        str(STAGE1_WOL_C), "-o", str(elf)], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(out)], check=True)
        return out.read_bytes()


def checked_stage1(blob: bytes, limit: int) -> bytes:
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
    ap.add_argument("--stage1-dcache", action=argparse.BooleanOptionalAction, default=True,
                    help="Enable temporary EL2 identity-mapped D-cache around Stage-1 bulk copy64 (default: on)")
    ap.add_argument("--mem-gb", type=int, default=None, choices=sorted(MEM_PROFILES),
                    help="always use 3, 7 or 15 GiB (4, 8 or 16 GB boards). Default: the size Stage-1 finds at boot, "
                         "or 7 GiB if the firmware's device tree doesn't give a clear answer")
    ap.add_argument("--trustcache", type=Path, default=None, help="Single raw or IM4P TrustCache file (default: WORK/ramdisk.trustcache.ext)")
    ap.add_argument("--trustcaches", default="", help="Comma-separated list of raw/IM4P TrustCache files to combine into a multi-module External TrustCache")
    ap.add_argument("--extra-bins", default="", help="Comma-separated list of ad-hoc signed Mach-O binaries whose CDHashes are injected into TrustCache v2 Module 0")
    ap.add_argument("--extra-cdhashes", default="", help="Comma-separated list of raw 40-hex-char SHA-256 CDHashes to inject into TrustCache v2 Module 0")
    ap.add_argument("--root-dev", default="",
                    help="BSD root device, e.g. disk0s3, or 'system' to match the APFS System-role volume")
    ap.add_argument("--console", choices=sorted(CONSOLE_UART_PA), default="rp1",
                    help="serial console: rp1 (GPIO14/15, default) or debug (J14 3-pin connector)")
    ap.add_argument("--wifi-firmware-dir", type=Path, default=None,
                    help="put this CYW43455 bin/txt/clm_blob set in the image; without it malum-install adds one")
    ap.add_argument("--allow-unpinned-wifi-firmware", action="store_true",
                    help="stage a CYW43455 set from --wifi-firmware-dir that does not match the pinned SHA-256s")
    ap.add_argument("--extra-args", default="malum_pi5=1", help="Extra XNU boot-args (default: malum_pi5=1)")
    ap.add_argument("--apple-usb-layout", type=Path, default=None,
                    help="apple_usb.json of a build_malum_kext.py --apple-usb kernelcache: add its PCIe bridge to the "
                         "device tree, and malum_usb=apple unless --extra-args sets malum_usb")
    ap.add_argument("--bt-hcd", type=Path, default=None,
                    help="put this BCM4345C0.hcd in the image; without it malum-install adds one")
    return ap


def main():
    args = build_parser().parse_args()
    if args.deploy_tftp:
        tftp = Path(os.environ.get("MALUM_TFTP_DIR", "build/tftp"))
        verify_boot_files(tftp, WORK)

    uart_pa = CONSOLE_UART_PA[args.console]
    mem_size = MEM_PROFILES[args.mem_gb or 7]
    fb_width, fb_height, fb_stride, fb_reserve = 1024, 768, 4096, FB_RESERVE
    fb_fallback_pa = PHYS_BASE + mem_size - fb_reserve
    panic_pa, managed_mem, dram_size = panic_region_layout(mem_size, fb_reserve)

    # 1. Compile vma2_el2_pi5.bin with -DTARGET_PI5 (RP1 UART0 @ 0x1c00030000 + Aff1 PSCI)
    ld_script = SRC / "malum_el2.ld"
    el2_sources = [SRC / "malum_el2.S", SRC / "malum_el2.c"]
    el2_flags = [
        "-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror", "-mcpu=cortex-a76",
        # EL2 doesn't save the kernel's FP registers, and with its MMU off an unaligned access faults.
        "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-pie", "-fno-stack-protector",
        "-DTARGET_PI5", f"-DMALUM_UART_BASE={uart_pa:#x}ULL",
        *(["-DMALUM_EL2_RAMDISK_CHECK"] if args.el2_ramdisk_check else []),
        # Rosetta 2's exec gate (docs/ROSETTA.md): on by default, MALUM_EL2_ROSETTA_AIDR=0 leaves it out.
        *(["-DMALUM_ROSETTA_AIDR"] if os.environ.get("MALUM_EL2_ROSETTA_AIDR", "1") != "0" else []),
    ]
    el2_bin = WORK / "vma2_el2_pi5.bin"
    if clang_tools.enabled():
        # EL2 doesn't save the kernel's FP registers, and with its MMU off an unaligned access faults.
        el2_flags += ["-mgeneral-regs-only", "-mstrict-align"]
        el2_bin.write_bytes(clang_tools.build(WORK / "el2", el2_sources, el2_flags, ld_script.read_text()).binary())
    else:
        el2_elf = str(WORK / "vma2_el2_pi5.elf")
        subprocess.run(["aarch64-linux-gnu-gcc", *el2_flags, "-no-pie", "-Wl,--build-id=none",
                        "-Wl,-T," + str(ld_script), *map(str, el2_sources),
                        "-o", el2_elf], check=True)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", el2_elf, str(el2_bin)], check=True)
    el2_blob = el2_bin.read_bytes()
    print(f"[PI5-M27] Built vma2_el2_pi5.bin: {len(el2_blob)} bytes")

    # 2. Patch Apple DeviceTree.vma2macosap.bin for REAL Raspberry Pi 5 (BCM2712)
    dt = DeviceTree(DT_IN.read_bytes())
    for line in dt.resolve_placeholders():
        print(f"[PI5-M27] DT placeholder {line}")

    def _macho_cdhashes(bin_path: Path) -> list:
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
        mods = [unwrap_trustcache(Path(p.strip()).read_bytes()) for p in args.trustcaches.split(",") if p.strip()]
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
            # Spare entries that an add-on's installer swaps for its own hashes (addon_slot.h).
            for i in range(32):
                cdh = b"ADDON SPARE HASH" + struct.pack(">I", i)
                by_hash[cdh] = cdh + bytes([2, 0, 0, 0])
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
        raw_tc = unwrap_trustcache(args.trustcache.read_bytes())
        tc_blob = struct.pack("<II", 1, 8) + raw_tc if (len(raw_tc) >= 4 and struct.unpack_from("<I", raw_tc, 0)[0] in (1, 2)) else raw_tc
    else:
        tc_blob = TC_IMG.read_bytes()
    assert len(tc_blob) <= (KC_PA - TC_PA), f"TrustCache too large: {len(tc_blob)}"
    kc_blob = KC_IMG.read_bytes()
    rd_sz = RD_IMG.stat().st_size if args.with_ramdisk else 0
    if INITRD_STAGE_PA + rd_sz > PANIC_NOTE_PA:
        raise SystemExit(f"The ramdisk ends above {PANIC_NOTE_PA:#x}, where the EL2 stub counts kernel panics")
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
    bank = empty_bank(nv_spec)
    dt.put("/device-tree/chosen", "nvram-proxy-data", bank)
    # macOS removes nvram-proxy-data once it has read it; the kext's NVRAM controller starts from this copy.
    dt.put("/device-tree/chosen", "malum-nvram-bank", bank)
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

    # Both radios are on by default and need firmware from outside the repo. Every image has the slot and the
    # descriptors, so malum-install can fill them later; all-zero descriptors tell the kext there is none.
    try:
        wifi_fw = load_wifi_firmware(args.wifi_firmware_dir, not args.allow_unpinned_wifi_firmware) \
            if args.wifi_firmware_dir is not None else None
        bt_fw = load_bluetooth_hcd(args.bt_hcd) if args.bt_hcd else None
    except (OSError, ValueError) as error:
        raise SystemExit(str(error)) from None
    for label, firmware in (("Wi-Fi", wifi_fw), ("Bluetooth", bt_fw)):
        print(f"[PI5-M27] {label} firmware: " + (f"{len(firmware[0])} bytes, CRC32={zlib.crc32(firmware[0]):08x}"
                                                 if firmware else "none (malum-install can add it)"))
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
    add_bt_uart_node(dt)
    add_watchdog_node(dt)
    dt.put("/device-tree/chosen", "pi5-wifi-firmware", bytes(radio_firmware.WIFI_DESC_BYTES))
    dt.put("/device-tree/chosen", "pi5-bluetooth-hcd", bytes(radio_firmware.HCD_DESC_BYTES))

    # Register display-subsystem node under /arm-io so IOMobileFramebuffer.framework's
    # getDisplayListNumber() counts the reference framebuffer.
    disp_path = "/device-tree/arm-io/disp0"
    dt.nodes[disp_path] = {
        "name": Property("name", b"disp0\x00"),
        "device_type": Property("device_type", b"display-subsystem\x00"),
        "compatible": Property("compatible", b"malum,pi5-display\x00"),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(disp_path)
    dt.children[disp_path] = []
    add_v3d_node(dt)
    add_sd_card_node(dt)
    add_nvme_msi_node(dt)

    # BCM2712 MIP0 (RP1 MSI-X) interrupt controller node: 9 edge-triggered GIC-400 SPIs
    # starting at INTID 160 (SPI 128). 0 to 5 are the 40-pin header's, 6 is Ethernet's,
    # 7 is xHCI0's (RP1 line 31), 8 is xHCI1's (RP1 line 36). Ported from Pectin (github.com/Cosmo/pectin, 60541f9).
    gic_phandle = dt.nodes["/device-tree/arm-io/gic"]["AAPL,phandle"].value
    rp1_msi_path = "/device-tree/arm-io/rp1-msi"
    dt.nodes[rp1_msi_path] = {
        "name": Property("name", b"rp1-msi\x00"),
        "compatible": Property("compatible", b"brcm,bcm2712-mip\x00"),
        "reg": Property("reg", struct.pack("<QQ", 0x130000, 0xc0)),
        "interrupt-parent": Property("interrupt-parent", gic_phandle),
        "interrupts": Property("interrupts", struct.pack("<18I", *(x for n in range(160, 169) for x in (n, 0)))),
    }
    dt.children.setdefault("/device-tree/arm-io", []).append(rp1_msi_path)
    dt.children[rp1_msi_path] = []

    # Stage-1 records the firmware FDT passed in x0 here: <u64 pa, u64 totalsize>, both 0 if
    # x0 held no valid FDT. Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo.
    dt.put("/device-tree/chosen", "firmware-fdt", bytes(16))
    # What stage1_ram.c found: <u32 result, u32 board revision, u64 end of the RAM found>. All 0: --mem-gb was given.
    # Result 1: size changed, 2: the packed size was right, 16 and up: packed size kept (reasons in stage1_ram.c).
    dt.put("/device-tree/chosen", "malum-ram", bytes(16))
    if args.apple_usb_layout:
        dt = add_apple_usb(dt, args.apple_usb_layout)  # before the offsets below are taken
    dt_blob, dt_offs = dt.serialize_indexed()
    off_fdt, fdt_len = dt_offs["/device-tree/chosen/firmware-fdt"]
    if off_fdt % 4 or fdt_len != 16 or dt_blob[off_fdt : off_fdt + fdt_len] != bytes(16):
        raise ValueError("Invalid /chosen/firmware-fdt reservation in DeviceTree")
    off_seed, seed_len = dt_offs["/device-tree/chosen/random-seed"]
    if off_seed % 4 or not seed_len:
        raise ValueError("Invalid /chosen/random-seed in DeviceTree")
    radio_descs = [dt_offs["/device-tree/chosen/" + n] for n in ("pi5-wifi-firmware", "pi5-bluetooth-hcd")]
    if [size for _, size in radio_descs] != [radio_firmware.WIFI_DESC_BYTES, radio_firmware.HCD_DESC_BYTES]:
        raise ValueError("Invalid radio firmware descriptors in DeviceTree")
    ram_offs = [off_fdt, *(dt_offs["/device-tree/" + n][0] for n in (
        "chosen/dram-size", "memory/reg", "pram/reg", "chosen/memory-map/Framebuffer", "chosen/malum-ram"))]
    if any(off % 4 for off in ram_offs):
        raise ValueError("Invalid RAM size properties in DeviceTree")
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
    # -engineering_sample_hide_status: stock XNU then reports hw.engineering_sample = 0 instead of 1 (the
    # vma2 /chosen says certificate-production-status 0). Only that sysctl reads it; Geekbench Browser
    # drops results from machines that report 1.
    # debug: without DB_NMI (0x4). With it, and SIP off, XNU stays in a panic until the power goes.
    parts = ["debug=0x14a", "serial=3", "-v", "-noprogressonce", "keepsyms=1", "-vm_compressor_wk_sw",
             "-engineering_sample_hide_status"]
    if args.cpus != 4:
        parts.append(f"cpus={args.cpus}")
    if args.extra_args and re.search(r"\bravyn_\w+=", args.extra_args):  # pre-rename boot-args
        args.extra_args = re.sub(r"\bravyn_(?=\w+=)", "malum_", args.extra_args)  # pre-rename boot-args
        print(f"[PI5-M27] boot-args are called malum_* now, using: {args.extra_args}")
    if args.extra_args:
        parts.append(args.extra_args.strip())
    if args.apple_usb_layout and "malum_usb=" not in (args.extra_args or ""):
        parts.append("malum_usb=apple")
    if "malum_native_irq=" not in (args.extra_args or ""):
        parts.append(NATIVE_IRQ_ARG.decode())  # EL2 reads it; BOOT/cmdline.txt can turn it into 0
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
    wol_off = kc_off + align64(len(kc_blob))
    wol_blob = build_wol(STAGE_ADDR + wol_off)
    radio_off = wol_off + align64(len(wol_blob)) + radio_firmware.HEADER_BYTES
    total_sz = radio_off + radio_firmware.SLOT_BYTES
    assert STAGE_ADDR + total_sz < MBOX_BUF_PA, f"Image overlaps MBOX_BUF_PA: {hex(STAGE_ADDR + total_sz)}"
    assert STAGE_ADDR + radio_off <= WOL_RAM_PA, "the Wake on LAN listener would receive frames into itself"
    # BOOT/cmdline.txt said quiet: boot_args serial=3 -> serial=0 and '-v' -> spaces (quiet console).
    # It said malum_native_irq=0: malum_native_irq=1 -> 0, so EL2 relays interrupts.
    verbose_off = verbose_patch_offset(cmdline)
    words_asm = (
        digit_patch_asm(0, quiet_off, "quiet")
        + verbose_patch_asm(0, verbose_off, "quiet_v")
        + digit_patch_asm(1, digit_patch_offset(cmdline, NATIVE_IRQ_ARG), "relay")
    )

    ram_asm, ram_table = ram_detect_asm([
        DT_PA, BA_PA, *ram_offs, PHYS_BASE, mem_size, fb_reserve, PANIC_SIZE, top_kd + 0x1000000,
    ], stage1_sz) if args.mem_gb is None else ("", "")
    bulk_copy_asm = stage1_dcache_copy_asm(kc_off, len(kc_blob), rd_sz, enabled=args.stage1_dcache)
    dcache_helpers = stage1_dcache_helpers_asm() if args.stage1_dcache else ""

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
    mov     x15, #0                     /* malum_stage1_words() of the firmware bootargs */
    msr     daifset, #0xf
    ldr     x20, ={hex(uart_pa)}
    adr     x0, msg_banner
    bl      puts

    /* Did macOS shut down with malum_wol=1? Then this listens for a magic packet and doesn't return. */
    adr     x10, _start
    add     x0, x10, #{hex(stage1_sz)}
    mov     sp, x0
    stp     x15, x17, [sp, #-16]!
    ldr     x11, ={hex(wol_off)}
    add     x10, x10, x11
    mov     x0, x20
    blr     x10
    ldp     x15, x17, [sp], #16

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

    /* Copy the Wi-Fi and Bluetooth firmware slot -> {hex(WIFI_FW_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(radio_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(WIFI_FW_PA)}
    ldr     x2, ={hex(radio_firmware.SLOT_BYTES)}
    bl      copy64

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
    /* Which words Malum knows does /chosen/bootargs (BOOT/cmdline.txt) hold? The C reader needs a
     * stack: use the free top of this 0x2000-byte Stage-1 slot. */
    adr     x0, _start
    add     x0, x0, #{hex(stage1_sz)}
    mov     sp, x0
    mov     x0, x17
    uxtw    x1, w5
    bl      malum_stage1_words
    mov     x15, x0
    adr     x0, msg_fdt_ok
    bl      puts
    b       fdt_done
fdt_none:
    adr     x0, msg_fdt_none
    bl      puts
fdt_done:

    /* Mix the RNG200's numbers into /chosen/random-seed, which the copy above placed at
     * DT_PA. Both paths (firmware FDT or none) meet here, so the stack is set the way the
     * reader's call sets it, and x15, x17 and x20 are saved across the call. The packed
     * seed stays the floor: the mixer only XORs into it. */
    adr     x0, _start
    add     x0, x0, #{hex(stage1_sz)}
    mov     sp, x0
    sub     sp, sp, #32
    stp     x15, x17, [sp]
    str     x20, [sp, #16]
    ldr     x0, ={hex(DT_PA + off_seed)}
    ldr     x1, ={hex(seed_len)}
    bl      malum_stage1_random
    ldp     x15, x17, [sp]
    ldr     x20, [sp, #16]
    add     sp, sp, #32
    cbz     w0, seed_packed
    adr     x0, msg_seed_hw
    b       seed_said
seed_packed:
    adr     x0, msg_seed_packed
seed_said:
    bl      puts

    /* Copy boot_args -> {hex(BA_PA)} */
    adr     x10, _start
    ldr     x11, ={hex(ba_off)}
    add     x0, x10, x11
    ldr     x1, ={hex(BA_PA)}
    ldr     x2, ={hex(align64(len(ba)))}
    bl      copy64
{words_asm}{ram_asm}
{bulk_copy_asm}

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

    ldr     x0, ={hex(WIFI_FW_PA)}
    ldr     x1, ={hex(radio_firmware.RADIO_FW_LIMIT)}
fl_radio:
    dc      cvac, x0
    add     x0, x0, #64
    cmp     x0, x1
    b.lo    fl_radio

    /* Bulk copy64 ran with temporary EL2 D-cache cleaned+invalidated via dc civac before SCTLR_EL2.M|C teardown
     * (or uncached with --no-stage1-dcache); all payloads are at PoC/DRAM. Sync + invalidate I-cache before EL2. */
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
{dcache_helpers}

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
msg_seed_hw:     .asciz "[PI5-SILICON-M27] RNG200 numbers mixed into /chosen/random-seed\\r\\n"
msg_seed_packed: .asciz "[PI5-SILICON-M27] RNG200 gave no good block: /chosen/random-seed keeps the packed seed\\r\\n"
msg_fb_ok:   .asciz "[PI5-SILICON-M27] VideoCore HDMI 1024x768x32 Framebuffer Active!\\r\\n"
msg_jump:    .asciz "[PI5-SILICON-M27] Flushing caches & jumping to Pure-EL1 EL2 Stub @ 0x40080000...\\r\\n"
msg_relay:   .asciz "[PI5-SILICON-M27] cmdline.txt says malum_native_irq=0: EL2 relays interrupts\\r\\n"
msg_quiet:   .asciz "[PI5-SILICON-M27] cmdline.txt says quiet: XNU serial console off (serial=0)\\r\\n"
{ram_table}.balign 4
"""

    stage1_blob = build_stage1(asm, stage1_sz)

    out = bytearray(total_sz)
    out[0:len(stage1_blob)] = stage1_blob
    out[el2_off:el2_off + len(el2_blob)] = el2_blob
    out[tc_off:tc_off + len(tc_blob)] = tc_blob
    out[dt_off:dt_off + len(dt_blob)] = dt_blob
    out[ba_off:ba_off + len(ba)] = ba
    out[kc_off:kc_off + len(kc_blob)] = kc_blob
    out[wol_off:wol_off + len(wol_blob)] = wol_blob
    out[radio_off - radio_firmware.HEADER_BYTES:radio_off] = radio_firmware.slot_header(
        radio_off, *(dt_off + off for off, _ in radio_descs))
    out = radio_firmware.embed(out, wifi_fw, bt_fw)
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
