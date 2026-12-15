"""Kernelcache patches that hand the RP1 xHCI controllers to Apple's USB stack (docs/APPLE-USB-STACK.md).

Every site is found by symbol in the reference kernelcache and checked against the instruction or pointer it
must hold before it is rewritten. Re-applying to an already patched kernelcache is accepted.
"""

from __future__ import annotations

import struct
from dataclasses import dataclass

VIRT_BASE = 0xfffffe0007004000
LC_SEGMENT_64 = 0x19
LC_FILESET_ENTRY = 0x80000035

BTI_C = 0xD503245F
PACIBSP = 0xD503237F
LDR_W8_X0_104 = 0xB9406808  # first instruction of IODMACommand::complete (fActive)
STR_X1_X19_80 = 0xF9002A61  # setSpecification: fOutSeg = outSegFunc
LDR_X9_X0_80 = 0xF9402809  # prepare: reads fOutSeg

SET_SPECIFICATION = "IODMACommand::setSpecification"  # unnamed; resolved by gen_vma2_kpi

OUTPUT_HOST64 = "__ZN12IODMACommand12OutputHost64EPS_NS_9Segment64EPvj"
GET_PHYSICAL_ADDRESS = "__ZN18IOMemoryDescriptor18getPhysicalAddressEv"
DMA_BUFFER_IN_TASK = "__ZN37AppleUSBHostDMABufferMemoryDescriptor17inTaskWithOptionsEP4taskjmmjP8IOMapper"

XHCI = "com.apple.driver.usb.AppleUSBXHCI"
XHCI_PCI = "com.apple.driver.usb.AppleUSBXHCIPCI"
HOST_FAMILY = "com.apple.iokit.IOUSBHostFamily"


@dataclass(frozen=True)
class BranchPatch:
    target: str  # kernel symbol, or SET_SPECIFICATION
    expected: tuple[int, ...]  # accepted first instruction words
    hook: str  # kext symbol


@dataclass(frozen=True)
class GotPatch:
    bundle: str
    imported: str
    wrapper: str


BRANCH_PATCHES = (
    BranchPatch("__ZN24AppleVirtualPlatformPCIE12configRead32E17IOPCIAddressSpaceh", (BTI_C,),
                "ravyn_apple_usb_cfg_read32"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE13configWrite32E17IOPCIAddressSpacehj", (BTI_C,),
                "ravyn_apple_usb_cfg_write32"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE12configRead16E17IOPCIAddressSpaceh", (BTI_C,),
                "ravyn_apple_usb_cfg_read16"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE13configWrite16E17IOPCIAddressSpaceht", (BTI_C,),
                "ravyn_apple_usb_cfg_write16"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE11configRead8E17IOPCIAddressSpaceh", (BTI_C,),
                "ravyn_apple_usb_cfg_read8"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE12configWrite8E17IOPCIAddressSpacehh", (BTI_C,),
                "ravyn_apple_usb_cfg_write8"),
    BranchPatch("__ZN41AppleVirtualPlatformPCIEInterruptResolver19resolvePCIInterruptEP9IOServicejjPj", (BTI_C,),
                "ravyn_apple_usb_resolve_irq"),
    BranchPatch(SET_SPECIFICATION, (PACIBSP,), "ravyn_apple_usb_setspec_hook"),
    BranchPatch("__ZN12IODMACommand7prepareEyybb", (PACIBSP,), "ravyn_apple_usb_prepare_hook"),
    BranchPatch("__ZN12IODMACommand8completeEbb", (LDR_W8_X0_104,), "ravyn_apple_usb_complete_hook"),
    BranchPatch("__ZN15AppleUSBXHCIPCI5startEP9IOService", (BTI_C, PACIBSP), "ravyn_apple_usb_xhcipci_start_hook"),
)

GOT_PATCHES = (
    GotPatch(XHCI, OUTPUT_HOST64, "ravyn_apple_usb_output_host64"),
    GotPatch(XHCI, GET_PHYSICAL_ADDRESS, "ravyn_apple_usb_get_physical_address"),
    GotPatch(XHCI, DMA_BUFFER_IN_TASK, "ravyn_apple_usb_dma_buffer"),
    GotPatch(XHCI_PCI, GET_PHYSICAL_ADDRESS, "ravyn_apple_usb_get_physical_address"),
    GotPatch(XHCI_PCI, DMA_BUFFER_IN_TASK, "ravyn_apple_usb_dma_buffer"),
    GotPatch(HOST_FAMILY, OUTPUT_HOST64, "ravyn_apple_usb_output_host64"),
)


