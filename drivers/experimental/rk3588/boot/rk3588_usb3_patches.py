#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Atomic single-interrupter (MaxIntrs=1) kernelcache patcher for RK3588 DWC3 xHCI on macOS 27.2.1.

RK3588's Synopsys DWC3 controllers synthesize MaxIntrs=1 in HCSPARAMS1. Stock AppleUSBXHCI::start
requires MaxIntrs >= 3 and routes normal/sparse transfers to interrupter 1 and isochronous transfers
to interrupter 2, while primaryInterrupt() already dispatches Transfer Events on interrupter 0 and
every _interrupters[] loop skips NULL. Apply this after `core/kext/build_malum_kext.py --board rock-5b
--experimental --apple-usb`.
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
from pathlib import Path

VIRT_BASE = 0xFFFFFE0007004000
REPO_ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(REPO_ROOT / "core" / "kext"))

SINGLE_INTERRUPTER_PATCHES: tuple[tuple[str, int, int, int, str], ...] = (
    ("__ZN12AppleUSBXHCI5startEP9IOService", 0x2B64, 0x71000A9F, 0x7100029F, "MaxIntrs > 2 -> > 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0xF5C, 0x72A00808, 0xD503201F, "setup TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x14F4, 0x320A0108, 0xD503201F, "normal TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x14FC, 0x52A00809, 0x52800009, "normal tail intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x17C4, 0x52A00808, 0x52800008, "zlp TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x18E0, 0x52A00808, 0x52800008, "status TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x199C, 0x52A0080A, 0x5280000A, "event-data TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest5addTDEP14AppleUSBXHCITDjjj", 0x84, 0x530A26C8, 0x52800008, "addTD intr -> 0"),
    ("__ZN25AppleUSBXHCISparseRequest7prepareEv", 0x204, 0x52A0080B, 0x5280000B, "sparse TRB intr 1 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x1208, 0x52A0100B, 0x5280000B, "isoch1 TRB intr 2 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x16B4, 0x32090129, 0xD503201F, "isoch2 TRB intr 2 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x2408, 0x52A01009, 0x52800009, "isoch3 TRB intr 2 -> 0"),
)


def apply_single_interrupter_patches(
    kc: bytearray,
    syms: dict[str, int],
    virt_base: int = VIRT_BASE,
) -> list[str]:
    """Validate and apply all 12 single-interrupter patches atomically (all-or-nothing)."""
    resolved: list[tuple[int, int, int, str]] = []
    for sym, rel_off, expected, replacement, desc in SINGLE_INTERRUPTER_PATCHES:
        if sym not in syms:
            raise RuntimeError(f"missing symbol for single-interrupter patch: {sym}")
        va = syms[sym] + rel_off
        file_off = va - virt_base
        if file_off < 0 or file_off + 4 > len(kc):
            raise RuntimeError(f"{sym}+{rel_off:#x} ({va:#x}) outside kernelcache bounds")
        cur = struct.unpack_from("<I", kc, file_off)[0]
        if cur not in (expected, replacement):
            raise RuntimeError(
                f"unexpected insn at {sym}+{rel_off:#x} ({va:#x}): got {cur:#010x}, "
                f"expected {expected:#010x} or {replacement:#010x}"
            )
        resolved.append((va, file_off, replacement, desc))

    log: list[str] = []
    for va, file_off, replacement, desc in resolved:
        struct.pack_into("<I", kc, file_off, replacement)
        log.append(f"1-intr {va:#x} ({desc})")
    return log


def main(argv: list[str] | None = None) -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kc-ref", type=Path, required=True, help="Reference vma2 kernelcache with symbols")
    ap.add_argument("--kc-in", type=Path, required=True, help="Input kernelcache to patch")
    ap.add_argument("--kc-out", type=Path, required=True, help="Output kernelcache path")
    args = ap.parse_args(argv)

    import gen_vma2_kpi

    syms, _ = gen_vma2_kpi.load_symbols(args.kc_ref)
    kc = bytearray(args.kc_in.read_bytes())
    for line in apply_single_interrupter_patches(kc, syms):
        print(f"[RK3588-USB3] {line}")

    tmp = args.kc_out.with_name(args.kc_out.name + ".tmp")
    tmp.write_bytes(kc)
    os.replace(tmp, args.kc_out)


if __name__ == "__main__":
    main()
