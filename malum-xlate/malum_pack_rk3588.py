#!/usr/bin/env python3
"""Pack macOS 27.2.1 (26B131) vma2 for bare-metal Radxa ROCK 5B (RK3588, 16 GB) boot via U-Boot booti.

Produces a standard ARM64 Linux Image (Stage-1 relocator + EL2 micro-hypervisor + optional
TrustCache, Apple DeviceTree, boot_args, and translated kernelcache), a sibling JSON build
manifest (<out>.manifest.json), and a checked U-Boot boot script (<out>.boot.cmd).

Supports --m0-probe (Stage-1 + EL2 hardware inventory without entering XNU) and explicit CPU
topologies (--cpu-set a55-1|a55-4|a76-4|all). Keeps malum_pack.py (Pi 5) untouched.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import subprocess
import tempfile
import zlib
from dataclasses import dataclass
from pathlib import Path

from appledt import DeviceTree
from nvram import NVRAMBootSpec, empty_bank
from trustcache_merge import merge_trustcaches

SRC = Path(__file__).resolve().parent
WORK = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
DT_IN = Path(os.environ.get("MALUM_DOWNLOADS_DIR", "build/downloads/macos27-27.2.1-26B131")) / (
    "DeviceTree.vma2macosap.bin"
)

# Virtual/physical alignment invariant:
#   PHYS_BASE % 0x4000 == 0 AND (PHYS_BASE & 0x01ffffff) == (VIRT_BASE & 0x01ffffff) == 0x00f04000
# External TrustCache MUST reside at TC_PA == PHYS_BASE (< segLOWEST == KC_PA); placing TrustCache
# above the kernelcache causes XNU early boot to stall right after HVC 0x8300ff01.
VIRT_BASE = 0xFFFFFE0006F04000
PHYS_BASE = 0x42F04000
KC_VIRT_BASE = 0xFFFFFE0007004000
MEM_SIZE = 0xA8000000  # Low-DRAM window ends at 0xeaf04000 (< 0xec000000 RK3588 reserved/MMIO)
PANIC_SIZE = 0x200000  # 2 MiB unmanaged /pram panic log at top of DRAM window
DRAM_CEILING = 0xEC000000
HIGH_DRAM_CEILING = 0x3FC000000  # RK3588 16 GB Bank 1 upper bound ([0x100000000..0x3fc000000))

# Reserved firmware/loader/EL2 regions (low DRAM window)
TFA_REGION = (0x00000000, 0x00200000)
UBOOT_REGION = (0x00200000, 0x08400000)
OPTEE_REGION = (0x08400000, 0x0A400000)
INITRD_STAGE_PA = 0x10000000  # Preloaded external RAMDisk (max 384 MiB -> <= 0x28000000)
UBOOT_IMAGE_PA = 0x28000000  # U-Boot loads kernel_rk3588_macos27.img here (well above OP-TEE)
EL2_STACKS_REGION = (0x4005F000, 0x4007F000)  # 8 x 16 KiB descending from 0x4007f000
EL2_PA = 0x40080000
EL2_MAX_MEM = 0x20000  # 128 KiB reserved for EL2 image + .bss
FDT_COPY_PA = 0x40100000
FDT_COPY_MAX = 0x100000  # 1 MiB private copy of firmware FDT outside XNU managed RAM
# Experimental M1 bring-up shim: 16 KiB RAM scratch page mapped to /arm-io/pl031-rtc so XNU
# bsd_init()'s waitForService("IORTC") completes without touching any RK3588 peripheral MMIO.
# Removal criterion: replace with native RK3588 I2C HYM8563 IORTC kext (M3) and pass --no-rtc.
RTC_SCRATCH_PA = 0x40200000
RTC_SCRATCH_SIZE = 0x4000
RTC_SCRATCH_BUS = 0x02000000
RTC_DEFAULT_EPOCH = 1766320000  # Deterministic seed written to RTCDR (+0x00) by Stage-1

# XNU boot payload layout (TC_PA == PHYS_BASE < KC_PA so TrustCache sits below segLOWEST)
TC_PA = PHYS_BASE
KC_PA = 0x43004000  # maps to KC_VIRT_BASE == VIRT_BASE + (KC_PA - PHYS_BASE)
DT_PA = 0x48200000
BA_PA = 0x48280000
RD_PA = 0x48400000
STAGE1_LIMIT = 0x2000

# RK3588 SoC MMIO (mainline rk3588s.dtsi)
ARM_IO_BASE = 0xFE000000
ARM_IO_SIZE = 0x01000000
GICD_PA = 0xFE600000
GICD_SIZE = 0x10000
GICR_PA = 0xFE680000
GICR_SIZE = 0x100000  # 8 x 128 KiB redistributors
GIC_ITS_PA = 0xFE620000
GIC_ITS_SIZE = 0x20000
UART2_PA = 0xFEB50000
UART2_SIZE = 0x1000
RK3588_TIMEBASE_HZ = 24_000_000

# RK3588 host DWC3 USB 3.0 controllers (verified from ROCK 5B DTB in u-boot v2025.10)
USB_XHCI0_PA = 0xFC400000  # usb_host1_xhci (USB2+USB3 Type-A, GIC_SPI 221 -> INTID 253)
USB_XHCI1_PA = 0xFCD00000  # usb_host2_xhci (USB3 Type-A, GIC_SPI 222 -> INTID 254)
USB_XHCI_BAR_SIZE = 0x100000
USB_XHCI_ARMIO_BASE = 0x10000000  # contiguous child window mapped to xHCI0 + xHCI1
USB_PCI_WINDOW = 0x40000000
USB_RAM_ALIAS = 0x20_0000_0000
USB_RAM_ALIAS_SIZE = 0x10_0000_0000
USB_MSI_FRAME_SIZE = 0x1000
USB_DMA32_POOL_REGION = (0x50000000, 0x54000000)  # 64 MiB Low-DRAM 32-bit DMA pool (--mem-gb 12)
USB_MODES = ("apple", "apple-poll")
ROOT_MATCH_SYSTEM = (
    b"<dict><key>IOProviderClass</key><string>AppleAPFSVolume</string><key>IOPropertyMatch</key>"
    b"<dict><key>Role</key><array><string>System</string></array></dict></dict>\x00"
)

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
LC_SEGMENT_64 = 0x19
PT_LOAD = 1


@dataclass(frozen=True)
class CpuTopology:
    name: str
    mpidrs: tuple[int, ...]
    boot_mpidr: int
    allowed_mask: int


@dataclass(frozen=True)
class MemoryProfile:
    gb: int
    phys_base: int
    tc_pa: int
    kc_pa: int
    dt_pa: int
    ba_pa: int
    rd_pa: int
    mem_size: int
    dram_lo: int
    dram_ceiling: int


MEM_PROFILES: dict[int, MemoryProfile] = {
    3: MemoryProfile(
        gb=3,
        phys_base=PHYS_BASE,
        tc_pa=TC_PA,
        kc_pa=KC_PA,
        dt_pa=DT_PA,
        ba_pa=BA_PA,
        rd_pa=RD_PA,
        mem_size=MEM_SIZE,
        dram_lo=0x40000000,
        dram_ceiling=DRAM_CEILING,
    ),
    # 16 GB ROCK 5B contiguous High-DRAM bank [0x100000000..0x3fc000000): ~11.91 GiB contiguous XNU RAM
    # with zero MMIO hole; Low-DRAM remains untouched for U-Boot, TF-A, EL2, FDT copy, and 32-bit DMA.
    12: MemoryProfile(
        gb=12,
        phys_base=0x100F04000,
        tc_pa=0x100F04000,
        kc_pa=0x101004000,
        dt_pa=0x106200000,
        ba_pa=0x106280000,
        rd_pa=0x106400000,
        mem_size=0x2FA000000,
        dram_lo=0x100000000,
        dram_ceiling=HIGH_DRAM_CEILING,
    ),
}


CPU_SETS: dict[str, CpuTopology] = {
    "a55-1": CpuTopology("a55-1", (0x000,), 0x000, 0x01),
    "a55-4": CpuTopology("a55-4", (0x000, 0x100, 0x200, 0x300), 0x000, 0x0F),
    "a76-4": CpuTopology("a76-4", (0x400, 0x500, 0x600, 0x700), 0x400, 0xF0),
    "all": CpuTopology("all", (0x000, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700), 0x000, 0xFF),
}


def align64(n: int) -> int:
    return (n + 63) & ~63


def crc32_ieee(data: bytes) -> int:
    """IEEE 802.3 CRC-32 matching ARMv8.2-A hardware CRC32X/CRC32B in Stage-1."""
    return zlib.crc32(data) & 0xFFFFFFFF


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def check_ramdisk_header(data: bytes) -> tuple[int, int]:
    """Identify and validate the RAMDisk header magic (GPT 'EFI PART' or raw APFS 'NXSB')."""
    if len(data) < 0x1000:
        raise ValueError(f"RAMDisk too small: {len(data)} bytes")
    if data[0x200:0x208] == b"EFI PART":
        return 0x200, struct.unpack_from("<Q", b"EFI PART", 0)[0]
    if data[0x20:0x24] == b"NXSB":
        return 0x20, struct.unpack_from("<Q", data, 0x20)[0]
    raise ValueError("RAMDisk lacks GPT ('EFI PART' @ +0x200) and APFS ('NXSB' @ +0x20) magic")


def parse_macho_vm_span(kc: bytes) -> int:
    """Return the exact VM span (max(vmaddr + vmsize) - KC_VIRT_BASE) from Mach-O LC_SEGMENT_64."""
    if len(kc) < 32:
        raise ValueError("kernelcache too small to contain Mach-O header")
    magic, cputype, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", kc, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise ValueError(f"not an arm64 Mach-O kernelcache (magic={magic:#x}, cputype={cputype:#x})")
    p = 32
    max_end = KC_VIRT_BASE
    found = False
    for _ in range(ncmds):
        if p + 8 > len(kc):
            raise ValueError("truncated Mach-O load commands")
        cmd, cmdsize = struct.unpack_from("<2I", kc, p)
        if cmdsize < 8 or p + cmdsize > len(kc):
            raise ValueError("invalid Mach-O load command size")
        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                raise ValueError("truncated LC_SEGMENT_64")
            name, vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<16s4Q", kc, p + 8)
            seg = name.rstrip(b"\0").decode("latin1")
            if vmaddr < KC_VIRT_BASE:
                raise ValueError(f"segment {seg} vmaddr {vmaddr:#x} < KC_VIRT_BASE {KC_VIRT_BASE:#x}")
            if filesize and fileoff != vmaddr - KC_VIRT_BASE:
                raise ValueError(
                    f"segment {seg} fileoff {fileoff:#x} != vmaddr - KC_VIRT_BASE {vmaddr - KC_VIRT_BASE:#x}"
                )
            if fileoff + filesize > len(kc):
                raise ValueError(f"segment {seg} exceeds kernelcache file length")
            end = vmaddr + vmsize
            if end > max_end:
                max_end = end
            found = True
        p += cmdsize
    if not found:
        raise ValueError("kernelcache contains no LC_SEGMENT_64 commands")
    return max(max_end - KC_VIRT_BASE, len(kc))


def elf_load_footprint(elf_path: Path) -> tuple[int, int]:
    """Return (memsz_span, rwx_count) across PT_LOAD segments of an AArch64 ELF."""
    data = elf_path.read_bytes()
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise ValueError(f"not a 64-bit little-endian ELF: {elf_path}")
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    lo, hi, rwx = None, 0, 0
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, p_flags, _, p_vaddr, _, _, p_memsz, _ = struct.unpack_from("<IIQQQQQQ", data, off)
        if p_type != PT_LOAD:
            continue
        if (p_flags & 7) == 7:
            rwx += 1
        if lo is None or p_vaddr < lo:
            lo = p_vaddr
        if p_vaddr + p_memsz > hi:
            hi = p_vaddr + p_memsz
    if lo is None:
        raise ValueError(f"ELF has no PT_LOAD segments: {elf_path}")
    return hi - lo, rwx


def check_phys_virt_alignment(phys_base: int = PHYS_BASE, virt_base: int = VIRT_BASE) -> None:
    """Enforce XNU's 16 KiB alignment and matching 32 MiB block-offset invariant."""
    if phys_base % 0x4000 != 0:
        raise ValueError(f"PHYS_BASE {phys_base:#x} is not 16 KiB aligned")
    if (phys_base & 0x01FFFFFF) != (virt_base & 0x01FFFFFF):
        raise ValueError(
            f"PHYS_BASE {phys_base:#x} 32 MiB offset ({phys_base & 0x01ffffff:#x}) "
            f"!= VIRT_BASE offset ({virt_base & 0x01ffffff:#x})"
        )


