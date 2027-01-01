# SPDX-License-Identifier: MIT
"""Where everything goes in an RK3588's memory, and the Apple device tree and boot_args that say so to the kernel.

The input is DeviceTree.vma2macosap.bin of macOS 27.2.1 (26B131), which describes Apple's virtual machine. One CPU for now:
the Cortex-A55 that the boot loader runs on (MPIDR 0). Its core number is 0 for the kernel and for the GICv3, so Apple's
interrupt controller driver finds the right redistributor without a change.

The addresses of the devices are those of Linux's rk3588-base.dtsi and, for the PCIe controller, rk3588-extra.dtsi (GPL-2.0+ or
MIT, used under MIT: THIRD_PARTY_NOTICES.md). The same ones are in malum_platform.hpp, and tests/test_rk3588_boot.py compares the two.
"""
from __future__ import annotations

import os
import struct
import sys
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO / "core/kernel"))
from appledt import DeviceTree, Property  # noqa: E402
from nvram import NVRAMBootSpec, empty_bank  # noqa: E402

UART2 = (0xFEB5_0000, 0x1000)
GICD = (0xFE60_0000, 0x1_0000)
GICR = (0xFE68_0000, 0x10_0000)  # eight cores, 128 KiB each
GIC_ITS = (0xFE64_0000, 0x2_0000)
PCIE3_WINDOW = (0xF020_0000, 0xE0_0000)  # where the controller with four lanes passes 32-bit MEM accesses on
PCIE3_MEM64_WINDOW = (0x9_0000_0000, 0x4000_0000)  # 64-bit MEM window of pcie3x4 (PCI bus 0x40000000)
BAR0_BYTES = 0x1_0000  # of an NVMe drive, as much as the driver maps
ARM_IO = (0xF000_0000, 0x1000_0000)
USB_XHCI0 = (0xFC40_0000, 0x10_0000)  # usb_host1_xhci (GIC_SPI 221 -> INTID 253)
USB_XHCI1 = (0xFCD0_0000, 0x10_0000)  # usb_host2_xhci (GIC_SPI 222 -> INTID 254)
USB_PCI_WINDOW = 0x4000_0000
USB_RAM_ALIAS = 0x20_0000_0000
USB_RAM_ALIAS_SIZE = 0x10_0000_0000
USB_MSI_FRAME_SIZE = 0x1000
USB_MODES = ("apple", "apple-poll")
TIMER_HZ = 24_000_000
A55_HZ = 1_800_000_000  # only what the kernel says; the core runs as the boot loader has set it

VIRT_BASE = 0xFFFF_FE00_06F0_4000
KERNEL_ENTRY_VA = 0xFFFF_FE00_09ED_0480
PAGE = 0x4000
# The kernel's memory starts at PHYS_BASE, and the kernel in it at the same distance as VIRT_BASE has to its own address.
EL2_PA = 0x4008_0000
SCANOUT_PA = 0x4100_0000  # two 8 MiB display banks, checked by the dynamic loader
FDT_PA, FDT_MAX = 0x4200_0000, 0x10_0000  # U-Boot's device tree for our drivers, between the EL2 stub and the kernel's memory
DMA_PA = 0x4220_0000  # from here to the kernel's memory: for devices that only have 32-bit addresses
PHYS_BASE = 0x42F0_4000
TC_PA = PHYS_BASE
KC_PA = 0x4300_4000
DT_PA = 0x4820_0000
BA_PA = 0x4828_0000
RD_PA = 0x4840_0000
MEM_SIZE = 0xAC00_0000  # to 0xeef04000. The RAM below 4 GiB ends at 0xf0000000, where the devices begin
LOW_RAM_END = 0xF000_0000
HIGH_BANK_BASE = 0x1_0000_0000
HIGH_PHYS_BASE = 0x1_00F0_4000  # same (PA - VIRT_BASE) % 32 MiB == 0 alignment as PHYS_BASE
MIN_RAM_SIZE = 0x4000_0000  # 1 GiB minimum kernel window for boot-time RAM detection
RAM_HEADROOM = 0x1000_0000  # 256 MiB required above topOfKernelData
# Nodes of the virtual machine that an RK3588 has nothing for. Without a clock chip the kernel waits a minute for one and
# starts in 1970.
NOT_THERE = ("pcie", "aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx", "pl061-buttons", "pvpanic", "iosurface-mapper",
             "pl031-rtc")