def enc_b(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    if (target - pc) & 3 or not (-(1 << 25) <= delta < (1 << 25)):
        raise ValueError(f"B target out of range: {pc:#x} -> {target:#x}")
    return 0x14000000 | (delta & 0x3FFFFFF)


def b_target(pc: int, word: int) -> int | None:
    if (word & 0xFC000000) != 0x14000000:
        return None
    imm = word & 0x3FFFFFF
    if imm & (1 << 25):
        imm -= 1 << 26
    return pc + (imm << 2)


def u32(kc: bytes | bytearray, va: int) -> int:
    return struct.unpack_from("<I", kc, va - VIRT_BASE)[0]


def got_slots(kc: bytes | bytearray, bundle: str) -> list[int]:
    """VAs of every __got/__auth_got slot of one fileset entry."""
    ncmds = struct.unpack_from("<I", kc, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", kc, off)
        if cmd == LC_FILESET_ENTRY:
            vmaddr = struct.unpack_from("<Q", kc, off + 8)[0]
            name_off = struct.unpack_from("<I", kc, off + 24)[0]
            if kc[off + name_off:off + size].split(b"\0")[0].decode() == bundle:
                return _segment_got_slots(kc, vmaddr - VIRT_BASE)
        off += size
    raise KeyError(f"fileset entry {bundle} not found")


def _segment_got_slots(kc: bytes | bytearray, header: int) -> list[int]:
    slots: list[int] = []
    ncmds = struct.unpack_from("<I", kc, header + 16)[0]
    off = header + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", kc, off)
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", kc, off + 64)[0]
            for k in range(nsects):
                sect = off + 72 + 80 * k
                name = kc[sect:sect + 16].split(b"\0")[0]
                if name in (b"__got", b"__auth_got"):
                    addr, length = struct.unpack_from("<QQ", kc, sect + 32)
                    slots.extend(range(addr, addr + length, 8))
        off += size
    return slots


def check_iodmacommand_layout(kc: bytes, set_spec: int, prepare: int) -> None:
    """The prepare/complete hooks read fOutSeg at +80; prove this kernelcache stores and reads it there."""
    spec_words = {u32(kc, set_spec + i) for i in range(0, 0x400, 4)}
    prep_words = {u32(kc, prepare + i) for i in range(0, 0x80, 4)}
    if STR_X1_X19_80 not in spec_words or LDR_X9_X0_80 not in prep_words:
        raise RuntimeError("IODMACommand::fOutSeg is not at +80 in this kernelcache")


def apply(kc: bytearray, ref: bytes, syms: dict[str, int], set_spec: int, kext_syms: dict[str, int],
          rx_lo: int, rx_hi: int) -> list[str]:
    """Patch kc in place. ref is the unmodified reference kernelcache, used for the layout check."""
    check_iodmacommand_layout(ref, set_spec, syms["__ZN12IODMACommand7prepareEyybb"])
    log: list[str] = []

    for p in BRANCH_PATCHES:
        site = set_spec if p.target == SET_SPECIFICATION else syms[p.target]
        hook = kext_syms[p.hook]
        cur = u32(kc, site)
        prior = b_target(site, cur)
        if cur not in p.expected and not (prior is not None and rx_lo <= prior < rx_hi):
            raise RuntimeError(f"unexpected instruction {cur:#010x} at {p.target} ({site:#x})")
        struct.pack_into("<I", kc, site - VIRT_BASE, enc_b(site, hook))
        log.append(f"b  {site:#x} -> {p.hook}")

    for p in GOT_PATCHES:
        want, wrapper = syms[p.imported], kext_syms[p.wrapper]
        hits = [s for s in got_slots(kc, p.bundle)
                if struct.unpack_from("<Q", kc, s - VIRT_BASE)[0] in (want, wrapper)]
        if len(hits) != 1:
            raise RuntimeError(f"{p.bundle}: expected one GOT slot for {p.imported}, found {len(hits)}")
        struct.pack_into("<Q", kc, hits[0] - VIRT_BASE, wrapper)
        log.append(f"got {hits[0]:#x} {p.bundle} -> {p.wrapper}")
    return log
