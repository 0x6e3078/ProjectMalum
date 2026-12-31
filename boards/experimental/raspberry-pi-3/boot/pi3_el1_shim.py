#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inject ProjectMalum's ARMv8.0-A (Cortex-A53 / Pi 3) EL1 shim and LSE trap handler from the raw 26B131 vma2 kernel."""
from __future__ import annotations

import argparse
import hashlib
import tempfile
from collections import Counter
import os
import struct
import sys
from pathlib import Path

PI3_DIR = Path(__file__).resolve().parent
REPO_ROOT = PI3_DIR.parents[3]
XLATE_DIR = REPO_ROOT / "core/kernel"
sys.path[:0] = [str(PI3_DIR), str(XLATE_DIR), str(REPO_ROOT / "core/kext")]

import build_malum_kext as kext  # noqa: E402

import a53_errata  # noqa: E402
import clang_tools  # noqa: E402
import inject_el1_shim as inj  # noqa: E402

import malum_xlate as xlate  # noqa: E402

# In the executable RX2 bank, unused by this board. Keep the driver entry at 0x...8d88000 free.
PI3_LSE_EL1_VA = 0xFFFFFE0008D68000
PI3_LSE_EL1_SLOT = 0x4000
EL1_SP0_VECTOR_VA = 0xFFFFFE0009EC8000
EL1_SP1_VECTOR_VA = 0xFFFFFE0009EC8200
XNU_EL1_SP0_SYNC_VA = 0xFFFFFE0009ECD6F8
XNU_EL1_SP1_SYNC_VA = 0xFFFFFE0009ECD968

# fleh_dispatch64 saves ESR/FAR/ELR into the arm_saved_state64 (x0), then for exceptions from EL0 calls
# recount's user-to-kernel accounting, whose LDADDs trap on ARMv8.0 and overwrite ESR_EL1 with EC=0. The
# handlers it then branches to read the registers again, so an EL0 page fault reached sleh_synchronous as an
# undefined instruction and was never paged in. Read the saved copies instead; x0 is still the saved state.
# (fleh_dispatch64 skips the FAR/ELR saves for some callers, but every fleh_synchronous caller gets them.)
XNU_FLEH_SAVED_STATE_READS = (
    (0xFFFFFE0009ECE594, 0xD5385201, 0xF9409001),  # fleh_synchronous: mrs x1, ESR_EL1  -> ldr x1, [x0, #0x120]
    (0xFFFFFE0009ECE598, 0xD5386002, 0xF9408C02),  # fleh_synchronous: mrs x2, FAR_EL1  -> ldr x2, [x0, #0x118]
    (0xFFFFFE0009ECE59C, 0xD538403E, 0xF940841E),  # fleh_synchronous: mrs x30, ELR_EL1 -> ldr x30, [x0, #0x108]
    (0xFFFFFE0009ECE6E0, 0xD5385201, 0xF9409001),  # fleh_serror:      mrs x1, ESR_EL1  -> ldr x1, [x0, #0x120]
)

PI3_SHIM_CFLAGS = [
    "-ffreestanding",
    "-nostdlib",
    "-Os",
    "-Wall",
    "-Wextra",
    "-mcpu=cortex-a53+nocrypto",
    "-mgeneral-regs-only",
    "-ffixed-x18",
    "-fno-pic",
    "-fno-stack-protector",
    "-DMALUM_NO_LSE", "-DMALUM_NO_PAN", "-DMALUM_NO_FP16",
    "-mno-outline-atomics", "-Werror", f"-I{XLATE_DIR}",
]

PI3_LSE_CFLAGS = [
    "-ffreestanding",
    "-nostdlib",
    "-O2",
    "-Werror",
    "-Wall",
    "-Wextra",
    "-mcpu=cortex-a53+nocrypto",
    "-mgeneral-regs-only",
    "-ffixed-x18",
    "-fno-pic",
    "-fno-stack-protector",
]


