#!/usr/bin/env python3
"""Build and inject the clean-room C++20 Raspberry Pi 5 (BCM2712) hardware driver
suite (`pi5_kext`) into macOS 27.2.1 `vma2_arm64_e.img`.

Memory placement inside dead FairPlayIOKit cipher regions (zero live symbol overlap,
com.apple.filesystems.udf is untouched), plus the padding after the last kext's __DATA:
  - RO  (.rodata)       : 0xfffffe0008d00000 .. 0xfffffe0008d40000 (256 KiB max)
  - RX2 (.text_far)     : 0xfffffe0008d40000 .. 0xfffffe0008d6f000 (188 KiB max), FAR_TEXT_SOURCES
  - add-on slot         : 0xfffffe0008d6f000 .. 0xfffffe0008d7f000 ( 64 KiB), empty as built, addon_slot.h
  - RX  (.text)         : 0xfffffe0008d88000 .. 0xfffffe0008df7000 (444 KiB max)
  - RW  (.data + .bss)  : 0xfffffe000ad1e000 .. 0xfffffe000ad242f0 ( 24.73 KiB max)
  - RW2 (.bss_far)      : 0xfffffe000ae20340 .. 0xfffffe000ae24000 ( 15 KiB max), FAR_BSS_SOURCES

RX and RW cannot grow in place: com.apple.filesystems.hfs.kext starts right after both. RO and RX2 share the
kernel's executable segment, so code may run from either. RW2 is the rest of the last __DATA page; no kext owns
it. check_kernelcache_room() checks all of this against the kernelcache's own headers in every build.

RO/RX split and per-file optimisation layout adopted from Pectin by Cosmo
(github.com/Cosmo/pectin), used with permission.

Single-instruction hook in bsd_init:
  - 0xfffffe000a474e8c: `bl _IOFindBSDRoot` -> `bl malum_pi5_before_find_bsd_root`
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate"))
import clang_tools  # noqa: E402
import elflink  # noqa: E402

VIRT_BASE = 0xfffffe0007004000
KEXT_RO_VA = 0xfffffe0008d00000
KEXT_RO_MAX = 0x40000
KEXT_RX2_VA = 0xfffffe0008d40000
KEXT_RX2_MAX = 0x2f000
ADDON_SLOT_VA = 0xfffffe0008d6f000  # addon_slot.h
ADDON_SLOT_BYTES = 0x10000
EL1_SHIM_VA = 0xfffffe0008d80000  # inject_el1_shim.py SHIM_VA / SHIM_REGION
EL1_SHIM_MAX = 0x8000
KEXT_RX_VA = 0xfffffe0008d88000
# Ported from Pectin (github.com/Cosmo/pectin, 744616f6) by Cosmo; MIT license.
# EL1_SHIM_MAX stays 0x8000 in Malum (shim + fast slots use ~31.6 KiB) and RX stays 0x6f000 to match
# TRAP_KEXT_RX_MAX in malum-xlate; extend RW to the end of FairPlay dead __common (before 0xfffffe000ad242f0).
KEXT_RX_MAX = 0x6f000
KEXT_RW_VA = 0xfffffe000ad1e000
KEXT_RW_MAX = 0x62f0
KEXT_RW2_VA = 0xfffffe000ae20340  # webdav's __DATA ends at ...338; the next cache line starts here
KEXT_RW2_MAX = 0x3cc0
HOST_KEXT = "com.apple.driver.FairPlayIOKit"
HOOK_BL_VA = 0xfffffe000a474e8c
HOOK_EXPECTED_INSN = 0x940d1847  # bl 0xfffffe000a7bafa8 (_IOFindBSDRoot)
BRK_DEAD_INSN = 0xd429a980  # brk #0x4d4c
# inject_el1_shim.py replaces halt_all_cpus(reboot) with this. It never returns, and the 9 words after it are
# the rest of the original function, so there is room for a call in front of it.
HALT_PSCI = struct.pack("<7I", 0xAA0003E1, 0xD2800100, 0xF2B08000, 0x34000041, 0x91000400, 0xD4000002, 0x14000000)
MOV_X19_X0, MOV_X0_X19 = 0xAA0003F3, 0xAA1303E0


def empty_addon_slot() -> bytes:
    """struct addon_slot with no entry; the zeros replace Apple's unused code."""
    return struct.pack("<16sII", b"PI5 ADDON SLOT 1", ADDON_SLOT_BYTES, 0).ljust(ADDON_SLOT_BYTES, b"\0")