def validate_memory_layout(
    *,
    el2_mem_sz: int,
    img_sz: int,
    kc_vm_span: int,
    dt_sz: int,
    tc_sz: int,
    rd_sz: int,
    m0_probe: bool = False,
    use_rtc_scratch: bool = True,
    apple_usb: bool = False,
    mem: MemoryProfile | None = None,
    phys_base: int | None = None,
    mem_size: int | None = None,
) -> tuple[dict[str, tuple[int, int]], int, int, int]:
    """Validate all source, reserved, and destination physical intervals against overlaps & bounds.

    Returns (intervals, top_kd, panic_pa, managed_mem).
    """
    prof = MEM_PROFILES[3] if mem is None else mem
    pb = prof.phys_base if phys_base is None else phys_base
    msz = prof.mem_size if mem_size is None else mem_size
    check_phys_virt_alignment(pb, VIRT_BASE)
    if VIRT_BASE + (prof.kc_pa - pb) != KC_VIRT_BASE:
        raise ValueError(f"KC_PA {prof.kc_pa:#x} - PHYS_BASE {pb:#x} does not map to KC_VIRT_BASE {KC_VIRT_BASE:#x}")
    if el2_mem_sz <= 0 or el2_mem_sz > EL2_MAX_MEM:
        raise ValueError(f"EL2 image+BSS {el2_mem_sz:#x} exceeds reserved {EL2_MAX_MEM:#x}")

    dram_end = pb + msz
    if dram_end > prof.dram_ceiling:
        raise ValueError(f"DRAM window end {dram_end:#x} exceeds RK3588 safe ceiling {prof.dram_ceiling:#x}")

    panic_pa = dram_end - PANIC_SIZE
    managed_mem = msz - PANIC_SIZE
    if panic_pa % 0x4000 != 0:
        raise ValueError(f"panic_pa {panic_pa:#x} is not 16 KiB aligned")

    intervals: dict[str, tuple[int, int]] = {
        "tfa_bl31": TFA_REGION,
        "uboot_fdt": UBOOT_REGION,
        "optee_secure": OPTEE_REGION,
        "uboot_image_load": (UBOOT_IMAGE_PA, UBOOT_IMAGE_PA + align64(img_sz)),
        "el2_stacks": EL2_STACKS_REGION,
        "el2_image_bss": (EL2_PA, EL2_PA + el2_mem_sz),
        "fdt_copy": (FDT_COPY_PA, FDT_COPY_PA + FDT_COPY_MAX),
        "rk3588_reserved_mmio": (DRAM_CEILING, 0x100000000),
    }
    if rd_sz > 0:
        intervals["uboot_initrd_load"] = (INITRD_STAGE_PA, INITRD_STAGE_PA + align64(rd_sz))

    top_kd = ((prof.ba_pa + 0x10000) + 0x3FFFFF) & ~0x3FFFFF
    if not m0_probe:
        if kc_vm_span <= 0:
            raise ValueError("kernelcache VM span must be > 0")
        if dt_sz <= 0:
            raise ValueError("DeviceTree size must be > 0")
        if tc_sz <= 0:
            raise ValueError("TrustCache size must be > 0")
        top_kd = (((prof.rd_pa + rd_sz) if rd_sz else (prof.ba_pa + 0x10000)) + 0x3FFFFF) & ~0x3FFFFF
        if top_kd + 0x1000000 > panic_pa:
            raise ValueError(f"boot payloads end at {top_kd:#x}, < 16 MiB below panic_pa {panic_pa:#x}")
        intervals["kernelcache_vm"] = (prof.kc_pa, prof.kc_pa + kc_vm_span)
        intervals["apple_dt"] = (prof.dt_pa, prof.dt_pa + align64(dt_sz))
        intervals["boot_args"] = (prof.ba_pa, prof.ba_pa + 0x1000)
        intervals["trustcache"] = (prof.tc_pa, prof.tc_pa + align64(tc_sz))
        if use_rtc_scratch:
            intervals["rtc_scratch_shim"] = (RTC_SCRATCH_PA, RTC_SCRATCH_PA + RTC_SCRATCH_SIZE)
        if apple_usb and prof.gb == 12:
            intervals["usb_low_dram_dma32"] = USB_DMA32_POOL_REGION
        if rd_sz > 0:
            intervals["ramdisk_dst"] = (prof.rd_pa, prof.rd_pa + align64(rd_sz))
        intervals["xnu_free_ram"] = (top_kd, panic_pa)
        intervals["panic_region"] = (panic_pa, dram_end)

    ordered = sorted(intervals.items(), key=lambda kv: (kv[1][0], kv[1][1]))
    for name, (start, end) in ordered:
        if start >= end:
            raise ValueError(f"empty or inverted interval {name}: [{start:#x}, {end:#x})")
    for (n1, (s1, e1)), (n2, (s2, e2)) in zip(ordered, ordered[1:]):
        if e1 > s2:
            raise ValueError(f"interval overlap: {n1} [{s1:#x}, {e1:#x}) overlaps {n2} [{s2:#x}, {e2:#x})")

    return intervals, top_kd, panic_pa, managed_mem