def scan_armv8_0_only(blob: bytes, base_va: int, name: str) -> None:
    """Reject accidental ARMv8.1+ (LSE, LRCPC, PAC, PAN/UAO/SB) and cryptography instructions in compiled Pi 3 helpers."""
    bad: list[tuple[int, int, str]] = []
    for i in range(0, len(blob) - (len(blob) % 4), 4):
        w = struct.unpack_from("<I", blob, i)[0]
        va = base_va + i
        if (w & 0x3FA07C00) == 0x08A07C00:
            bad.append((va, w, "LSE_CAS"))
        elif (w & 0xBFA07C00) == 0x08207C00:
            bad.append((va, w, "LSE_CASP"))
        elif (w & 0x3F20FC00) == 0x38208000:
            bad.append((va, w, "LSE_SWP"))
        elif (w & 0x3F208C00) == 0x38200000:
            bad.append((va, w, "LSE_LDOP"))
        elif (w & 0x3FFFFC00) == 0x38BFC000:
            bad.append((va, w, "LRCPC_LDAPR"))
        elif (w & 0xFFFFF0FF) in (0xD500409F, 0xD500407F, 0xD503403F):
            bad.append((va, w, "MSR_PAN_UAO_SSBS_imm"))
        elif (w & 0xFFFFFFE0) in (0xD5184260, 0xD5384260, 0xD5184280, 0xD5384280):
            bad.append((va, w, "MSR_MRS_PAN_UAO"))
        elif w == 0xD50330FF:
            bad.append((va, w, "SB"))
        elif ((w & 0xFFFFCC00) in (0x4E284800, 0x5E280800) or (w & 0xFFE08C00) == 0x5E000000
              or (w & 0xBFE0FC00) == 0x0EE0E000):
            bad.append((va, w, "CRYPTO"))
    if bad:
        preview = ", ".join(f"{va:#x}:{kind}({w:#010x})" for va, w, kind in bad[:8])
        raise RuntimeError(f"{name} contains non-ARMv8.0 instructions: {preview}")


def compile_pi3_shim(work: Path, defsyms: dict[str, int]) -> tuple[bytes, dict[str, int]]:
    work.mkdir(parents=True, exist_ok=True)
    script = f"""
ENTRY(malum_arm64e_el1_shim)
SECTIONS {{
  . = {inj.SHIM_VA:#x};
  .text : {{ *(.text.entry) *(.text.gicv2) *(.text*) *(.rodata*) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
"""
    sources = [PI3_DIR / "pi3_el0.c", XLATE_DIR / "malum_el1_shim.c", XLATE_DIR / "fcma_fp.S", XLATE_DIR / "lse2_ops.S"]
    if not clang_tools.enabled():
        raise RuntimeError("Pi 3 build currently expects clang_tools (MALUM_TOOLS=clang)")
    linked = clang_tools.build(work / "shim_pi3", sources, PI3_SHIM_CFLAGS, script, defsyms)
    shim = clang_tools.text_only(linked, "EL1 shim (Pi 3)")
    syms = linked.symbols
    syms = {**syms, "malum_arm64e_el1_shim": syms["pi3_user_trap"]}
    tramp_end = ((inj.SHIM_VA + len(shim) + 63) & ~63) + inj.TRAMP_COUNT * inj.TRAMP_STRIDE
    if not shim or tramp_end > inj.IMAGE4_GATE_VA:
        raise RuntimeError(
            f"Pi 3 shim ({len(shim)} B) + trampolines ({inj.TRAMP_COUNT * inj.TRAMP_STRIDE} B) "
            f"exceeds limit below {inj.IMAGE4_GATE_VA:#x} (tramp_end={tramp_end:#x})"
        )
    scan_armv8_0_only(shim, inj.SHIM_VA, "malum_el1_shim (Pi 3)")
    return shim, syms


def link_pi3_slot(work: Path, name: str, va: int, slot: int, defsyms: dict[str, int]) -> tuple[bytes, dict[str, int]]:
    work.mkdir(parents=True, exist_ok=True)
    script = f"""
MEMORY {{ slot (rx) : ORIGIN = {va:#x}, LENGTH = {slot:#x} }}
SECTIONS {{
  .text : {{ *(.text*) }} > slot
  .extra : {{ *(.data*) *(.bss*) *(.rodata*) *(COMMON) }} > slot
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
ASSERT(SIZEOF(.extra) == 0, "{name}.S must be pure .text")
"""
    linked = clang_tools.build(work / f"slot_{name}_pi3", [XLATE_DIR / f"{name}.S"], ["-march=armv8-a"], script, defsyms)
    code = clang_tools.text_only(linked, f"{name}.S (Pi 3)")
    syms = {k: v for k, v in linked.globals.items() if k not in defsyms}
    if not code or len(code) > slot or len(code) % 4:
        raise RuntimeError(f"{name}.S is {len(code)} B; slot holds {slot:#x} B")
    scan_armv8_0_only(code, va, f"{name}.S (Pi 3)")
    return code, syms