BOOT_ARGS = "debug=0x14e serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw"
PREBOOT_UUID = b"D10C5F4D-49C2-499F-96A2-16C7463AC473\x00"  # of the APFS volume group on Apple's RAM disk


@dataclass(frozen=True)
class Board:
    name: str
    ram: str  # e.g. LPDDR4X
    soc: str = "RK3588"
    dynamic_ram: bool = False
    nvme: bool = False  # its kernel has the driver for an NVMe drive
    hdmi: bool = False


class LayoutError(ValueError):
    pass


def drive_address(text: str) -> int:
    """BAR0 of an NVMe drive as nvme_rk3588.cpp takes it (32-bit or 64-bit pcie3x4 CPU MMIO window)."""
    address = int(text, 0)
    in_window = any(first <= address <= first + size - BAR0_BYTES for first, size in (PCIE3_WINDOW, PCIE3_MEM64_WINDOW))
    if address % BAR0_BYTES or not in_window:
        raise ValueError(
            f"{address:#x} is not in a pcie3x4 window "
            f"({PCIE3_WINDOW[0]:#x}..{PCIE3_WINDOW[0] + PCIE3_WINDOW[1]:#x} or "
            f"{PCIE3_MEM64_WINDOW[0]:#x}..{PCIE3_MEM64_WINDOW[0] + PCIE3_MEM64_WINDOW[1]:#x}), "
            f"or not at a multiple of {BAR0_BYTES:#x}"
        )
    return address


def kernel_entry(phys_base: int = PHYS_BASE) -> int:
    return KERNEL_ENTRY_VA - VIRT_BASE + phys_base


def check_layout(ramdisk_bytes: int) -> None:
    if PHYS_BASE + MEM_SIZE > LOW_RAM_END:
        raise LayoutError(f"the kernel's memory ends at {PHYS_BASE + MEM_SIZE:#x}, after the RAM's end at {LOW_RAM_END:#x}")
    if RD_PA + ramdisk_bytes > PHYS_BASE + MEM_SIZE:
        raise LayoutError(f"the RAM disk ends at {RD_PA + ramdisk_bytes:#x}, after the kernel's memory")


def _remove(dt: DeviceTree, path: str) -> None:
    parent = path.rsplit("/", 1)[0]
    if path in dt.children.get(parent, []):
        dt.children[parent].remove(path)
        dt.nodes.pop(path, None)
        dt.children.pop(path, None)


# The kernel starts from the volume with this role, whatever its number (xnu, IOFindBSDRoot()).
FROM_SYSTEM_VOLUME = (b"<dict><key>IOProviderClass</key><string>AppleAPFSVolume</string><key>IOPropertyMatch</key>"
                      b"<dict><key>Role</key><array><string>System</string></array></dict></dict>\x00")


def add_gpu(dt: DeviceTree) -> None:
    # RK3588 TRM Part 1 pp.16,24. Absolute INTIDs, level-high, in job/MMU/GPU order.
    io = "/device-tree/arm-io"
    path = f"{io}/mali"
    parent = dt.nodes[f"{io}/gic"].get("AAPL,phandle")
    if path in dt.nodes or not parent or len(parent.value) != 4 or not any(parent.value):
        raise LayoutError("unexpected Mali node or missing GIC phandle")
    dt.nodes[path] = {"name": Property("name", b"mali\0")}
    dt.children[io].append(path)
    dt.children[path] = []
    dt.put(path, "compatible", b"malum,mali-g610\0")
    dt.put(path, "reg", struct.pack("<QQ", 0xFB00_0000 - ARM_IO[0], 0x100_0000))
    dt.put(path, "interrupt-parent", parent.value)
    dt.put(path, "interrupts", struct.pack("<6I", 124, 1, 125, 1, 126, 1))