def unwrap_trustcache(raw_tc: bytes) -> bytes:
    """Unwrap an IM4P TrustCache if needed and wrap raw v1/v2 TrustCache in the external module header."""
    if len(raw_tc) >= 8 and struct.unpack_from("<II", raw_tc, 0) == (1, 8):
        return raw_tc
    blob, _ = merge_trustcaches([raw_tc], clear_constraints=False)
    return blob


def patch_rk3588_dt(
    dt_bytes: bytes,
    *,
    topo: CpuTopology,
    tc_sz: int,
    rd_sz: int,
    managed_mem: int,
    panic_pa: int,
    mem: MemoryProfile | None = None,
    no_rtc: bool = False,
    apple_usb_frame_va: int | None = None,
    root_dev: str = "",
) -> tuple[bytes, int]:
    """Patch vma2 DeviceTree for RK3588 and return (serialized_dt, firmware_fdt_offset)."""
    prof = MEM_PROFILES[3] if mem is None else mem
    dt = DeviceTree(dt_bytes)
    dt.resolve_placeholders()

    dt.set_u32("/device-tree", "clock-frequency", RK3588_TIMEBASE_HZ)
    dt.set("/device-tree", "platform-name", b"vma2macos\x00")
    dt.put_u64("/device-tree/chosen", "dram-base", prof.phys_base)
    dt.put_u64("/device-tree/chosen", "dram-size", prof.mem_size)
    dt.put("/device-tree/chosen", "dram-type", b"LPDDR4X\x00")
    dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
    dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
    dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
    dt.put("/device-tree/chosen", "debug-ack-timeout", struct.pack("<I", 5000))

    dt.nodes.get("/device-tree/defaults", {}).pop("has-xart", None)
    dt.nodes.get("/device-tree/defaults", {}).pop("force-sep-nonce", None)
    dt.nodes.get("/device-tree/filesystems-props", {}).pop("isc_size", None)

    nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
    dt.put("/device-tree/chosen", "nvram-proxy-data", empty_bank(nv_spec))
    dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
    dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
    dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
    dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))

    dt.set("/device-tree/memory", "reg", struct.pack("<QQ", prof.phys_base, managed_mem))
    dt.set("/device-tree/pram", "reg", struct.pack("<QQ", panic_pa, PANIC_SIZE))
    dt.set("/device-tree/chosen", "embedded-panic-log-size", struct.pack("<I", PANIC_SIZE))
    dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", prof.tc_pa, tc_sz))
    if rd_sz > 0:
        dt.put("/device-tree/chosen", "boot-ramdmg-size", struct.pack("<Q", rd_sz))
        dt.put("/device-tree/chosen", "boot-ramdmg-extents", struct.pack("<QQ", prof.rd_pa, rd_sz))
        dt.put("/device-tree/chosen", "apfs-preboot-uuid", b"D10C5F4D-49C2-499F-96A2-16C7463AC473\x00")
    if root_dev == "system":
        # IOFindBSDRoot matches the APFS System-role volume regardless of iSC vs main container order.
        dt.put("/device-tree/chosen", "root-matching", ROOT_MATCH_SYSTEM)

    dt.set("/device-tree/product", "product-name", b"Radxa ROCK 5B\x00")
    dt.set("/device-tree/product", "product-description", b"Radxa ROCK 5B running Project Malum\x00")
    dt.put("/device-tree/product", "product-soc-name", b"Rockchip RK3588\x00")
    if "/device-tree/product/util" in dt.nodes:
        del dt.nodes["/device-tree/product/util"]
        if "/device-tree/product/util" in dt.children.get("/device-tree/product", []):
            dt.children["/device-tree/product"].remove("/device-tree/product/util")

    # Configure /cpus strictly from the authoritative CpuTopology table
    ncpus = len(topo.mpidrs)
    for i in range(ncpus, 32):
        p_cpu = f"/device-tree/cpus/cpu{i}"
        if p_cpu in dt.nodes:
            del dt.nodes[p_cpu]
            if p_cpu in dt.children.get("/device-tree/cpus", []):
                dt.children["/device-tree/cpus"].remove(p_cpu)
    for idx, mpidr in enumerate(topo.mpidrs):
        p_cpu = f"/device-tree/cpus/cpu{idx}"
        clk_hz = 2_400_000_000 if mpidr >= 0x400 else 1_800_000_000
        dt.set(p_cpu, "reg", struct.pack("<I", mpidr))
        dt.set(p_cpu, "cpu-id", struct.pack("<I", idx))
        dt.set(p_cpu, "clock-frequency", struct.pack("<Q", clk_hz))
        dt.set(p_cpu, "timebase-frequency", struct.pack("<Q", RK3588_TIMEBASE_HZ))
        dt.set(p_cpu, "fixed-frequency", struct.pack("<Q", RK3588_TIMEBASE_HZ))
        dt.set(p_cpu, "state", b"running\x00" if mpidr == topo.boot_mpidr else b"waiting\x00")

    # RK3588 MMIO window 0xfe000000..0xff000000 (GIC-600 + UART2), plus optional 16 KiB
    # RAM scratch window (0x40200000) backing /arm-io/pl031-rtc and optional AppleUSBXHCIPCI windows.
    arm_io_ranges: list[tuple[int, int, int]] = [(0, ARM_IO_BASE, ARM_IO_SIZE)]
    if not no_rtc:
        arm_io_ranges.append((RTC_SCRATCH_BUS, RTC_SCRATCH_PA, RTC_SCRATCH_SIZE))
        dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", RTC_SCRATCH_BUS, 0x1000))

    gic_reg2_addr = GIC_ITS_PA - ARM_IO_BASE
    gic_reg2_size = GIC_ITS_SIZE
    if apple_usb_frame_va is not None:
        frame_pa = apple_usb_frame_va - VIRT_BASE + prof.phys_base
        if frame_pa % USB_MSI_FRAME_SIZE != 0 or not (0 < frame_pa < USB_RAM_ALIAS_SIZE):
            raise ValueError(f"invalid Apple USB MSI frame PA {frame_pa:#x} from VA {apple_usb_frame_va:#x}")
        arm_io_ranges.append((USB_XHCI_ARMIO_BASE, USB_XHCI0_PA, USB_XHCI_BAR_SIZE))
        arm_io_ranges.append((USB_XHCI_ARMIO_BASE + USB_XHCI_BAR_SIZE, USB_XHCI1_PA, USB_XHCI_BAR_SIZE))
        arm_io_ranges.append((USB_RAM_ALIAS, 0, USB_RAM_ALIAS_SIZE))
        frame_armio = USB_RAM_ALIAS + frame_pa
        gic_reg2_addr = frame_armio
        gic_reg2_size = USB_MSI_FRAME_SIZE
        dt.set("/device-tree/arm-io/pcie", "reg", struct.pack("<QQ", frame_armio, USB_MSI_FRAME_SIZE))
        # Two separate 1-MiB bridge ranges are mandatory because xHCI0 (0xfc400000) and
        # xHCI1 (0xfcd00000) are 9 MiB apart in physical space: a single 2-MiB bridge window
        # translates its base once via /arm-io/ranges and aliases BAR1 onto 0xfc500000.
        dt.set(
            "/device-tree/arm-io/pcie",
            "ranges",
            struct.pack("<IQQQ", 0x02000000, USB_PCI_WINDOW, USB_XHCI_ARMIO_BASE, USB_XHCI_BAR_SIZE)
            + struct.pack(
                "<IQQQ",
                0x02000000,
                USB_PCI_WINDOW + USB_XHCI_BAR_SIZE,
                USB_XHCI_ARMIO_BASE + USB_XHCI_BAR_SIZE,
                USB_XHCI_BAR_SIZE,
            ),
        )
        dt.set("/device-tree/arm-io/pcie", "msi-frame-index", struct.pack("<I", 2))

    dt.set(
        "/device-tree/arm-io",
        "ranges",
        b"".join(struct.pack("<QQQ", c, p, s) for c, p, s in arm_io_ranges),
    )
    dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", UART2_PA - ARM_IO_BASE, UART2_SIZE))
    dt.set("/device-tree/arm-io/gic", "compatible", b"gic,vmapple1\x00ARM,gicv3\x00")
    dt.set(
        "/device-tree/arm-io/gic",
        "reg",
        struct.pack(
            "<QQQQQQ",
            GICD_PA - ARM_IO_BASE,
            GICD_SIZE,
            GICR_PA - ARM_IO_BASE,
            GICR_SIZE,
            gic_reg2_addr,
            gic_reg2_size,
        ),
    )

    drops = [
        "aes",
        "avp-ctrr",
        "avp-rtc",
        "avp-sealed-registers",
        "gfx",
        "pl061-buttons",
        "pvpanic",
        "iosurface-mapper",
    ]
    if apple_usb_frame_va is None:
        drops.append("pcie")
    if no_rtc:
        drops.append("pl031-rtc")
    for drop in drops:
        dp = f"/device-tree/arm-io/{drop}"
        if dp in dt.children.get("/device-tree/arm-io", []):
            dt.children["/device-tree/arm-io"].remove(dp)
            del dt.nodes[dp]
    if "/device-tree/port-virtual-1" in dt.children.get("/device-tree", []):
        dt.children["/device-tree"].remove("/device-tree/port-virtual-1")
        del dt.nodes["/device-tree/port-virtual-1"]

    dt.put("/device-tree/chosen", "firmware-fdt", bytes(16))
    dt_blob, dt_offs = dt.serialize_indexed()
    off_fdt, fdt_len = dt_offs["/device-tree/chosen/firmware-fdt"]
    if off_fdt % 4 or fdt_len != 16 or dt_blob[off_fdt : off_fdt + fdt_len] != bytes(16):
        raise ValueError("invalid /chosen/firmware-fdt reservation in DeviceTree")
    return dt_blob, off_fdt


