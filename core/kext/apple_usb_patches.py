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
LDR_W8_X19_168 = 0xB940AA68  # resolveLegacyInterrupts: reads IOPCIDevice::space
PERFORM_OPERATION = "__ZN18IOMemoryDescriptor16performOperationEjyy"
# performOperation's kIOMemoryIncoherentIOFlush/Store path: `cmp w1, #2; b.ne; dsb sy; mov w0, #0`.
PERFOP_NOOP = [0x7100083F, 0x540000A1, 0xD5033F9F, 0x52800000]
RESOLVE_LEGACY = "__ZN11IOPCIBridge23resolveLegacyInterruptsEP9IOServiceP11IOPCIDevice"
SET_DEVICE_INTERRUPTS = "__ZN41AppleVirtualPlatformPCIEInterruptResolver19setDeviceInterruptsEP9IOServicePjj"
# Up to its first write of x0 (mov w0, #8 for OSData::withCapacity) the function only uses x1..x3, so the
# start hook may call it with this == NULL. Any change here needs that re-checked by hand.
SET_DEVICE_INTERRUPTS_PROLOGUE = [
    0xD503245F, 0xD503237F, 0xD10243FF, 0xA9036FFC, 0xA90467FA, 0xA9055FF8, 0xA90657F6, 0xA9074FF4,
    0xA9087BFD, 0x910203FD, 0x528057BB, 0x72BC001B, 0x11001760, 0xB40029A1, 0xAA0203F5, 0xB4002962,
    0x7100047F, 0x54002921, 0xAA0103F4, 0x52800100,
]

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
                "malum_apple_usb_cfg_read32"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE13configWrite32E17IOPCIAddressSpacehj", (BTI_C,),
                "malum_apple_usb_cfg_write32"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE12configRead16E17IOPCIAddressSpaceh", (BTI_C,),
                "malum_apple_usb_cfg_read16"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE13configWrite16E17IOPCIAddressSpaceht", (BTI_C,),
                "malum_apple_usb_cfg_write16"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE11configRead8E17IOPCIAddressSpaceh", (BTI_C,),
                "malum_apple_usb_cfg_read8"),
    BranchPatch("__ZN24AppleVirtualPlatformPCIE12configWrite8E17IOPCIAddressSpacehh", (BTI_C,),
                "malum_apple_usb_cfg_write8"),
    BranchPatch("__ZN41AppleVirtualPlatformPCIEInterruptResolver19resolvePCIInterruptEP9IOServicejjPj", (BTI_C,),
                "malum_apple_usb_resolve_irq"),
    BranchPatch(SET_SPECIFICATION, (PACIBSP,), "malum_apple_usb_setspec_hook"),
    BranchPatch("__ZN12IODMACommand7prepareEyybb", (PACIBSP,), "malum_apple_usb_prepare_hook"),
    BranchPatch("__ZN12IODMACommand8completeEbb", (LDR_W8_X0_104,), "malum_apple_usb_complete_hook"),
    BranchPatch("__ZN15AppleUSBXHCIPCI5startEP9IOService", (BTI_C, PACIBSP), "malum_apple_usb_xhcipci_start_hook"),
    BranchPatch("__ZN12AppleUSBXHCI17interruptOccurredEP22IOInterruptEventSourcei", (BTI_C, PACIBSP),
                "malum_apple_usb_interrupt_hook"),
    # Ops 1/2 (incoherent IO flush/store) are a bare dsb on this kernel; the hook does real maintenance.
    BranchPatch(PERFORM_OPERATION, (PACIBSP,), "malum_apple_usb_perfop_hook"),
    # Virtual, so no GOT slot: AppleUSBXHCITDPool::getTD takes TRB addresses from it.
    BranchPatch("__ZN37AppleUSBHostDMABufferMemoryDescriptor18getPhysicalSegmentEyPyj", (BTI_C,),
                "malum_apple_usb_dmabuf_segment_hook"),
)

# All that a controller needs whose DMA is coherent and uses physical addresses: the PCI bridge that leads Apple's driver to it
BRIDGE_HOOKS = frozenset(f"malum_apple_usb_{name}" for name in (
    "cfg_read32", "cfg_write32", "cfg_read16", "cfg_write16", "cfg_read8", "cfg_write8", "resolve_irq", "xhcipci_start_hook"))

GOT_PATCHES = (
    GotPatch(XHCI, OUTPUT_HOST64, "malum_apple_usb_output_host64"),
    GotPatch(XHCI, GET_PHYSICAL_ADDRESS, "malum_apple_usb_get_physical_address"),
    GotPatch(XHCI, DMA_BUFFER_IN_TASK, "malum_apple_usb_dma_buffer"),
    GotPatch(XHCI_PCI, GET_PHYSICAL_ADDRESS, "malum_apple_usb_get_physical_address"),
    GotPatch(XHCI_PCI, DMA_BUFFER_IN_TASK, "malum_apple_usb_dma_buffer"),
    GotPatch(HOST_FAMILY, OUTPUT_HOST64, "malum_apple_usb_output_host64"),
)


DMB_ISH = 0xD5033BBF
DMB_SY = 0xD5033FBF