SOURCES = [
    "boot_device.cpp",
    "vc_mailbox.cpp",
    "hdmi_ddc.cpp",
    "fan_pi5.cpp",
    "cpu_report.cpp",
    "sysinfo_pi5.cpp",
    "status_bcm2712.cpp",
    "led_bcm2712.cpp",
    "rtc_bcm2712.cpp",
    "nvram_controller.cpp",
    "nvram_persist.cpp",
    "nvram_store.cpp",
    "apple_block_raw.cpp",
    "sdhci_bcm2712.cpp",
    "pcie_bcm2712.cpp",
    "nvme_bcm2712.cpp",
    "nvme_smart_uc.cpp",
    "v3d71_hw.cpp",
    "malum_v3d_service.cpp",
    "display_bcm2712.cpp",
    "hdmi_kms_bcm2712.cpp",
    "display_edid.cpp",
    "eth_registry.cpp",
    "eth_rp1_macb.cpp",
    "netdisk.cpp",
    "usb_storage_rp1.cpp",
    "xhci_rp1.cpp",
    "sdio_bcm2712.cpp",
    "wifi_bcm43455.cpp",
    "bluetooth_cyw43455.cpp",
    "wifi_sdio_bcm2712.cpp",
    "wifi_sdio_dat1.cpp",
    "cyw43455_firmware.cpp",
    "cyw43455_link.cpp",
    "wifi_native_wcl_scan.cpp",
    "wifi_native_scan_worker.cpp",
    "wifi_native_scan_events.cpp",
    "wifi_native_wcl_kernel.cpp",
    "wifi_native_wcl_join.cpp",
    "wifi_native_join_worker.cpp",
    "wifi_native_skywalk.cpp",
    "wifi_native_skywalk_radio.cpp",
    "wifi_native_wpa2.cpp",
    "wifi_native_sae.cpp",
    "wifi_native_sae_join.cpp",
    "wifi_native_registry.cpp",
    "wifi_native_boot.cpp",
    "radio_pins.cpp",
    "wifi_native.cpp",
    "pwrbtn_bcm2712.cpp",
    "smc_pi5.cpp",
    "hdmi_audio_hw.cpp",
    "hdmi_audio_engine.cpp",
    "apple_usb.cpp",
    "rp1_bus.cpp",
    "rp1_msi.cpp",
    "serial_pl011.cpp",
    "header_rp1.cpp",
    "osmetaclass_lock.cpp",
    "shutdown_pi5.cpp",
    "pcie2_diag_log.cpp",
    "freeze_probe.cpp",
    "trap_census.cpp",
    "malum_pi5_entry.cpp",
]

# Per-file optimisation policy (all units also pass -fno-unroll-loops):
# - -O2 for hot-path block I/O, Ethernet, xHCI, and SDHCI.
# - -Oz for cold, init-only, and opt-in modules.
# - -Os for the remaining active drivers (GPU, display).
SPEED_OPT_SOURCES: frozenset[str] = frozenset({
    "sdhci_bcm2712.cpp",
    "nvme_bcm2712.cpp",
    "eth_rp1_macb.cpp",
    "usb_storage_rp1.cpp",
    "xhci_rp1.cpp",
    "apple_usb.cpp",
})

COMPACT_OPT_SOURCES: frozenset[str] = frozenset({
    "vc_mailbox.cpp",
    "hdmi_ddc.cpp",
    "fan_pi5.cpp",
    "sdio_bcm2712.cpp",  # these two: malum_wifi=legacy only
    "wifi_bcm43455.cpp",
    "boot_device.cpp",
    "shutdown_pi5.cpp",
    "cpu_report.cpp",
    "sysinfo_pi5.cpp",
    "status_bcm2712.cpp",
    "led_bcm2712.cpp",
    "rtc_bcm2712.cpp",
    "nvram_controller.cpp",
    "nvram_persist.cpp",
    "nvram_store.cpp",
    "apple_block_raw.cpp",
    "pcie_bcm2712.cpp",
    "nvme_smart_uc.cpp",
    "bluetooth_cyw43455.cpp",
    "wifi_sdio_bcm2712.cpp",
    "wifi_sdio_dat1.cpp",
    "cyw43455_firmware.cpp",
    "cyw43455_link.cpp",
    "wifi_native_wcl_scan.cpp",
    "wifi_native_scan_worker.cpp",
    "wifi_native_scan_events.cpp",
    "wifi_native_wcl_kernel.cpp",
    "wifi_native_wcl_join.cpp",
    "wifi_native_join_worker.cpp",
    "wifi_native_skywalk.cpp",
    "wifi_native_skywalk_radio.cpp",
    "wifi_native_wpa2.cpp",
    "wifi_native_sae.cpp",
    "wifi_native_sae_join.cpp",
    "wifi_native_registry.cpp",
    "wifi_native_boot.cpp",
    "radio_pins.cpp",
    "wifi_native.cpp",
    "pwrbtn_bcm2712.cpp",
    "smc_pi5.cpp",
    "hdmi_audio_hw.cpp",
    "hdmi_audio_engine.cpp",
    "rp1_bus.cpp",
    "rp1_msi.cpp",
    "serial_pl011.cpp",
    "header_rp1.cpp",
    "pcie2_diag_log.cpp",
    "freeze_probe.cpp",
    "trap_census.cpp",
    "malum_pi5_entry.cpp",
    "eth_registry.cpp",
    "netdisk.cpp",
    "display_edid.cpp",
    "hdmi_kms_bcm2712.cpp",
})