def build_boot_args(
    *,
    dt_sz: int,
    managed_mem: int,
    top_kd: int,
    topo: CpuTopology,
    rd_sz: int,
    extra_args: str,
    root_dev: str = "",
    mem: MemoryProfile | None = None,
) -> bytes:
    prof = MEM_PROFILES[3] if mem is None else mem
    if root_dev and (any(c.isspace() for c in root_dev) or not all(c.isalnum() or c in "_-" for c in root_dev)):
        raise ValueError(f"invalid --root-dev value: {root_dev!r}")
    ba = bytearray(0x1000)
    struct.pack_into("<HH", ba, 0, 2, 2)
    struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, prof.phys_base, managed_mem, top_kd)
    dt_va = VIRT_BASE + (prof.dt_pa - prof.phys_base)
    struct.pack_into("<Q", ba, 0x60, dt_va)
    struct.pack_into("<I", ba, 0x68, dt_sz)

    parts = ["debug=0x14e", "serial=3", "-v", "-noprogressonce", "keepsyms=1", "-vm_compressor_wk_sw", "fips_mode=4"]
    parts.append(f"cpus={len(topo.mpidrs)}")
    if root_dev and root_dev != "system":
        parts.append(f"rd={root_dev}")
    elif not root_dev and rd_sz > 0:
        parts.append("rd=disk1s1 -s")
    if extra_args.strip():
        parts.append(extra_args.strip())
    cmdline = " ".join(parts).encode("ascii")
    if len(cmdline) > 1023:
        raise ValueError(f"boot-args too long ({len(cmdline)} > 1023)")
    ba[0x6C : 0x6C + len(cmdline)] = cmdline
    struct.pack_into("<Q", ba, 0x470, 0)
    struct.pack_into("<Q", ba, 0x478, prof.mem_size)
    return bytes(ba)


