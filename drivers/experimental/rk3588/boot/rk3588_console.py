# SPDX-License-Identifier: MIT
"""Point the vma2 kernel's serial console at a DesignWare 16550 UART (RK3588 UART2) instead of a PL011.

Supported input: the macOS 27.2.1 (26B131) vma2 kernelcache image laid out from its first segment
(before or after malum_xlate.py; these functions have no PAC instructions).
XNU's serial layer calls five PL011 functions through one mapped base (/arm-io/uart0 reg). The RK3588's
UART is a 16550 with 32-bit registers at a 4-byte stride (reg-shift 2):

| Function | PL011 | 16550 after the patch |
| --- | --- | --- |
| receive byte | DR (0x00) & 0xff | RBR (0x00), unchanged |
| receive ready | !FR (0x18) bit 4 RXFE | LSR (0x14) bit 0 DR |
| transmit byte | DR (0x00) = c | THR (0x00), unchanged |
| transmit ready | !FR (0x18) bit 5 TXFF | LSR (0x14) bit 5 THRE |
| init | CR = 0x300, LCR_H = 0x70, CR = 0x301 | no register writes |

Init must not write: offsets 0x2c and 0x30 are the 16550's reserved and shadow-THR registers, so the PL011
writes would send bytes or change nothing useful. The console keeps the line settings the bootloader set
(1,500,000 baud 8N1 on the Orange Pi 5 Plus). Each rewrite keeps the register effects of the original:
w0 holds the 0/1 result, w8 and w9 are scratch as before.
"""
from __future__ import annotations

import hashlib
import struct

IMAGE_VA_BASE = 0xFFFFFE0007004000  # VA of the image's first byte (__TEXT of the kernelcache)
BLOCK_VA = 0xFFFFFE000A7F99D0  # receive byte .. end of init
BLOCK_LEN = 0x78
BLOCK_SHA256 = "3b1c9dae5d9f3ff6b7267528dce1749cd86a13dadfe97cd6aef99f0043639f1f"

# (VA, original instruction, replacement)
REWRITES = (
    (0xFFFFFE000A7F99EC, 0xB9401908, 0xB9401508),  # receive ready: ldr w8, [x8, #24] -> ldr w8, [x8, #20]
    (0xFFFFFE000A7F99F4, 0x0A681120, 0x0A080120),  # bic w0, w9, w8, lsr #4 -> and w0, w9, w8
    (0xFFFFFE000A7F9A14, 0xB9401908, 0xB9401508),  # transmit ready: ldr w8, [x8, #24] -> ldr w8, [x8, #20]
    (0xFFFFFE000A7F9A1C, 0x0A681520, 0x0A481520),  # bic w0, w9, w8, lsr #5 -> and w0, w9, w8, lsr #5
    (0xFFFFFE000A7F9A30, 0xB9003109, 0xD503201F),  # init: str w9, [x8, #48] -> nop
    (0xFFFFFE000A7F9A38, 0xB9002D09, 0xD503201F),  # init: str w9, [x8, #44] -> nop
    (0xFFFFFE000A7F9A40, 0xB9003109, 0xD503201F),  # init: str w9, [x8, #48] -> nop
)


class PatchError(ValueError):
    pass


def _block_offset() -> int:
    return BLOCK_VA - IMAGE_VA_BASE


def patch_image(image: bytes) -> bytes:
    """Return a copy of image with the console rewrites applied; PatchError if image is not the supported build."""
    off = _block_offset()
    if len(image) < off + BLOCK_LEN:
        raise PatchError(f"image is {len(image):#x} bytes; the console block ends at {off + BLOCK_LEN:#x}")
    block = image[off:off + BLOCK_LEN]
    if hashlib.sha256(block).hexdigest() != BLOCK_SHA256:
        patched = all(struct.unpack_from("<I", image, va - IMAGE_VA_BASE)[0] == new for va, _, new in REWRITES)
        raise PatchError("console block already patched" if patched else
                         "console block does not match the 26B131 vma2 kernel; refusing to patch")
    out = bytearray(image)
    for va, old, new in REWRITES:
        pos = va - IMAGE_VA_BASE
        if struct.unpack_from("<I", out, pos)[0] != old:  # implied by the hash; kept as the per-site contract
            raise PatchError(f"unexpected instruction at {va:#x}")
        struct.pack_into("<I", out, pos, new)
    return bytes(out)