# Code linked into RX2 instead of RX. Not for files with .text.malum_hooks or the trap census: the EL1 shim and
# apple_usb_patches.py only accept addresses in RX.
FAR_TEXT_SOURCES: tuple[str, ...] = (
    "sdio_bcm2712.cpp",
    "wifi_bcm43455.cpp",
    "bluetooth_cyw43455.cpp",
    "wifi_sdio_bcm2712.cpp",
    "wifi_sdio_dat1.cpp",
    "cyw43455_firmware.cpp",
    "cyw43455_link.cpp",
    "wifi_native_wcl_scan.cpp",
    "wifi_native_scan_worker.cpp",
    "wifi_native_scan_events.cpp",
    "wifi_native_wcl_kernel.cpp",
    "wifi_native_wcl_join.cpp",
    "wifi_native_join_worker.cpp",
    "wifi_native_skywalk.cpp",
    "wifi_native_skywalk_radio.cpp",
    "wifi_native_wpa2.cpp",
    "wifi_native_registry.cpp",
    "wifi_native_boot.cpp",
    "wifi_native.cpp",
)

# Zero-initialised data linked into RW2 instead of RW: the three largest users. Initialised data stays in RW.
FAR_BSS_SOURCES: tuple[str, ...] = (
    "display_bcm2712.cpp",
    "sdhci_bcm2712.cpp",
    "v3d71_hw.cpp",
)

# name, address, size, kernelcache segment it must lie in, kext whose dead body it may cover (None: unowned)
REGIONS: tuple[tuple[str, int, int, str, str | None], ...] = (
    ("RO", KEXT_RO_VA, KEXT_RO_MAX, "__TEXT_EXEC", HOST_KEXT),
    ("RX2", KEXT_RX2_VA, KEXT_RX2_MAX, "__TEXT_EXEC", HOST_KEXT),
    ("add-on slot", ADDON_SLOT_VA, ADDON_SLOT_BYTES, "__TEXT_EXEC", HOST_KEXT),
    ("EL1 shim", EL1_SHIM_VA, EL1_SHIM_MAX, "__TEXT_EXEC", HOST_KEXT),
    ("RX", KEXT_RX_VA, KEXT_RX_MAX, "__TEXT_EXEC", HOST_KEXT),
    ("RW", KEXT_RW_VA, KEXT_RW_MAX, "__DATA", HOST_KEXT),
    ("RW2", KEXT_RW2_VA, KEXT_RW2_MAX, "__DATA", None),
)


def _load_commands(kc: bytes, header: int) -> list[tuple[int, int, int]]:
    """(command, offset, size) for each load command of the Mach-O header at a file offset."""
    if struct.unpack_from("<I", kc, header)[0] != 0xfeedfacf:
        raise ValueError(f"no 64-bit Mach-O header at kernelcache offset {header:#x}")
    out = []
    pos = header + 32
    for _ in range(struct.unpack_from("<I", kc, header + 16)[0]):
        cmd, size = struct.unpack_from("<II", kc, pos)
        if size < 8:
            raise ValueError(f"bad load command size {size} at kernelcache offset {pos:#x}")
        out.append((cmd, pos, size))
        pos += size
    return out


def _segments(kc: bytes, header: int) -> list[tuple[str, int, int]]:
    """(segment name, start, end) for each LC_SEGMENT_64 of the Mach-O header at a file offset."""
    segs = []
    for cmd, pos, _ in _load_commands(kc, header):
        if cmd == 0x19:
            va, size = struct.unpack_from("<QQ", kc, pos + 24)
            segs.append((bytes(kc[pos + 8 : pos + 24]).split(b"\0")[0].decode(), va, va + size))
    return segs


def check_kernelcache_room(kc: bytes, regions: tuple[tuple[str, int, int, str, str | None], ...] = REGIONS) -> None:
    """Fail if a region overlaps another one, leaves its kernelcache segment or covers a kext it may not use."""
    ordered = sorted(regions, key=lambda r: r[1])
    for (name, va, size, _, _), (next_name, next_va, _, _, _) in zip(ordered, ordered[1:]):
        if va + size > next_va:
            raise ValueError(f"{name} ends at {va + size:#x}, inside {next_name} which starts at {next_va:#x}")

    top = {name: (lo, hi) for name, lo, hi in _segments(kc, 0)}
    owned = []
    for cmd, pos, size in _load_commands(kc, 0):
        if cmd == 0x80000035:  # LC_FILESET_ENTRY
            fileoff, name_off = struct.unpack_from("<QI", kc, pos + 16)
            kext = bytes(kc[pos + name_off : pos + size]).split(b"\0")[0].decode()
            owned += [(kext, *seg) for seg in _segments(kc, fileoff)]
    if not owned:
        raise ValueError("the kernelcache lists no kexts, cannot check the kext regions")

    for name, va, size, segment, host in regions:
        end = va + size
        lo, hi = top.get(segment, (0, 0))
        if not (lo <= va and end <= hi):
            raise ValueError(f"{name} {va:#x}..{end:#x} is not inside the kernelcache's {segment} {lo:#x}..{hi:#x}")
        inside_host = False
        for kext, seg, seg_lo, seg_hi in owned:
            if seg_lo >= end or seg_hi <= va:
                continue
            if kext != host:
                raise ValueError(f"{name} {va:#x}..{end:#x} overlaps {kext} {seg} {seg_lo:#x}..{seg_hi:#x}")
            inside_host = seg_lo <= va and end <= seg_hi
        if host and not inside_host:
            raise ValueError(f"{name} {va:#x}..{end:#x} is not inside {host}")
        if host is None:
            check_unused(kc, name, va, size)