def compile_el2(
    work: Path,
    topo: CpuTopology,
    *,
    m0_probe: bool,
    mem: MemoryProfile | None = None,
) -> tuple[bytes, int]:
    """Cross-compile malum_el2.{S,c} for TARGET_RK3588 and return (raw_bin, elf_memsz)."""
    prof = MEM_PROFILES[3] if mem is None else mem
    elf = work / f"vma2_el2_rk3588_{topo.name}_{prof.gb}g{'_m0' if m0_probe else ''}.elf"
    binf = elf.with_suffix(".bin")
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    cmd = [
        "aarch64-linux-gnu-gcc",
        "-ffreestanding",
        "-nostdlib",
        "-Os",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-mcpu=cortex-a76",
        "-DTARGET_RK3588",
        "-DMALUM_UART_DW8250",
        f"-DMALUM_UART_BASE={UART2_PA:#x}ULL",
        f"-DMALUM_BOOT_MPIDR={topo.boot_mpidr:#x}ULL",
        f"-DMALUM_ALLOWED_MPIDR_MASK={topo.allowed_mask:#x}u",
        f"-DMALUM_KC_PA={prof.kc_pa:#x}ULL",
        f"-DMALUM_BA_PA={prof.ba_pa:#x}ULL",
        f"-DEL2_DRAM_LO_BOUND={prof.dram_lo:#x}ULL",
        f"-DEL2_DRAM_HI_BOUND={prof.dram_ceiling:#x}ULL",
        *(["-DMALUM_M0_PROBE_ONLY"] if m0_probe else []),
        "-Wl,-T," + str(SRC / "malum_el2.ld"),
        str(SRC / "malum_el2.S"),
        str(SRC / "malum_el2.c"),
        "-o",
        str(elf),
    ]
    subprocess.run(cmd, env=env, check=True)
    memsz, rwx = elf_load_footprint(elf)
    if rwx != 0:
        raise RuntimeError(f"EL2 ELF contains {rwx} RWX PT_LOAD segment(s)")
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binf)], env=env, check=True)
    return binf.read_bytes(), memsz


