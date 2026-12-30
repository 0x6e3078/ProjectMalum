#!/usr/bin/env python3
"""Static 1-to-1 same-PC ARMv8.3-A arm64e -> ARMv8.2-A Cortex-A76 translator
for Apple macOS 27.2.1 (26B131) kernelcache.release.vma2 (little-endian ARM64, 16 KiB pages).

Security note (AGENTS.md §4):
  Cortex-A76 lacks ARMv8.3-A FEAT_PAuth. Rewriting PAC*/AUT*/XPAC* to NOP/RET/BR/BLR
  and bypassing the corecrypto FIPS __TEXT_EXEC HMAC check provides architectural execution
  compatibility on ARMv8.2-A silicon, NOT cryptographic pointer integrity.
"""
from __future__ import annotations

import argparse
import os
import struct
import time
from pathlib import Path

VMA2_VIRT_BASE = 0xFFFFFE0007004000
VMA2_TEXT_EXEC_OFF = 0x00F94000
VMA2_TEXT_EXEC_SIZE = 0x028D0000

CORECRYPTO_FIPS_PATCHES = (
    (0xFFFFFE0009D25118, 0x35002040),
    (0xFFFFFE0009D254C8, 0x35000280),
    (0xFFFFFE0009D254DC, 0x35000200),
)
FAIRPLAY_START_VA = 0xFFFFFE0008C62A60
FAIRPLAY_START_ORIG = 0xA9BE4FF4


def translate_insn(w: int, *, no_rcpc: bool = False) -> tuple[int, str | None]:
    """Translate a single 32-bit little-endian ARMv8.3-A/8.4-A/8.5-A opcode to ARMv8.2-A.

    Returns (new_word, category) where category is None if the instruction is unchanged.
    """
    if no_rcpc and (w & 0x3FFFFC00) == 0x38BFC000:
        # LDAPR{B,H} -> LDAR{B,H}: stronger ordering, same width, Rn/SP and Rt/ZR.
        return (w & 0xC00003FF) | 0x08DFFC00, "rcpc"
    top = (w >> 24) & 0xFF
    if top not in (0x9A, 0xD5, 0xD6, 0xD7, 0xDA):
        return w, None
    if w in (0xD65F0BFF, 0xD65F0FFF):  # RETAA / RETAB -> RET
        return 0xD65F03C0, "ret"
    if w in (0xD69F0BFF, 0xD69F0FFF):  # ERETAA / ERETAB -> ERET
        return 0xD69F03E0, "eret"
    if (w & 0xFFFFFC1F) in (0xD61F081F, 0xD61F0C1F) or (w & 0xFFFFFC00) in (0xD71F0800, 0xD71F0C00):
        rn = (w >> 5) & 31
        return 0xD61F0000 | (rn << 5), "br"  # BRAA/BRAB/BRAAZ/BRABZ -> BR Xn
    if (w & 0xFFFFFC1F) in (0xD63F081F, 0xD63F0C1F) or (w & 0xFFFFFC00) in (0xD73F0800, 0xD73F0C00):
        rn = (w >> 5) & 31
        return 0xD63F0000 | (rn << 5), "blr"  # BLRAA/BLRAB/BLRAAZ/BLRABZ -> BLR Xn
    if (w & 0xFFFFC000) == 0xDAC10000 or (w & 0xFFFFF800) == 0xDAC14000:
        return 0xD503201F, "nop"  # PAC*/AUT*/PACIZ*/AUTIZ*/XPACI/XPACD -> NOP
    if (w & 0xFFE0FC00) == 0x9AC03000:  # PACGA Xd, Xn, Xm -> MOV Xd, XZR
        return 0xAA1F03E0 | (w & 31), "pacga"
    if w == 0xD50330FF:  # SB -> ISB
        return 0xD5033FDF, "sb"
    if (w & 0xFFFFF000) == 0xD5088000 and ((w >> 8) & 0xF) not in (3, 7):
        return 0xD508831F, "sb"  # ARMv8.4 TLBIOS/TLBIRANGE -> ARMv8.2 TLBI VMALLE1IS
    # MSR DIT/SSBS/TCO, Xt and MSR DIT/TCO, #imm (imm in CRm). Must not match MSR SSBS, #imm
    # (native on Cortex-A76), XAFLAG (0xD500403F, rewrites NZCV) or MSR DAIFSet (0xD50340DF).
    if (w & 0xFFFFFFE0) in (0xD51B42A0, 0xD51B42C0, 0xD51B42E0) or (w & 0xFFFFF0FF) in (0xD503405F, 0xD503409F):
        return 0xD503201F, "sb"  # ARMv8.4/8.5 MSR DIT/SSBS/TCO -> NOP
    if (w & 0xFFFFFFE0) in (0xD53B42A0, 0xD53B42C0, 0xD53B42E0):
        return 0xAA1F03E0 | (w & 31), "sb"  # ARMv8.4/8.5 MRS Xt, DIT/SSBS/TCO -> MOV Xt, XZR
    return w, None