def check_unused(kc: bytes, name: str, va: int, size: int) -> None:
    """Fail if an unowned region holds anything but zeros."""
    data = bytes(kc[va - VIRT_BASE : va - VIRT_BASE + size])
    if len(data) != size or data.count(0) != size:
        raise ValueError(f"{name} {va:#x}..{va + size:#x} is not empty in this kernelcache, something else uses it")


def opt_flag_for_source(src_name: str) -> str:
    """Return the compiler optimisation flag (-O2, -Oz, or -Os) for a source file."""
    if src_name in SPEED_OPT_SOURCES:
        return "-O2"
    if src_name in COMPACT_OPT_SOURCES:
        return "-Oz"
    return "-Os"


def compile_all(commands: list[list[str]], jobs: int) -> None:
    """Run the compilers side by side. Each one's messages stay together, and the first error stops the build."""
    with ThreadPoolExecutor(max(jobs, 1)) as pool:
        running = [pool.submit(subprocess.run, c, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                   for c in commands]
        for done in as_completed(running):
            result = done.result()
            sys.stderr.write(result.stdout)
            if result.returncode:
                pool.shutdown(cancel_futures=True)
                raise SystemExit(f"[PI5-KEXT] {result.args[-3]} did not compile (exit {result.returncode})")


def enc_bl(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    if not (-(1 << 25) <= delta < (1 << 25)):
        raise ValueError(f"BL target out of range: {pc:#x} -> {target:#x}")
    return 0x94000000 | (delta & 0x3ffffff)


def enc_b(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    if not (-(1 << 25) <= delta < (1 << 25)):
        raise ValueError(f"B target out of range: {pc:#x} -> {target:#x}")
    return 0x14000000 | (delta & 0x3ffffff)


def hook_halt(kc: bytearray, hook_va: int, virt_base: int = VIRT_BASE) -> int | None:
    """Make the shim's halt_all_cpus call hook_va(reboot) before it asks PSCI for the power-off or reset.

    The original function ran the IOPlatformHaltRestartAction list at this point; the shim's does not. The PSCI
    words stay in one piece behind the call, so inject_el1_shim.py --reinject still finds them. Returns the
    function's address, or None if this kernelcache does not have the shim's version."""
    sites, pos = [], kc.find(HALT_PSCI)
    while pos >= 0:
        if pos % 4 == 0:
            sites.append(pos)
        pos = kc.find(HALT_PSCI, pos + 1)
    if not sites:
        return None
    if len(sites) != 1:
        raise RuntimeError(f"expected one patched halt_all_cpus, found {len(sites)}")
    start = sites[0]
    if start >= 12:
        w = struct.unpack_from("<3I", kc, start - 12)
        if w[0] == MOV_X19_X0 and w[1] >> 26 == 0x25 and w[2] == MOV_X0_X19:  # an earlier kext build
            start -= 12
    va = virt_base + start
    code = struct.pack("<3I", MOV_X19_X0, enc_bl(va + 4, hook_va), MOV_X0_X19) + HALT_PSCI
    kc[start:start + len(code)] = code
    return va


def validate_region_sizes(
    ro_len: int,
    ro_span: int,
    rx_len: int,
    rx_span: int,
    rw_span: int,
    ro_max: int = KEXT_RO_MAX,
    rx_max: int = KEXT_RX_MAX,
    rw_max: int = KEXT_RW_MAX,
    rx2_span: int = 0,
    rw2_span: int = 0,
) -> None:
    """Fail if a payload overflows its fixed kernelcache slot."""
    if not (0 <= ro_len <= ro_max and 0 <= ro_span <= ro_max):
        raise ValueError(f"RO overflow: len={ro_len:#x}, span={ro_span:#x} > {ro_max:#x}")
    if not (0 < rx_len <= rx_max and 0 < rx_span <= rx_max):
        raise ValueError(f"RX overflow: len={rx_len:#x}, span={rx_span:#x} > {rx_max:#x}")
    if not (0 <= rw_span <= rw_max):
        raise ValueError(f"RW overflow: span={rw_span:#x} > {rw_max:#x}")
    if not (0 <= rx2_span <= KEXT_RX2_MAX):
        raise ValueError(f"RX2 overflow: span={rx2_span:#x} > {KEXT_RX2_MAX:#x} (FAR_TEXT_SOURCES)")
    if not (0 <= rw2_span <= KEXT_RW2_MAX):
        raise ValueError(f"RW2 overflow: span={rw2_span:#x} > {KEXT_RW2_MAX:#x} (FAR_BSS_SOURCES)")


def generate_linker_script(
    kpi_ld_path: Path,
    brk_test_ro: bool = False,
    ro_va: int = KEXT_RO_VA,
    rx_va: int = KEXT_RX_VA,
    rw_va: int = KEXT_RW_VA,
) -> str:
    """Generate the ld.lld linker script placing .rodata in RO (or in RX for --brk-test-ro)."""
    far_text = " ".join(f"*/{Path(s).stem}.o" for s in FAR_TEXT_SOURCES)
    far_bss = " ".join(f"*/{Path(s).stem}.o" for s in FAR_BSS_SOURCES)
    rx2 = f"""
  . = {KEXT_RX2_VA:#x};
  .text_far : ALIGN(16) {{
{chr(10).join(f"    */{Path(s).stem}.o(.text*)" for s in FAR_TEXT_SOURCES)}
  }}
  _rx2_end = .;
  ASSERT(_rx2_end <= malum_addon_slot, "RX2 runs into the add-on slot")
"""
    rw2 = f"""
  . = {KEXT_RW2_VA:#x};
  .bss_far (NOLOAD) : ALIGN(64) {{
{chr(10).join(f"    */{Path(s).stem}.o(.bss*)" for s in FAR_BSS_SOURCES)}
  }}
  _rw2_end = .;
"""
    if brk_test_ro:
        return f"""
INCLUDE "{kpi_ld_path}"
ENTRY(malum_pi5_before_find_bsd_root)
malum_addon_slot = {ADDON_SLOT_VA:#x};
SECTIONS {{
  . = {ro_va:#x};
  _ro_end = .;

{rx2}
  . = {rx_va:#x};
  .text : ALIGN(16) {{
    *(EXCLUDE_FILE({far_text}) .text.startup*)
    KEEP(*(.text.malum_hooks))
    *(EXCLUDE_FILE({far_text}) .text*)
  }}
  .rodata : ALIGN(16) {{
    KEEP(*(.rodata.malum_msi_frame))
    *(.rodata*)
  }}
  _rx_end = .;

  . = {rw_va:#x};
  .data : ALIGN(16) {{
    KEEP(*(.data.malum_trap_abi))
    *(.data*)
  }}
  .bss : ALIGN(16) {{
    *(EXCLUDE_FILE({far_bss}) .bss*)
    *(COMMON)
  }}
  _rw_end = .;
{rw2}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) *(.ARM*) }}
}}
"""

    return f"""
INCLUDE "{kpi_ld_path}"
ENTRY(malum_pi5_before_find_bsd_root)
malum_addon_slot = {ADDON_SLOT_VA:#x};
SECTIONS {{
  . = {ro_va:#x};
  .rodata : ALIGN(16) {{
    KEEP(*(.rodata.malum_msi_frame))
    *(.rodata*)
  }}
  _ro_end = .;

{rx2}
  . = {rx_va:#x};
  .text : ALIGN(16) {{
    *(EXCLUDE_FILE({far_text}) .text.startup*)
    KEEP(*(.text.malum_hooks))
    *(EXCLUDE_FILE({far_text}) .text*)
  }}
  _rx_end = .;

  . = {rw_va:#x};
  .data : ALIGN(16) {{
    KEEP(*(.data.malum_trap_abi))
    *(.data*)
  }}
  .bss : ALIGN(16) {{
    *(EXCLUDE_FILE({far_bss}) .bss*)
    *(COMMON)
  }}
  _rw_end = .;
{rw2}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) *(.ARM*) }}
}}
"""


def inject_kext_regions(
    kc: bytearray,
    ro_bytes: bytes,
    rx_bytes: bytes,
    rw_bytes: bytes,
    rw_span: int,
    brk_test_ro: bool = False,
    virt_base: int = VIRT_BASE,
    ro_va: int = KEXT_RO_VA,
    ro_max: int = KEXT_RO_MAX,
    rx_va: int = KEXT_RX_VA,
    rx_max: int = KEXT_RX_MAX,
    rw_va: int = KEXT_RW_VA,
    rw_max: int = KEXT_RW_MAX,
    rx2_bytes: bytes = b"",
    rw2_span: int = 0,
) -> None:
    """Write the payloads into kc in place without touching any other region."""
    validate_region_sizes(
        ro_len=len(ro_bytes),
        ro_span=len(ro_bytes),
        rx_len=len(rx_bytes),
        rx_span=len(rx_bytes),
        rw_span=rw_span,
        ro_max=ro_max,
        rx_max=rx_max,
        rw_max=rw_max,
        rx2_span=len(rx2_bytes),
        rw2_span=rw2_span,
    )
    if len(rw_bytes) > rw_span:
        raise ValueError(f"RW init payload ({len(rw_bytes):#x}) exceeds rw_span ({rw_span:#x})")

    ro_off = ro_va - virt_base
    if brk_test_ro:
        brk_fill = struct.pack("<I", BRK_DEAD_INSN) * (ro_max // 4)
        kc[ro_off : ro_off + ro_max] = brk_fill
    elif ro_bytes:
        kc[ro_off : ro_off + len(ro_bytes)] = ro_bytes

    rx_off = rx_va - virt_base
    kc[rx_off : rx_off + len(rx_bytes)] = rx_bytes

    rw_off = rw_va - virt_base
    kc[rw_off : rw_off + rw_span] = b"\x00" * rw_span
    if rw_bytes:
        kc[rw_off : rw_off + len(rw_bytes)] = rw_bytes

    rx2_off = KEXT_RX2_VA - virt_base
    kc[rx2_off : rx2_off + len(rx2_bytes)] = rx2_bytes
    if rw2_span:  # .bss only: nothing to write, but the zeros must really be there
        check_unused(kc, "RW2", KEXT_RW2_VA, KEXT_RW2_MAX)


LINK_ROOTS = ("malum_hv_vmm_present_hook", "malum_halt_hook")  # called only through patched kernel code


def lld_link(build: Path, ld_path: Path, objs: list[Path], args) -> tuple[bytes, bytes, bytes, bytes, dict[str, int]]:
    """Link with ld.lld and return the RO, RX, RW and RX2 bytes and the symbols."""
    elf_name = "pi5_kext_SYNTHETIC_DO_NOT_DEPLOY.elf" if args.synthetic_kpi else "pi5_kext.elf"
    elf_path = build / elf_name
    subprocess.run(
        ["ld.lld", "-T", str(ld_path), "--gc-sections", "--icf=safe", "-z", "max-page-size=16384",
         *(x for root in LINK_ROOTS for x in ("-u", root)), *[str(o) for o in objs], "-o", str(elf_path)],
        check=True,
    )

    ro_bin = build / ("pi5_kext_ro.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_ro.bin")
    rx_bin = build / ("pi5_kext_rx.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_rx.bin")
    rw_bin = build / ("pi5_kext_rw.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_rw.bin")
    if args.brk_test_ro:
        ro_bin.unlink(missing_ok=True)
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "-j", ".text", "-j", ".rodata", str(elf_path), str(rx_bin)],
            check=True,
        )
    else:
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "-j", ".rodata", str(elf_path), str(ro_bin)],
            check=True,
        )
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "-j", ".text", str(elf_path), str(rx_bin)],
            check=True,
        )
    subprocess.run(
        ["llvm-objcopy", "-O", "binary", "-j", ".data", str(elf_path), str(rw_bin)],
        check=True,
    )

    rx2_bin = build / ("pi5_kext_rx2.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_rx2.bin")
    subprocess.run(
        ["llvm-objcopy", "-O", "binary", "-j", ".text_far", str(elf_path), str(rx2_bin)],
        check=True,
    )

    nm_out = subprocess.check_output(["llvm-nm", str(elf_path)], text=True)
    syms: dict[str, int] = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            try:
                syms[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass

    ro_bytes = b"" if args.brk_test_ro else ro_bin.read_bytes()
    rx_bytes = rx_bin.read_bytes()
    rw_bytes = rw_bin.read_bytes()
    rx2_bytes = rx2_bin.read_bytes()
    if args.synthetic_kpi:
        ro_bin.unlink(missing_ok=True)
        rx_bin.unlink(missing_ok=True)
        rw_bin.unlink(missing_ok=True)
        rx2_bin.unlink(missing_ok=True)
    return ro_bytes, rx_bytes, rw_bytes, rx2_bytes, syms


def main() -> None:
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--kc-ref", type=Path,
                    default=Path(os.environ.get("MALUM_KC_REF", "build/work/vma2_arm64.img")))
    ap.add_argument("--kc-in", type=Path,
                    default=Path(os.environ.get("MALUM_KC_IN", "build/work/vma2_arm64_e.img")))
    ap.add_argument("--kc-out", type=Path,
                    default=Path(os.environ.get("MALUM_KC_IN", "build/work/vma2_arm64_e.img")))
    ap.add_argument("--build-dir", type=Path,
                    default=Path(os.environ.get("MALUM_BUILD_DIR", "build/malum-kext")))
    ap.add_argument("--compile-only", action="store_true",
                    help="Compile and link ELF without modifying kernelcache")
    ap.add_argument("--synthetic-kpi", action="store_true",
                    help="Use synthetic KPI stubs for CI/host -Werror compile checks without Apple kernelcache")
    ap.add_argument("--apple-usb", action="store_true",
                    help="Hand the RP1 xHCI controllers to Apple's USB stack (docs/APPLE-USB-STACK.md); "
                         "the boot image also needs apple_usb_dt.py")
    ap.add_argument("--brk-test-ro", action="store_true",
                    help="Keep .rodata in RX and fill the FairPlayIOKit RO slot with BRK #0x4d4c "
                         "to prove the RO slot is dead on hardware")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="compilers to run at once")
    args = ap.parse_args()

    if args.synthetic_kpi and not args.compile_only:
        raise SystemExit(
            "ERROR: --synthetic-kpi is restricted to --compile-only verification "
            "and cannot patch or emit deployable hardware images."
        )

    unknown_opt = sorted((SPEED_OPT_SOURCES | COMPACT_OPT_SOURCES) - set(SOURCES))
    if unknown_opt:
        raise SystemExit(f"ERROR: optimisation sets contain unknown files: {unknown_opt}")
    overlap_opt = sorted(SPEED_OPT_SOURCES & COMPACT_OPT_SOURCES)
    if overlap_opt:
        raise SystemExit(f"ERROR: sources listed in both -O2 and -Oz sets: {overlap_opt}")

    own_linker = clang_tools.enabled()
    needed_tools = ("clang++",) if own_linker else ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm")
    missing_tools = [t for t in needed_tools if shutil.which(t) is None]
    if missing_tools:
        raise SystemExit(
            f"ERROR: missing required toolchain binaries in PATH: {', '.join(missing_tools)}"
        )

    build = args.build_dir
    build.mkdir(parents=True, exist_ok=True)

    # 1. Auto-generate KPI linker script and vtable slot header
    kpi_cmd = [sys.executable, str(here / "gen_vma2_kpi.py"), "--out-dir", str(build)]
    kpi_cmd += ["--synthetic"] if args.synthetic_kpi else ["--kc", str(args.kc_ref)]
    subprocess.run(kpi_cmd, check=True)

    # 2. Compile every C++20 translation unit with strict zero-warning flags and per-file opt policy
    objs: list[Path] = []
    cflags = [
        "clang++",
        "--target=aarch64-none-elf",
        "-std=c++20",
        "-ffreestanding",
        "-nostdinc++",
        # XNU reserves x18 and may clobber it across an interrupt.
        "-ffixed-x18",
        "-fno-unroll-loops",
        "-nostdlib",
        "-ffunction-sections",
        "-fdata-sections",
        "-mcpu=cortex-a76",
        "-mgeneral-regs-only",
        # Keep x29 as a valid frame pointer for XNU stack unwinding.
        "-fno-omit-frame-pointer",
        # DMA rings and buffers are ml_io_map()ped as Device memory, where misaligned accesses fault;
        # without this, clang merges byte loads (e.g. read_le16 at an odd offset) into ldurh.
        "-mstrict-align",
        "-fno-pic",
        "-fno-pie",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-stack-protector",
        "-fno-threadsafe-statics",
        "-fno-use-cxa-atexit",
        "-fno-builtin",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{here}",
        f"-I{build}",
    ]
    if os.environ.get("MALUM_BT_TEST") == "1":  # Bluetooth UART self-test at start-up, for test images
        cflags.append("-DMALUM_BT_TEST")
    commands = []
    for src_name in SOURCES:
        obj = build / (Path(src_name).stem + ".o")
        commands.append([*cflags, opt_flag_for_source(src_name), "-c", str(here / src_name), "-o", str(obj)])
        objs.append(obj)
    compile_all(commands, args.jobs)

    # 3. Link into exact FairPlayIOKit RO (.rodata), RX (.text), and RW (.data + .bss) addresses
    ld_path = build / "pi5_kext.ld"
    ld_path.write_text(generate_linker_script(build / "vma2_kpi_addrs.ld", brk_test_ro=args.brk_test_ro))

    # 4. Get the RO, RX, and RW payloads and verify symbol & size invariants
    if own_linker:
        linked = elflink.link([(str(o), o.read_bytes()) for o in objs], ld_path.read_text(), keep=LINK_ROOTS, gc=True)
        ro_bytes = b"" if args.brk_test_ro else linked.data(".rodata")
        rx_bytes = linked.binary(".text", ".rodata") if args.brk_test_ro else linked.data(".text")
        rw_bytes, rx2_bytes, syms = linked.data(".data"), linked.data(".text_far"), linked.symbols
    else:
        ro_bytes, rx_bytes, rw_bytes, rx2_bytes, syms = lld_link(build, ld_path, objs, args)

    ro_span = syms["_ro_end"] - KEXT_RO_VA
    rx_span = syms["_rx_end"] - KEXT_RX_VA
    rw_span = syms["_rw_end"] - KEXT_RW_VA
    rx2_span = syms["_rx2_end"] - KEXT_RX2_VA
    rw2_span = syms["_rw2_end"] - KEXT_RW2_VA
    entry_va = syms["malum_pi5_before_find_bsd_root"]
    # The EL1 shim reads the trap-census switch at the first word of the RW region (TRAP_ABI_VA).
    if syms["malum_trap_census_abi"] != KEXT_RW_VA:
        raise SystemExit(
            f"ERROR: malum_trap_census_abi at {syms['malum_trap_census_abi']:#x}, "
            f"the EL1 shim expects it at {KEXT_RW_VA:#x}"
        )
    vmm_hook_va = syms["malum_hv_vmm_present_hook"]

    validate_region_sizes(len(ro_bytes), ro_span, len(rx_bytes), rx_span, rw_span,
                          rx2_span=rx2_span, rw2_span=rw2_span)

    ro_free = KEXT_RO_MAX - ro_span
    rx_free = KEXT_RX_MAX - rx_span
    rw_free = KEXT_RW_MAX - rw_span
    mode_tag = " [BRK-TEST-RO]" if args.brk_test_ro else ""
    print(
        f"[PI5-KEXT] Built clean C++20 suite{mode_tag}: "
        f"RX={rx_span}B/{KEXT_RX_MAX}B (+{rx_free}B free) @ {KEXT_RX_VA:#x} | "
        f"RO={ro_span}B/{KEXT_RO_MAX}B (+{ro_free}B free) @ {KEXT_RO_VA:#x} | "
        f"RW(data+bss)={rw_span}B/{KEXT_RW_MAX}B ({len(rw_bytes)}B init, +{rw_free}B free) @ {KEXT_RW_VA:#x} | "
        f"RX2={rx2_span}B/{KEXT_RX2_MAX}B (+{KEXT_RX2_MAX - rx2_span}B free) @ {KEXT_RX2_VA:#x} | "
        f"RW2(bss)={rw2_span}B/{KEXT_RW2_MAX}B (+{KEXT_RW2_MAX - rw2_span}B free) @ {KEXT_RW2_VA:#x} | "
        f"entry={entry_va:#x}"
    )
    if args.compile_only:
        return

    # 5. Check that the regions are free, inject the payloads and patch bsd_init BL -> entry
    check_kernelcache_room(args.kc_ref.read_bytes())
    kc = bytearray(args.kc_in.read_bytes())
    inject_kext_regions(kc, ro_bytes, rx_bytes, rw_bytes, rw_span, brk_test_ro=args.brk_test_ro,
                        rx2_bytes=rx2_bytes, rw2_span=rw2_span)
    slot_off = ADDON_SLOT_VA - VIRT_BASE
    kc[slot_off : slot_off + ADDON_SLOT_BYTES] = empty_addon_slot()

    hook_off = HOOK_BL_VA - VIRT_BASE
    cur_insn = struct.unpack_from("<I", kc, hook_off)[0]
    new_insn = enc_bl(HOOK_BL_VA, entry_va)
    cur_is_kext_bl = False
    if (cur_insn & 0xfc000000) == 0x94000000:
        imm26 = cur_insn & 0x3ffffff
        if imm26 & (1 << 25):
            imm26 -= (1 << 26)
        cur_target = HOOK_BL_VA + (imm26 << 2)
        cur_is_kext_bl = (KEXT_RX_VA <= cur_target < KEXT_RX_VA + KEXT_RX_MAX)
    if cur_insn not in (HOOK_EXPECTED_INSN, new_insn) and not cur_is_kext_bl:
        raise RuntimeError(f"Unexpected instruction at {HOOK_BL_VA:#x}: {cur_insn:#010x}")
    struct.pack_into("<I", kc, hook_off, new_insn)

    import gen_vma2_kpi

    ref = args.kc_ref.read_bytes()
    kc_syms, _ = gen_vma2_kpi.load_symbols(args.kc_ref)

    # Patch sysctl_hv_vmm_present -> malum_hv_vmm_present_hook (no-op unless malum_bt=1)
    vmm_target_va = gen_vma2_kpi.find_sysctl_hv_vmm_present(ref, kc_syms)
    vmm_off = vmm_target_va - VIRT_BASE
    cur_vmm = struct.unpack_from("<I", kc, vmm_off)[0]
    new_vmm = enc_b(vmm_target_va, vmm_hook_va)
    cur_is_kext_b = False
    if (cur_vmm & 0xfc000000) == 0x14000000:
        imm26 = cur_vmm & 0x3ffffff
        if imm26 & (1 << 25):
            imm26 -= (1 << 26)
        cur_target = vmm_target_va + (imm26 << 2)
        cur_is_kext_b = KEXT_RX_VA <= cur_target < KEXT_RX_VA + KEXT_RX_MAX
    if cur_vmm not in (0xD503237F, 0xD503245F, new_vmm) and not cur_is_kext_b:
        raise RuntimeError(f"Unexpected instruction at sysctl_hv_vmm_present {vmm_target_va:#x}: {cur_vmm:#010x}")
    struct.pack_into("<I", kc, vmm_off, new_vmm)

    halt_va = hook_halt(kc, syms["malum_halt_hook"])
    print(f"[PI5-KEXT] halt hook: {f'{halt_va:#x}' if halt_va else 'none, halt_all_cpus is not the shim version'}")

    if args.apple_usb:
        import apple_usb_patches
        set_spec = gen_vma2_kpi.find_iodmacommand_set_specification(ref, kc_syms)
        for line in apple_usb_patches.apply(kc, ref, kc_syms, set_spec, syms,
                                            KEXT_RX_VA, KEXT_RX_VA + KEXT_RX_MAX):
            print(f"[PI5-KEXT] apple-usb {line}")
        layout = {"msi_frame_va": hex(syms["malum_apple_usb_msi_frame"])}
        (build / "apple_usb.json").write_text(json.dumps(layout, indent=2) + "\n")
        print(f"[PI5-KEXT] apple-usb MSI frame @ {layout['msi_frame_va']} -> {build / 'apple_usb.json'}")

    args.kc_out.write_bytes(kc)
    print(
        f"[PI5-KEXT] Injected into {args.kc_out} | hook {HOOK_BL_VA:#x} -> {entry_va:#x} | "
        f"vmm_hook {vmm_target_va:#x} -> {vmm_hook_va:#x}"
    )


if __name__ == "__main__":
    main()