def build_stage1(
    *,
    total_sz: int,
    el2_off: int,
    el2_sz: int,
    tc_off: int,
    tc_sz: int,
    dt_off: int,
    dt_sz: int,
    off_fdt: int,
    ba_off: int,
    ba_sz: int,
    kc_off: int,
    kc_sz: int,
    rd_sz: int,
    rd_magic_off: int,
    rd_magic_u64: int,
    rd_crc32: int,
    top_kd: int,
    m0_probe: bool,
    use_rtc_scratch: bool = True,
    mem: MemoryProfile | None = None,
) -> bytes:
    """Assemble and link stage1_rk3588.S with explicit layout defines."""
    prof = MEM_PROFILES[3] if mem is None else mem
    defs = {
        "S1_TOTAL_SZ": total_sz,
        "S1_UART2_PA": UART2_PA,
        "S1_FDT_COPY_PA": FDT_COPY_PA,
        "S1_FDT_COPY_MAX": FDT_COPY_MAX,
        "S1_RTC_SCRATCH_PA": RTC_SCRATCH_PA if (use_rtc_scratch and not m0_probe) else 0,
        "S1_RTC_SCRATCH_SZ": RTC_SCRATCH_SIZE,
        "S1_RTC_EPOCH": RTC_DEFAULT_EPOCH,
        "S1_EL2_PA": EL2_PA,
        "S1_EL2_OFF": el2_off,
        "S1_EL2_COPY_SZ": align64(el2_sz),
        "S1_TC_PA": prof.tc_pa,
        "S1_TC_OFF": tc_off,
        "S1_TC_COPY_SZ": align64(tc_sz),
        "S1_DT_PA": prof.dt_pa,
        "S1_DT_OFF": dt_off,
        "S1_DT_COPY_SZ": align64(dt_sz),
        "S1_OFF_FDT": off_fdt,
        "S1_BA_PA": prof.ba_pa,
        "S1_BA_OFF": ba_off,
        "S1_BA_COPY_SZ": align64(ba_sz),
        "S1_KC_PA": prof.kc_pa,
        "S1_KC_OFF": kc_off,
        "S1_KC_COPY_SZ": align64(kc_sz),
        "S1_INITRD_STAGE_PA": INITRD_STAGE_PA,
        "S1_RD_PA": prof.rd_pa,
        "S1_RD_SZ": rd_sz,
        "S1_RD_COPY_SZ": align64(rd_sz),
        "S1_RD_MAGIC_OFF": rd_magic_off,
        "S1_RD_MAGIC_U64": rd_magic_u64,
        "S1_RD_CRC32": rd_crc32,
        "S1_PHYS_BASE": prof.phys_base,
        "S1_TOP_KD": top_kd,
        "S1_M0_PROBE": 1 if m0_probe else 0,
    }
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    with tempfile.TemporaryDirectory() as td:
        elf_file = Path(td) / "stage1_rk3588.elf"
        bin_file = Path(td) / "stage1_rk3588.bin"
        ld_file = Path(td) / "s1.ld"
        ld_file.write_text(
            "ENTRY(_start) SECTIONS { . = 0x80000; .text : { *(.text.boot) *(.text*) *(.rodata*) } "
            "/DISCARD/ : { *(.comment) *(.eh_frame*) } }"
        )
        subprocess.run(
            [
                "aarch64-linux-gnu-gcc",
                "-ffreestanding",
                "-nostdlib",
                "-march=armv8.2-a",
                *(f"-D{k}={v:#x}" for k, v in defs.items()),
                "-Wl,-T," + str(ld_file),
                str(SRC / "stage1_rk3588.S"),
                "-o",
                str(elf_file),
            ],
            env=env,
            check=True,
        )
        subprocess.run(
            ["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf_file), str(bin_file)],
            env=env,
            check=True,
        )
        blob = bin_file.read_bytes()
    if len(blob) > STAGE1_LIMIT:
        raise ValueError(f"Stage-1 blob {len(blob)} B exceeds limit {STAGE1_LIMIT:#x}")
    return blob


def render_uboot_script(
    img_name: str,
    img_sz: int,
    rd_name: str | None,
    rd_sz: int,
    *,
    init_dwc3_usb: bool = False,
    init_pcie: bool = False,
) -> str:
    lines = ["# Checked U-Boot boot script for Radxa ROCK 5B (RK3588) -- Project Malum"]
    if init_pcie:
        lines.append("pci enum")
    if init_dwc3_usb:
        # Unbind EHCI/OHCI (usb@fc800000 hangs U-Boot usb start on ROCK 5B) so `usb start`
        # brings up only DWC3 xHCI0/xHCI1 and their USB2/USBDP/CombPHY clocks and PLLs.
        lines.extend(
            [
                "unbind /usb@fc800000",
                "unbind /usb@fc840000",
                "unbind /usb@fc880000",
                "unbind /usb@fc8c0000",
                "usb start",
            ]
        )
    lines.extend(
        [
            f"if fatload mmc 1:1 {UBOOT_IMAGE_PA:#x} {img_name}; then",
            f'  if test "${{filesize}}" != "{img_sz:x}"; then',
            f'    echo "FATAL: {img_name} size mismatch (expected {img_sz:#x}, got 0x${{filesize}})"',
            "    false",
            "  fi",
            "else",
            f'  echo "FATAL: fatload {img_name} failed"',
            "  false",
            "fi",
        ]
    )
    if rd_name and rd_sz > 0:
        lines.extend(
            [
                f"if fatload mmc 1:1 {INITRD_STAGE_PA:#x} {rd_name}; then",
                f'  if test "${{filesize}}" != "{rd_sz:x}"; then',
                f'    echo "FATAL: {rd_name} size mismatch (expected {rd_sz:#x}, got 0x${{filesize}})"',
                "    false",
                "  fi",
                "else",
                f'  echo "FATAL: fatload {rd_name} failed"',
                "  false",
                "fi",
            ]
        )
    lines.append(f"booti {UBOOT_IMAGE_PA:#x} - ${{fdtcontroladdr}}")
    return "\n".join(lines) + "\n"


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--cpu-set", choices=sorted(CPU_SETS), default="a55-1", help="RK3588 CPU topology")
    ap.add_argument(
        "--mem-gb",
        type=int,
        choices=sorted(MEM_PROFILES),
        default=3,
        help="XNU contiguous DRAM window: 3 (~2.62 GiB low DRAM) or 12 (~11.91 GiB high DRAM for 16 GB ROCK 5B)",
    )
    ap.add_argument("--m0-probe", action="store_true", help="Build M0 hardware inventory image (halts before XNU)")
    ap.add_argument("--kc", type=Path, default=WORK / "vma2_arm64_e_rk3588.img", help="Translated/shimmed kernelcache")
    ap.add_argument("--dt", type=Path, default=DT_IN, help="Input Apple DeviceTree.vma2macosap.bin")
    ap.add_argument("--trustcache", type=Path, default=None, help="Single raw or IM4P TrustCache (.trustcache)")
    ap.add_argument("--trustcaches", default="", help="Comma-separated TrustCache files merged into Module 0")
    ap.add_argument("--extra-bins", default="", help="Comma-separated Mach-O binaries added to TrustCache Module 0")
    ap.add_argument("--with-ramdisk", type=Path, default=None, help="External RAMDisk file to verify & relocate")
    ap.add_argument("--build-id", default="26B131", help="Build identity recorded in manifest (e.g. 26B131)")
    ap.add_argument(
        "--no-rtc",
        action="store_true",
        help="Drop /arm-io/pl031-rtc (use once a native RK3588 IORTC kext is present; default uses RAM scratch shim)",
    )
    ap.add_argument(
        "--apple-usb-layout",
        type=Path,
        default=None,
        help="Path to rk3588_apple_usb.json from build_rk3588_kext.py to expose RK3588 DWC3 xHCI to AppleUSBXHCIPCI",
    )
    ap.add_argument("--usb-mode", choices=USB_MODES, default="apple", help="malum_usb mode (apple or apple-poll)")
    ap.add_argument("--root-dev", default="", help="BSD root device (e.g. disk2s1) or 'system' for APFS System role")
    ap.add_argument("--extra-args", default="", help="Additional XNU boot-args")
    ap.add_argument("--work-dir", type=Path, default=WORK, help="Scratch directory for EL2 compilation")
    ap.add_argument("--out", type=Path, default=WORK / "kernel_rk3588_macos27.img", help="Output ARM64 Image path")
    return ap


def main(argv: list[str] | None = None) -> None:
    args = build_parser().parse_args(argv)
    topo = CPU_SETS[args.cpu_set]
    mem = MEM_PROFILES[args.mem_gb]
    args.work_dir.mkdir(parents=True, exist_ok=True)
    args.out.parent.mkdir(parents=True, exist_ok=True)

    el2_blob, el2_memsz = compile_el2(args.work_dir, topo, m0_probe=args.m0_probe, mem=mem)
    rd_bytes = args.with_ramdisk.read_bytes() if args.with_ramdisk else b""
    rd_sz = len(rd_bytes)
    rd_magic_off, rd_magic_u64, rd_crc32 = (0, 0, 0)
    if rd_sz > 0:
        rd_magic_off, rd_magic_u64 = check_ramdisk_header(rd_bytes)
        rd_crc32 = crc32_ieee(rd_bytes)

    kc_blob = b""
    kc_vm_span = 0
    tc_blob = b""
    dt_blob = b""
    off_fdt = 0
    ba_blob = b""

    if not args.m0_probe:
        if not args.kc.is_file():
            raise SystemExit(f"kernelcache not found: {args.kc}")
        tc_paths = [Path(p.strip()) for p in args.trustcaches.split(",") if p.strip()]
        extra_bins = [Path(p.strip()) for p in args.extra_bins.split(",") if p.strip()]
        if tc_paths:
            for p in tc_paths:
                if not p.is_file():
                    raise SystemExit(f"trustcache not found: {p}")
            for bp in extra_bins:
                if not bp.is_file():
                    raise SystemExit(f"extra binary not found: {bp}")
            tc_blob, tc_entries = merge_trustcaches([p.read_bytes() for p in tc_paths], extra_bins=extra_bins)
            print(f"[RK3588] Merged {len(tc_paths)} TrustCache(s) + {len(extra_bins)} bin(s) -> {tc_entries:,} entries")
        elif args.trustcache is not None and args.trustcache.is_file():
            tc_blob = unwrap_trustcache(args.trustcache.read_bytes())
        else:
            raise SystemExit("--trustcache or --trustcaches is required for non-M0 builds")
        kc_blob = args.kc.read_bytes()
        kc_vm_span = parse_macho_vm_span(kc_blob)

        apple_usb_frame_va: int | None = None
        extra_args = args.extra_args
        if args.apple_usb_layout is not None:
            layout = json.loads(args.apple_usb_layout.read_text())
            apple_usb_frame_va = int(layout["msi_frame_va"], 0)
            extra_args = f"{extra_args} malum_usb={args.usb_mode}".strip()

        # Compute tentative panic/managed layout to populate DT, then verify all intervals strictly
        managed_mem = mem.mem_size - PANIC_SIZE
        panic_pa = mem.phys_base + mem.mem_size - PANIC_SIZE
        dt_blob, off_fdt = patch_rk3588_dt(
            args.dt.read_bytes(),
            topo=topo,
            tc_sz=len(tc_blob),
            rd_sz=rd_sz,
            managed_mem=managed_mem,
            panic_pa=panic_pa,
            mem=mem,
            no_rtc=args.no_rtc,
            apple_usb_frame_va=apple_usb_frame_va,
            root_dev=args.root_dev,
        )
        top_kd_est = (((mem.rd_pa + rd_sz) if rd_sz else (mem.ba_pa + 0x10000)) + 0x3FFFFF) & ~0x3FFFFF
        ba_blob = build_boot_args(
            dt_sz=len(dt_blob),
            managed_mem=managed_mem,
            top_kd=top_kd_est,
            topo=topo,
            rd_sz=rd_sz,
            extra_args=extra_args,
            root_dev=args.root_dev,
            mem=mem,
        )

    el2_off = STAGE1_LIMIT
    tc_off = el2_off + align64(len(el2_blob))
    dt_off = tc_off + align64(len(tc_blob))
    ba_off = dt_off + align64(len(dt_blob))
    kc_off = ba_off + align64(len(ba_blob))
    total_sz = kc_off + align64(len(kc_blob))

    intervals, top_kd, panic_pa, managed_mem = validate_memory_layout(
        el2_mem_sz=el2_memsz,
        img_sz=total_sz,
        kc_vm_span=kc_vm_span,
        dt_sz=len(dt_blob),
        tc_sz=len(tc_blob),
        rd_sz=rd_sz,
        m0_probe=args.m0_probe,
        use_rtc_scratch=not args.no_rtc,
        apple_usb=args.apple_usb_layout is not None,
        mem=mem,
    )

    stage1_blob = build_stage1(
        total_sz=total_sz,
        el2_off=el2_off,
        el2_sz=len(el2_blob),
        tc_off=tc_off,
        tc_sz=len(tc_blob),
        dt_off=dt_off,
        dt_sz=len(dt_blob),
        off_fdt=off_fdt,
        ba_off=ba_off,
        ba_sz=len(ba_blob),
        kc_off=kc_off,
        kc_sz=len(kc_blob),
        rd_sz=rd_sz,
        rd_magic_off=rd_magic_off,
        rd_magic_u64=rd_magic_u64,
        rd_crc32=rd_crc32,
        top_kd=top_kd,
        m0_probe=args.m0_probe,
        use_rtc_scratch=not args.no_rtc,
        mem=mem,
    )

    out = bytearray(total_sz)
    out[0 : len(stage1_blob)] = stage1_blob
    out[el2_off : el2_off + len(el2_blob)] = el2_blob
    if not args.m0_probe:
        out[tc_off : tc_off + len(tc_blob)] = tc_blob
        out[dt_off : dt_off + len(dt_blob)] = dt_blob
        out[ba_off : ba_off + len(ba_blob)] = ba_blob
        out[kc_off : kc_off + len(kc_blob)] = kc_blob

    tmp_out = args.out.with_name(args.out.name + ".tmp")
    tmp_out.write_bytes(out)
    os.replace(tmp_out, args.out)

    rd_name = args.with_ramdisk.name if args.with_ramdisk else None
    uboot_cmd = render_uboot_script(
        args.out.name,
        len(out),
        rd_name,
        rd_sz,
        init_dwc3_usb=args.apple_usb_layout is not None,
        init_pcie=args.apple_usb_layout is not None,
    )
    cmd_path = args.out.with_suffix(".boot.cmd")
    cmd_path.write_text(uboot_cmd)

    manifest = {
        "target": "radxa-rock-5b-rk3588",
        "mode": "m0-probe" if args.m0_probe else "m1-xnu",
        "build_id": args.build_id,
        "uart": {"kind": "dw8250", "pa": hex(UART2_PA), "baud": 1500000},
        "cpu_set": {
            "name": topo.name,
            "mpidrs": [hex(m) for m in topo.mpidrs],
            "boot_mpidr": hex(topo.boot_mpidr),
            "allowed_mask": hex(topo.allowed_mask),
        },
        "rtc_mode": "dropped" if args.no_rtc else "ram-scratch-pl031-shim",
        "apple_usb": (
            {"mode": args.usb_mode, "xhci0_pa": hex(USB_XHCI0_PA), "xhci1_pa": hex(USB_XHCI1_PA)}
            if args.apple_usb_layout is not None
            else None
        ),
        "memory": {
            "profile_gb": mem.gb,
            "phys_base": hex(mem.phys_base),
            "mem_size": hex(mem.mem_size),
            "managed_mem": hex(managed_mem),
            "dram_ceiling": hex(mem.dram_ceiling),
        },
        "output": {"path": args.out.name, "size": len(out), "sha256": sha256_bytes(bytes(out))},
        "components": {
            "stage1": {"size": len(stage1_blob), "sha256": sha256_bytes(stage1_blob)},
            "el2": {"size": len(el2_blob), "memsz": el2_memsz, "sha256": sha256_bytes(el2_blob)},
            **({} if args.m0_probe else {
                "kernelcache": {"size": len(kc_blob), "vm_span": kc_vm_span, "sha256": sha256_bytes(kc_blob)},
                "devicetree": {"size": len(dt_blob), "sha256": sha256_bytes(dt_blob)},
                "trustcache": {"size": len(tc_blob), "sha256": sha256_bytes(tc_blob)},
            }),
            **({} if rd_sz == 0 else {
                "ramdisk": {
                    "name": rd_name,
                    "size": rd_sz,
                    "sha256": sha256_bytes(rd_bytes),
                    "crc32": hex(rd_crc32),
                    "magic_offset": hex(rd_magic_off),
                }
            }),
        },
        "intervals": {k: [hex(s), hex(e)] for k, (s, e) in sorted(intervals.items(), key=lambda kv: kv[1][0])},
    }
    manifest_path = args.out.with_suffix(".manifest.json")
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n")

    print(
        f"[RK3588] Packed {args.out} ({len(out) / (1024 * 1024):.2f} MiB) | mode={manifest['mode']} | "
        f"cpu-set={topo.name} | mem={mem.gb}g ({managed_mem / (1024**3):.2f} GiB) | rd={rd_sz >> 20} MiB"
    )
    print(f"[RK3588] Manifest -> {manifest_path}")
    print(f"[RK3588] U-Boot   -> {cmd_path}")


if __name__ == "__main__":
    main()