# AppleUSBXHCI orders its ring writes against the doorbell and event reads with `dmb ish`, which is
# enough on coherent Apple silicon. Here the rings are write-combine and the controller sits behind
# PCIe, outside the inner-shareable domain, so a TRB can still be in the write buffer when the
# doorbell lands (Linux uses dmb oshst for the same reason). Widen each barrier to the full system.
# (function, number of `dmb ish` in it)
BARRIER_PATCHES = (
    ("__ZN12AppleUSBXHCI12ringDoorbellEjj", 1),
    ("__ZN12AppleUSBXHCI16primaryInterruptEP22IOInterruptEventSourcei", 1),
    ("__ZN19AppleUSBXHCIRequest4linkEP14AppleUSBXHCITD", 1),
    ("__ZN19AppleUSBXHCIRequest6unlinkEv", 1),
    ("__ZN23AppleUSBXHCIInterrupter6enableEv", 1),
    ("__ZN23AppleUSBXHCICommandRing14executeCommandERKN15StandardUSBXHCI18StandardUSBXHCITRBEjj", 2),
)


def widen_barriers(kc: bytearray, syms: dict[str, int]) -> list[str]:
    starts = sorted(set(syms.values()))
    log: list[str] = []
    for name, count in BARRIER_PATCHES:
        start = syms[name]
        nxt = next((a for a in starts if a > start), start + 0x1000)
        end = min(nxt, start + 0x4000)
        sites = [va for va in range(start, end, 4) if u32(kc, va) in (DMB_ISH, DMB_SY)]
        if len(sites) != count:
            raise RuntimeError(f"{name}: expected {count} dmb ish, found {len(sites)}")
        for va in sites:
            struct.pack_into("<I", kc, va - VIRT_BASE, DMB_SY)
            log.append(f"dmb sy {va:#x}")
    return log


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


def check_pcidevice_layout(kc: bytes, resolve_legacy: int, set_device_interrupts: int) -> None:
    """The start hook reads IOPCIDevice::space at +168 and calls setDeviceInterrupts with this == NULL.

    Prove the offset from IOPCIBridge::resolveLegacyInterrupts, and that the resolver's setDeviceInterrupts
    neither saves nor reads x0 before overwriting it (it only uses the nub, vectors and count)."""
    if LDR_W8_X19_168 not in {u32(kc, resolve_legacy + i) for i in range(0, 0x80, 4)}:
        raise RuntimeError("IOPCIDevice::space is not at +168 in this kernelcache")
    words = [u32(kc, set_device_interrupts + 4 * i) for i in range(len(SET_DEVICE_INTERRUPTS_PROLOGUE))]
    if words != SET_DEVICE_INTERRUPTS_PROLOGUE:
        raise RuntimeError("setDeviceInterrupts prologue changed; re-check that it ignores this")


def check_perfop_noop(kc: bytes, perform_operation: int) -> None:
    """The performOperation hook replaces the incoherent-IO ops. Only do that while the kernel's own version
    of them is the coherent-platform no-op; a kernel that really maintains caches there needs a fresh look."""
    words = [u32(kc, perform_operation + i) for i in range(0, 0x100, 4)]
    if not any(words[i:i + len(PERFOP_NOOP)] == PERFOP_NOOP for i in range(len(words))):
        raise RuntimeError("IOMemoryDescriptor::performOperation incoherent-IO ops are no longer a bare dsb")


def apply(kc: bytearray, ref: bytes, syms: dict[str, int], set_spec: int, kext_syms: dict[str, int],
          rx_lo: int, rx_hi: int, coherent: bool = False) -> list[str]:
    """Patch kc in place. ref is the unmodified reference kernelcache, used for the layout check.

    coherent: leave out the patches for DMA addresses, cache maintenance and barriers."""
    check_iodmacommand_layout(ref, set_spec, syms["__ZN12IODMACommand7prepareEyybb"])
    check_pcidevice_layout(ref, syms[RESOLVE_LEGACY], syms[SET_DEVICE_INTERRUPTS])
    check_perfop_noop(ref, syms[PERFORM_OPERATION])
    log: list[str] = []

    for p in BRANCH_PATCHES:
        if coherent and p.hook not in BRIDGE_HOOKS:
            continue
        site = set_spec if p.target == SET_SPECIFICATION else syms[p.target]
        hook = kext_syms[p.hook]
        cur = u32(kc, site)
        prior = b_target(site, cur)
        if cur not in p.expected and not (prior is not None and rx_lo <= prior < rx_hi):
            raise RuntimeError(f"unexpected instruction {cur:#010x} at {p.target} ({site:#x})")
        struct.pack_into("<I", kc, site - VIRT_BASE, enc_b(site, hook))
        log.append(f"b  {site:#x} -> {p.hook}")
    if coherent:
        return log

    for p in GOT_PATCHES:
        want, wrapper = syms[p.imported], kext_syms[p.wrapper]
        hits = [s for s in got_slots(kc, p.bundle)
                if struct.unpack_from("<Q", kc, s - VIRT_BASE)[0] in (want, wrapper)]
        if len(hits) != 1:
            raise RuntimeError(f"{p.bundle}: expected one GOT slot for {p.imported}, found {len(hits)}")
        struct.pack_into("<Q", kc, hits[0] - VIRT_BASE, wrapper)
        log.append(f"got {hits[0]:#x} {p.bundle} -> {p.wrapper}")
    log.extend(widen_barriers(kc, syms))
    return log