def device_tree_indexed(stock: bytes, board: Board, trustcache_bytes: int, ramdisk_bytes: int = 0,
                        from_drive: bool = False, apple_usb_frame_va: int | None = None,
                        *, gpu: bool = False) -> tuple[bytes, dict[str, int]]:
    dt = DeviceTree(stock)
    dt.resolve_placeholders()
    chosen = "/device-tree/chosen"
    dt.set_u32("/device-tree", "clock-frequency", TIMER_HZ)
    dt.set("/device-tree", "platform-name", b"vma2macos\x00")
    dt.put_u64(chosen, "dram-base", PHYS_BASE)
    dt.put_u64(chosen, "dram-size", MEM_SIZE)
    dt.put(chosen, "dram-type", board.ram.encode() + b"\x00")
    dt.put(chosen, "random-seed", os.urandom(256))
    dt.put(chosen, "protected-data-access", bytes(4))
    dt.put(chosen, "sepfw-load-at-boot", bytes(4))
    # Neither a Secure Enclave nor iBoot's own partition. These have to be absent; 0 is not enough.
    for node, name in (("defaults", "has-xart"), ("defaults", "force-sep-nonce"), ("filesystems-props", "isc_size")):
        dt.nodes.get(f"/device-tree/{node}", {}).pop(name, None)
    bank = 0x4000
    dt.put(chosen, "nvram-proxy-data",
           empty_bank(NVRAMBootSpec(format="chrp-v2", bank_size=bank, bank_count=1, common_end=0x2000)))
    for name, value in (("nvram-bank-size", bank), ("nvram-bank-count", 1), ("nvram-current-bank", 0),
                        ("nvram-total-size", bank)):
        dt.put(chosen, name, struct.pack("<I", value))
    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, MEM_SIZE))
    dt.put(f"{chosen}/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, trustcache_bytes))
    if ramdisk_bytes:
        dt.put(chosen, "boot-ramdmg-size", struct.pack("<Q", ramdisk_bytes))
        dt.put(chosen, "boot-ramdmg-extents", struct.pack("<QQ", RD_PA, ramdisk_bytes))
        dt.put(chosen, "apfs-preboot-uuid", PREBOOT_UUID)
    if from_drive:
        dt.put(chosen, "root-matching", FROM_SYSTEM_VOLUME)

    product = "/device-tree/product"
    dt.set(product, "product-name", board.name.encode() + b"\x00")
    dt.set(product, "product-description", f"{board.name} running Project Malum".encode() + b"\x00")
    dt.put(product, "product-soc-name", f"Rockchip {board.soc}\x00".encode())

    cpu = "/device-tree/cpus/cpu0"
    for path in list(dt.children["/device-tree/cpus"]):
        if path != cpu:
            _remove(dt, path)
    dt.set(cpu, "reg", struct.pack("<I", 0))
    dt.set(cpu, "cpu-id", struct.pack("<I", 0))
    dt.set(cpu, "state", b"running\x00")
    for name, hz in (("timebase-frequency", TIMER_HZ), ("fixed-frequency", TIMER_HZ), ("clock-frequency", A55_HZ)):
        dt.set(cpu, name, struct.pack("<Q", hz))

    # The children of arm-io count from its start, which must not be 0.
    io = "/device-tree/arm-io"
    arm_io_ranges = [(0, *ARM_IO)]
    gic_regs = [(GICD[0] - ARM_IO[0], GICD[1]), (GICR[0] - ARM_IO[0], GICR[1]), (GIC_ITS[0] - ARM_IO[0], GIC_ITS[1])]
    if apple_usb_frame_va is not None:
        frame_pa = apple_usb_frame_va - VIRT_BASE + PHYS_BASE
        if frame_pa % USB_MSI_FRAME_SIZE != 0 or not (0 < frame_pa < USB_RAM_ALIAS_SIZE):
            raise LayoutError(f"invalid Apple USB MSI frame PA {frame_pa:#x} from VA {apple_usb_frame_va:#x}")
        arm_io_ranges.append((USB_RAM_ALIAS, 0, USB_RAM_ALIAS_SIZE))
        frame_armio = USB_RAM_ALIAS + frame_pa
        gic_regs[2] = (frame_armio, USB_MSI_FRAME_SIZE)
        dt.set(f"{io}/pcie", "reg", struct.pack("<QQ", frame_armio, USB_MSI_FRAME_SIZE))
        # Two separate 1-MiB bridge ranges because xHCI0 (0xfc400000) and xHCI1 (0xfcd00000) are 9 MiB apart.
        dt.set(
            f"{io}/pcie",
            "ranges",
            struct.pack("<IQQQ", 0x02000000, USB_PCI_WINDOW, USB_XHCI0[0] - ARM_IO[0], USB_XHCI0[1])
            + struct.pack(
                "<IQQQ",
                0x02000000,
                USB_PCI_WINDOW + USB_XHCI0[1],
                USB_XHCI1[0] - ARM_IO[0],
                USB_XHCI1[1],
            ),
        )
        dt.set(f"{io}/pcie", "msi-frame-index", struct.pack("<I", 2))

    dt.set(io, "ranges", b"".join(struct.pack("<QQQ", c, p, s) for c, p, s in arm_io_ranges))
    dt.set(f"{io}/uart0", "reg", struct.pack("<QQ", UART2[0] - ARM_IO[0], UART2[1]))
    dt.set(f"{io}/gic", "reg", b"".join(struct.pack("<QQ", at, size) for at, size in gic_regs))
    if board.hdmi:
        if not board.dynamic_ram:
            raise LayoutError("scanout requires the loader's RAM reservation checks")
        # IOMobileFramebuffer enumerates display-subsystem nodes. VOP is high level, GIC INTID 188
        # (RK3588 TRM Part 1 pp. 21, 25). Use the stock tree's two-cell interrupt format.
        node = f"{io}/disp0"
        dt.children[io].append(node)
        dt.children[node] = []
        dt.nodes[node] = {}
        dt.put(node, "name", b"disp0\x00")
        dt.put(node, "device_type", b"display-subsystem\x00")
        dt.put(node, "compatible", b"malum,rk3588-vop2\x00")
        dt.put(node, "reg", struct.pack("<QQ", 0xFDD9_0000 - ARM_IO[0], 0x10000))
        dt.put(node, "interrupt-parent", dt.get(f"{io}/gic", "AAPL,phandle"))
        dt.put(node, "interrupts", struct.pack("<II", 188, 1))
    for name in NOT_THERE:
        if name == "pcie" and apple_usb_frame_va is not None:
            continue
        _remove(dt, f"{io}/{name}")
    _remove(dt, "/device-tree/port-virtual-1")
    if gpu:
        if not board.dynamic_ram:
            raise LayoutError("GPU firmware requires a dynamic RAM plan")
        add_gpu(dt)
        dt.put(f"{io}/mali", "firmware-region", bytes(16))
    blob, locations = dt.serialize_indexed()
    if len(blob) > BA_PA - DT_PA:
        raise LayoutError(f"the device tree has {len(blob)} bytes and would run into boot_args")
    offsets = {
        "dram_base": locations[f"{chosen}/dram-base"][0],
        "dram_size": locations[f"{chosen}/dram-size"][0],
        "memory": locations["/device-tree/memory/reg"][0],
        "trustcache": locations[f"{chosen}/memory-map/TrustCache"][0],
        "ramdisk": locations[f"{chosen}/boot-ramdmg-extents"][0] if ramdisk_bytes else 0,
    }
    if gpu:
        offsets["gpu"] = locations[f"{io}/mali/firmware-region"][0]
    if apple_usb_frame_va is not None:
        offsets["usb_pcie"] = locations[f"{io}/pcie/reg"][0]
        offsets["usb_gic"] = locations[f"{io}/gic/reg"][0] + 32
        offsets["usb_msi_base"] = USB_RAM_ALIAS + (apple_usb_frame_va - VIRT_BASE)
    return blob, offsets


def device_tree(stock: bytes, board: Board, trustcache_bytes: int, ramdisk_bytes: int = 0,
                from_drive: bool = False, apple_usb_frame_va: int | None = None,
                *, gpu: bool = False) -> bytes:
    return device_tree_indexed(stock, board, trustcache_bytes, ramdisk_bytes, from_drive,
                               apple_usb_frame_va=apple_usb_frame_va, gpu=gpu)[0]


def boot_args(device_tree_bytes: int, ramdisk_bytes: int = 0, extra: str = "") -> bytes:
    """struct boot_args, revision 2, version 2 (xnu, pexpert/pexpert/arm64/boot.h), without a picture on the screen."""
    line = " ".join(p for p in (BOOT_ARGS, extra.strip(), "rd=disk1s1 -s" if ramdisk_bytes else "") if p).encode()
    if len(line) > 1023:
        raise LayoutError(f"{len(line)} bytes of boot-args; there is room for 1023")
    free = (RD_PA + ramdisk_bytes + 0x3F_FFFF) & ~0x3F_FFFF  # after everything that was loaded
    args = bytearray(0x1000)
    struct.pack_into("<HH", args, 0, 2, 2)
    struct.pack_into("<QQQQ", args, 8, VIRT_BASE, PHYS_BASE, MEM_SIZE, free)
    struct.pack_into("<QI", args, 0x60, VIRT_BASE + DT_PA - PHYS_BASE, device_tree_bytes)
    args[0x6C:0x6C + len(line)] = line
    struct.pack_into("<Q", args, 0x478, MEM_SIZE)
    return bytes(args)
