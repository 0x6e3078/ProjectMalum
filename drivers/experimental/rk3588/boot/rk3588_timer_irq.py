# SPDX-License-Identifier: MIT
"""Service the virtual timer (PPI 27) when it arrives as an IRQ on a GICv3 with security enabled.

AppleARMGICv3::initBankedInterface sets GICR_IGROUPR0 = 0x81ffffff: PPIs 25..30 in Group 0, so the
kernel expects the timer as an FIQ and handles it in sleh_fiq (ICC_IAR0_EL1, rtclock_intr, EOIR0).
That works where the GIC runs with security disabled (QEMU virt, GICD_CTLR.DS=1). On the RK3588,
TF-A leaves security enabled (DS=0): Group 0 is Secure, the Non-secure write to IGROUPR0 is ignored,
and PPI 27 stays a Group 1 IRQ. sleh_irq -> AppleARMGIC::handleInterrupt acknowledges it, finds no
IRQ handler for vector 27 and only EOIs it; the timer stays asserted and the core takes the same
interrupt again forever (seen on an Orange Pi 5 Plus: PPI 27 always pending, the core always
in the IRQ path, and the kernel's log stops after bufinit).

The patch replaces `cmp w0, #0x3ff` right after the acknowledge in handleInterrupt with a call to a
trampoline at the end of the EL1 shim's region. The last 0x400 bytes there are the place of a76_cache.S, whose code
is shorter, and inject_el1_shim.py fills the rest with NOPs. Should that code grow into the trampoline's place,
patch_image() refuses. For vector 27 the trampoline does what sleh_fiq does between its acknowledge and EOI
(cpu_data->decrementer = -1, rtclock_intr()), then returns with the vector unchanged, so the
normal path EOIs it. Every other vector, and every system where the timer arrives as an FIQ, is
untouched. Unlike the shim's hook for a GICv2 this runs after the acknowledge, so it cannot
acknowledge an interrupt that it then has to hand back.
"""
from __future__ import annotations

import struct

VIRT_BASE = 0xFFFF_FE00_0700_4000  # kernel VA of image offset 0 (rk3588_boot_data.KC_PA)
HOOK_VA = 0xFFFF_FE00_07FB_1094  # AppleARMGIC::handleInterrupt: cmp w0, #0x3ff after acknowledgeInterrupt
HOOK_ORIG = 0x710F_FC1F  # cmp w0, #0x3ff
NOP = 0xD503_201F
RTCLOCK_INTR_VA = 0xFFFF_FE00_0A0B_17E4
SLEH_FIQ_RTCLOCK_BL_VA = 0xFFFF_FE00_0A0A_81C4  # sleh_fiq: bl rtclock_intr (cross-check)
SHIM_IRQ_HOOK_VA = 0xFFFF_FE00_0A0A_7E38  # sleh_irq: b into the injected shim's last trampoline
SHIM_END_VA = 0xFFFF_FE00_08D8_8000  # end of the 32 KiB EL1 shim region (inject_el1_shim.py)
TRAMP_VA = SHIM_END_VA - 0x80
TIMER_PPI = 27


class PatchError(ValueError):
    pass


def _off(va: int) -> int:
    return va - VIRT_BASE


def _rd(image: bytes | bytearray, va: int) -> int:
    return struct.unpack_from("<I", image, _off(va))[0]


def _bl(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    if not -(1 << 25) <= delta < (1 << 25):
        raise PatchError(f"bl from {pc:#x} cannot reach {target:#x}")
    return 0x9400_0000 | (delta & 0x3FF_FFFF)


def _branch_target(pc: int, insn: int) -> int | None:
    """Target of b/bl at pc, else None."""
    if insn & 0x7C00_0000 != 0x1400_0000:
        return None
    delta = insn & 0x3FF_FFFF
    if delta & 0x200_0000:
        delta -= 1 << 26
    return pc + 4 * delta


def trampoline(va: int = TRAMP_VA) -> list[int]:
    """The trampoline's instructions; entered with w0 = vector, returns flags of `cmp w0, #0x3ff`."""
    words = [
        0x7100_001F | (TIMER_PPI << 10),  # 00 cmp  w0, #27
        0x5400_0161,                       # 04 b.ne 0x30
        0xA9BF_7BFD,                       # 08 stp  x29, x30, [sp, #-16]!
        0x9100_03FD,                       # 0c mov  x29, sp
        0xD538_D088,                       # 10 mrs  x8, tpidr_el1
        0xF940_CD08,                       # 14 ldr  x8, [x8, #408]      (cpu_data)
        0xB400_0068,                       # 18 cbz  x8, 0x24
        0x1280_0009,                       # 1c mov  w9, #-1
        0xB900_7109,                       # 20 str  w9, [x8, #112]      (decrementer, as sleh_fiq)
        0,                                 # 24 bl   rtclock_intr
        0xA8C1_7BFD,                       # 28 ldp  x29, x30, [sp], #16
        0x5280_0000 | (TIMER_PPI << 5),    # 2c mov  w0, #27
        HOOK_ORIG,                         # 30 cmp  w0, #0x3ff
        0xD65F_03C0,                       # 34 ret
    ]
    words[9] = _bl(va + 0x24, RTCLOCK_INTR_VA)
    return words


def patch_image(image: bytes) -> bytes:
    """Return image with the timer-IRQ hook; image is the translated vma2 kernel with the EL1 shim."""
    out = bytearray(image)
    if _rd(out, HOOK_VA) != HOOK_ORIG:
        raise PatchError(f"unexpected instruction {_rd(out, HOOK_VA):#010x} at {HOOK_VA:#x} "
                         "(not the expected kernel, or already patched)")
    if _branch_target(SLEH_FIQ_RTCLOCK_BL_VA, _rd(out, SLEH_FIQ_RTCLOCK_BL_VA)) != RTCLOCK_INTR_VA:
        raise PatchError(f"sleh_fiq does not call rtclock_intr at {RTCLOCK_INTR_VA:#x}")
    shim_tramp = _branch_target(SHIM_IRQ_HOOK_VA, _rd(out, SHIM_IRQ_HOOK_VA))
    if shim_tramp is None or not SHIM_END_VA - 0x8000 <= shim_tramp < SHIM_END_VA:
        raise PatchError("the EL1 shim is not injected (sleh_irq does not branch into its region)")
    words = trampoline()
    if shim_tramp + 32 > TRAMP_VA:
        raise PatchError(f"the EL1 shim reaches {shim_tramp + 32:#x}, past the trampoline at {TRAMP_VA:#x}")
    for va in range(TRAMP_VA, TRAMP_VA + 4 * len(words), 4):
        if _rd(out, va) != NOP:
            raise PatchError(f"the trampoline's place is in use: {_rd(out, va):#010x} at {va:#x} is not a NOP")
    struct.pack_into(f"<{len(words)}I", out, _off(TRAMP_VA), *words)
    struct.pack_into("<I", out, _off(HOOK_VA), _bl(HOOK_VA, TRAMP_VA))
    return bytes(out)