def assemble_pi3_hw_crypt(work: Path) -> bytes:
    src = XLATE_DIR / "hw_crypt.S"
    linked = clang_tools.build(
        work / "hw_crypt_pi3",
        [src],
        ["-mcpu=cortex-a53+nocrypto"],
        "SECTIONS { . = 0; .text : { *(.text*) } }",
    )
    code = bytearray(clang_tools.text_only(linked, "hw_crypt.S (Pi 3)"))
    syms = linked.symbols
    if len(code) > inj.HW_CRYPT_SIZE:
        raise RuntimeError(f"hw_crypt.S is {len(code)} B, max {inj.HW_CRYPT_SIZE}")
    for sym, target in inj.HW_CRYPT_CALLS.items():
        struct.pack_into("<I", code, syms[sym], inj.enc_bl(inj.HW_CRYPT_VA + syms[sym], target))
    out = bytes(code) + b"\x1f\x20\x03\xd5" * ((inj.HW_CRYPT_SIZE - len(code)) // 4)
    scan_armv8_0_only(out, inj.HW_CRYPT_VA, "hw_crypt.S (Pi 3)")
    return out


def check_handler_slot() -> None:
    board = kext.board_file.load(PI3_DIR.parent)
    if board.far_text or not (kext.KEXT_RX2_VA <= PI3_LSE_EL1_VA and
                              PI3_LSE_EL1_VA + PI3_LSE_EL1_SLOT <= kext.KEXT_RX2_VA + kext.KEXT_RX2_MAX):
        raise ValueError("Pi 3 EL1 handler requires an unused RX2 bank")


def compile_pi3_lse_el1(work: Path) -> tuple[bytes, dict[str, int]]:
    check_handler_slot()
    sub = work / "lse_el1_pi3"
    sub.mkdir(parents=True, exist_ok=True)
    script = f"""
MEMORY {{ lse (rx) : ORIGIN = {PI3_LSE_EL1_VA:#x}, LENGTH = {PI3_LSE_EL1_SLOT:#x} }}
SECTIONS {{
  .text : {{ *(.text*) *(.rodata*) }} > lse
  .extra : {{ *(.data*) *(.bss*) *(COMMON) }} > lse
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
ASSERT(SIZEOF(.extra) == 0, "lse_el1 must be pure .text/.rodata")
"""
    defsyms = {
        "xnu_el1_sp0_sync": XNU_EL1_SP0_SYNC_VA,
        "xnu_el1_sp1_sync": XNU_EL1_SP1_SYNC_VA,
    }
    linked = clang_tools.build(
        sub,
        [PI3_DIR / "lse_el1.S", PI3_DIR / "lse_el1.c", PI3_DIR / "crypto_core.c", PI3_DIR / "crypto_vregs.S"],
        PI3_LSE_CFLAGS,
        script,
        defsyms=defsyms,
    )
    code = clang_tools.text_only(linked, "lse_el1")
    if not code or len(code) > PI3_LSE_EL1_SLOT:
        raise RuntimeError(f"lse_el1 ({len(code)} B) does not fit in {PI3_LSE_EL1_SLOT:#x} B")
    scan_armv8_0_only(code, PI3_LSE_EL1_VA, "lse_el1")
    return code, linked.symbols


def ensure_pi3_lse_el1(kc: bytearray, code: bytes, syms: dict[str, int]) -> None:
    sp0_orig = inj.enc_b(EL1_SP0_VECTOR_VA, XNU_EL1_SP0_SYNC_VA)
    sp1_orig = inj.enc_b(EL1_SP1_VECTOR_VA, XNU_EL1_SP1_SYNC_VA)
    lo, hi = PI3_LSE_EL1_VA, PI3_LSE_EL1_VA + PI3_LSE_EL1_SLOT
    for vec_va, orig in ((EL1_SP0_VECTOR_VA, sp0_orig), (EL1_SP1_VECTOR_VA, sp1_orig)):
        got = inj.rd32(kc, vec_va)
        if got != orig:
            raise RuntimeError(f"unexpected EL1 sync vector @ {vec_va:#x}: {got:#010x} != {orig:#010x}")
    kc[inj.off(lo):inj.off(hi)] = code + struct.pack("<I", inj.NOP_INSN) * ((PI3_LSE_EL1_SLOT - len(code)) // 4)
    inj.wr32(kc, EL1_SP0_VECTOR_VA, inj.enc_b(EL1_SP0_VECTOR_VA, syms["malum_lse_el1_sp0_entry"]))
    inj.wr32(kc, EL1_SP1_VECTOR_VA, inj.enc_b(EL1_SP1_VECTOR_VA, syms["malum_lse_el1_sp1_entry"]))


def ensure_fleh_saved_state_reads(kc: bytearray) -> None:
    for va, orig, new in XNU_FLEH_SAVED_STATE_READS:
        got = inj.rd32(kc, va)
        if got != orig:
            raise RuntimeError(f"unexpected exception register read @ {va:#x}: {got:#010x} != {orig:#010x}")
    for va, _, new in XNU_FLEH_SAVED_STATE_READS:
        inj.wr32(kc, va, new)


def translate(raw: bytes) -> bytearray:
    if hashlib.sha256(raw).hexdigest() != "b9dd1cdf46a499b43fbd2a304ee0da2a2311bfbde5f7bc7bd1cf1e3b9c4b8142":
        raise ValueError("expected the original vma2 26B131 kernelcache")
    kext.check_kernelcache_room(raw)
    kc = bytearray(raw)
    xlate.translate_buffer(kc, no_rcpc=True)
    # Cortex-A53 has no PAN or UAO. Pumila's context-switch compatibility
    # value for PAN does not enforce privileged access protection.
    expected = {0xD500419F: 11, 0xD500409F: 8, 0xD5184282: 2, 0xD5184284: 1,
                0xD5384268: 2, 0xD5384284: 1, 0xD538428C: 1, 0xD5384282: 1}
    seen = Counter()
    start = xlate.VMA2_TEXT_EXEC_OFF
    words = memoryview(kc)[start:start + xlate.VMA2_TEXT_EXEC_SIZE].cast("I")
    for i, word in enumerate(words):
        if word not in expected:
            continue
        seen[word] += 1
        if word == 0xD5384268:
            words[i] = 0x52A00808  # mov w8, #0x400000
        elif word & 0xFFFFFFE0 == 0xD5384280:
            words[i] = 0xAA1F03E0 | (word & 31)  # mov Xt, xzr
        else:
            words[i] = inj.NOP_INSN
    if seen != expected:
        raise ValueError(f"unexpected PSTATE sites: {seen}")
    return kc


def main() -> None:
    work_default = Path(os.environ.get("MALUM_WORK_DIR", REPO_ROOT / "build/pi3"))
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--work-dir", type=Path, default=work_default)
    args = ap.parse_args()
    source = args.work_dir / "vma2_raw.img"
    output = args.work_dir / "vma2_arm64_pi3_e.img"
    kc = translate(source.read_bytes())

    lse_code, lse_syms = compile_pi3_lse_el1(args.work_dir)
    # The EL0 shim has no room for the cryptography core; it calls the one in the EL1 handler's slot.
    shim, syms = compile_pi3_shim(args.work_dir, {"pi3_crypto_exec": lse_syms["pi3_crypto_exec"]})
    cache_code, cache_syms = link_pi3_slot(args.work_dir, "a76_cache", inj.CACHE_VA, inj.CACHE_SLOT, inj.CACHE_DEFSYMS)
    flagm_defs = {**inj.FLAGM_DEFSYMS, "flagm_fp_regs": syms["flagm_fp_regs"]}
    flagm_code, flagm_syms = link_pi3_slot(args.work_dir, "flagm_fast", inj.FLAGM_FAST_VA, inj.FLAGM_FAST_SLOT, flagm_defs)
    gate_defs = {name: va for name, (va, _) in inj.IMAGE4_GATE_CALLEES.items()}
    gate_code, gate_syms = link_pi3_slot(args.work_dir, "image4_gate", inj.IMAGE4_GATE_VA, inj.IMAGE4_GATE_SLOT, gate_defs)

    inj.check_fresh(kc)
    inj.install(kc, shim, syms)
    inj.one_time_patches(kc, inj.find_function_by_strings(bytes(kc), inj.HALT_STRINGS),
                         assemble_pi3_hw_crypt(args.work_dir), csr_config=inj.CSR_BASELINE)
    inj.ensure_cache_support(kc, cache_code, cache_syms)
    inj.ensure_flagm_fast(kc, flagm_code, flagm_syms)
    inj.ensure_pac_key_inline(kc)
    inj.ensure_pac_switch_inline(kc)
    inj.ensure_lse2(kc, syms)
    inj.ensure_image4_gate(kc, gate_code, gate_syms)
    slot = (inj.off(PI3_LSE_EL1_VA), inj.off(PI3_LSE_EL1_VA) + PI3_LSE_EL1_SLOT)
    inj.ensure_image4_no_aes(kc)
    ensure_pi3_lse_el1(kc, lse_code, lse_syms)
    ensure_fleh_saved_state_reads(kc)

    text = a53_errata.macho_segment(kc, "__TEXT_EXEC")
    fixed = a53_errata.fix_843419(kc, *text, slot[0] + len(lse_code), slot[1])

    with tempfile.TemporaryDirectory(dir=args.work_dir) as staging:
        tmp = Path(staging) / output.name
        tmp.write_bytes(kc)
        os.replace(tmp, output)
    print(f"[PI3-SHIM] shim={len(shim)}B lse_el1={len(lse_code)}B cache={len(cache_code)}B "
          f"flagm={len(flagm_code)}B gate={len(gate_code)}B erratum_843419={fixed} -> {output}")


if __name__ == "__main__":
    main()