def translate_buffer(
    buf: bytearray,
    text_exec_off: int = VMA2_TEXT_EXEC_OFF,
    text_exec_sz: int = VMA2_TEXT_EXEC_SIZE,
    apply_vma2_patches: bool = True,
    *,
    no_rcpc: bool = False,
) -> dict[str, int]:
    """Translate ARM64e instructions in-place across [text_exec_off, text_exec_off + text_exec_sz).

    Validates offset/size alignment and buffer bounds before mutating anything.
    """
    if text_exec_off < 0 or text_exec_sz < 0:
        raise ValueError("text_exec offset and size must be non-negative")
    if (text_exec_off & 3) != 0 or (text_exec_sz & 3) != 0:
        raise ValueError("text_exec offset and size must be 4-byte aligned")
    if text_exec_off + text_exec_sz > len(buf):
        raise ValueError(
            f"text_exec range [0x{text_exec_off:x}, 0x{text_exec_off + text_exec_sz:x}) "
            f"exceeds buffer length 0x{len(buf):x}"
        )

    counts = {"ret": 0, "eret": 0, "br": 0, "blr": 0, "nop": 0, "pacga": 0, "sb": 0, "fips": 0, "fairplay": 0}
    if no_rcpc:
        counts["rcpc"] = 0
    view = memoryview(buf)[text_exec_off : text_exec_off + text_exec_sz].cast("I")
    try:
        for i in range(len(view)):
            new_w, kind = translate_insn(view[i], no_rcpc=no_rcpc)
            if kind is not None:
                view[i] = new_w
                counts[kind] += 1
    finally:
        view.release()

    if apply_vma2_patches:
        for va, exp in CORECRYPTO_FIPS_PATCHES:
            off_p = va - VMA2_VIRT_BASE
            if 0 <= off_p <= len(buf) - 4 and struct.unpack_from("<I", buf, off_p)[0] == exp:
                struct.pack_into("<I", buf, off_p, 0xD503201F)
                counts["fips"] += 1

        fp_off = FAIRPLAY_START_VA - VMA2_VIRT_BASE
        if 0 <= fp_off <= len(buf) - 8 and struct.unpack_from("<I", buf, fp_off)[0] == FAIRPLAY_START_ORIG:
            struct.pack_into("<II", buf, fp_off, 0x52800000, 0xD65F03C0)  # mov w0, #0; ret
            counts["fairplay"] += 1

    return counts


def main() -> None:
    work = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
    ap = argparse.ArgumentParser(description="Static ARM64e -> ARMv8.2-A translator for macOS 27.2.1 vma2")
    ap.add_argument("--in", dest="in_img", type=Path, default=work / "vma2_raw.img")
    ap.add_argument("--out", dest="out_img", type=Path, default=work / "vma2_arm64.img")
    ap.add_argument("--text-exec-off", type=lambda s: int(s, 0), default=VMA2_TEXT_EXEC_OFF)
    ap.add_argument("--text-exec-size", type=lambda s: int(s, 0), default=VMA2_TEXT_EXEC_SIZE)
    ap.add_argument("--no-vma2-patches", action="store_true", help="Skip corecrypto FIPS and FairPlayIOKit patches")
    args = ap.parse_args()

    if not args.in_img.is_file():
        raise SystemExit(f"Input image not found: {args.in_img}")

    t0 = time.time()
    buf = bytearray(args.in_img.read_bytes())
    counts = translate_buffer(buf, args.text_exec_off, args.text_exec_size, not args.no_vma2_patches)

    args.out_img.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = args.out_img.with_suffix(args.out_img.suffix + ".tmp")
    tmp_out.write_bytes(buf)
    os.replace(tmp_out, args.out_img)

    tot = sum(counts[k] for k in ("ret", "eret", "br", "blr", "nop", "pacga", "sb"))
    print(f"Translated {args.out_img} ({len(buf):,} B) in {time.time() - t0:.2f}s — {tot:,} instructions rewritten 1:1:")
    print(
        f"  RET={counts['ret']:,} ERET={counts['eret']:,} BR={counts['br']:,} BLR={counts['blr']:,} "
        f"NOP(PAC/AUT/XPAC)={counts['nop']:,} PACGA={counts['pacga']:,} SB/TLBI/SYS={counts['sb']:,} "
        f"FIPS={counts['fips']} FairPlay={counts['fairplay']}"
    )


if __name__ == "__main__":
    main()
