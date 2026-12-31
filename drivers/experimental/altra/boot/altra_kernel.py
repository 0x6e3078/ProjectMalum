# SPDX-License-Identifier: MIT
"""What has to be different in the kernel of macOS 27.2.1 (26B131) on an Ampere Altra: 11 places, each checked before it is changed."""
from __future__ import annotations

import struct

from altra_boot_data import KERNEL_BASE_VA

RETURN = 0xD65F03C0
RETURN_ZERO = 0xD65F03C0_D2800000  # mov x0, #0; ret

# TCR_EL1.IPS: physical addresses of 48 bits instead of 40. The Altra's RAM and devices are higher than that. The kernel compares
# the register with its copies.
ADDRESSES = (
    (0xFFFFFE0009ED4290, "<I", 0xF2C00441, 0xF2C004A1),  # movk x1, #0x22 -> #0x25, lsl #32
    (0xFFFFFE00078A4700, "<Q", 0x000800226511A511, 0x000800256511A511),
    (0xFFFFFE00078A4778, "<Q", 0x000800226511A511, 0x000800256511A511),
    (0xFFFFFE00078A4688, "<Q", 0x0008002265112511, 0x0008002565112511),  # with pages of 4 KiB
)
# The UART is an SBSA Generic UART. It lacks the two registers that the kernel's start of a PL011 writes; firmware has set it up.
UART = ((0xFFFFFE000A7F9A24, "<I", 0x90002428, RETURN),)
# AppleVirtualPlatform's devices at fixed low addresses: there is nothing on the Altra, and an access ends in an SError. Each function
# returns 0 when it cannot map its device.
PLATFORM = (
    (0xFFFFFE0008AA9518, "<Q", 0xD10203FF_D503237F, RETURN_ZERO),  # 0x30010000
    (0xFFFFFE0008AB806C, "<Q", 0xD10183FF_D503237F, RETURN_ZERO),  # 0x4ffff8
    (0xFFFFFE0008AB821C, "<Q", 0xD10283FF_D503237F, RETURN_ZERO),  # 0x400000
)
# A core finds its redistributor by the affinity in GICR_TYPER. Here its number, from the device tree, is the redistributor's.
REDISTRIBUTOR = (
    (0xFFFFFE000A7F7B34, "<I", 0xD2800009, 0xD36F3C09),  # pe_fiq_init: mov x9, #0 -> ubfiz x9, x0, #17, #16
    (0xFFFFFE000A7F7B3C, "<I", 0x9100214B, 0x14000015),  # add x11, x10, #8 -> b (it is found)
    (0xFFFFFE0007FAFCCC, "<I", 0xD360BF36, 0xD351FF16),  # AppleARMGICv3: ubfx x22, x25, #32, #16 -> lsr x22, x24, #17
)
PATCHES = ADDRESSES + UART + PLATFORM + REDISTRIBUTOR


class PatchError(ValueError):
    pass


def patch(kernel: bytes) -> bytes:
    out = bytearray(kernel)
    for va, form, old, new in PATCHES:
        at = va - KERNEL_BASE_VA
        if at + struct.calcsize(form) > len(kernel):
            raise PatchError(f"the kernel is cut off: it ends before {va:#x}")
        (now,) = struct.unpack_from(form, kernel, at)
        if now != old:
            raise PatchError(f"{va:#x} has {now:#x} and not {old:#x}: another kernel, or patched already")
        struct.pack_into(form, out, at, new)
    return bytes(out)
