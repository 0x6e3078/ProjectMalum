#!/usr/bin/env python3
"""Compile the pure-EL1 shim (malum_el1_shim.c: EL0 arm64e emulation + GICv2/GICv3 helpers) and
inject it into a macOS 27.2.1 (26B131) vma2 kernelcache inside FairPlayIOKit's unused RX body
at 0xfffffe0008d80000.

Fresh mode (default) patches a translated but not yet injected kernelcache: it checks every
original instruction, installs the shim, its hooks and the one-time boot patches.

--reinject replaces the shim in a kernelcache that already carries an injected shim (for example
one extracted from a booted kernel_2712 image). It checks that every hook site still branches into
the shim region, relocates the shim and its trampolines, ensures the PSCI halt/restart patch and the
Cortex-A76 cache-maintenance hooks (a76_cache.S, fixed slot at the top of the shim region) are present,
and leaves the other one-time patches alone.
Output is written atomically; the input is never modified in place unless --kc-out equals --kc-in.
Both modes make sure AppleFairplayTextCrypter::start is stubbed (--reinject accepts an existing stub).
"""
from __future__ import annotations

import argparse
import os
import struct
import subprocess
from pathlib import Path

import clang_tools

SRC = Path(__file__).resolve().parent

VIRT_BASE = 0xFFFFFE0007004000
SHIM_VA = 0xFFFFFE0008D80000
SHIM_REGION = 0x8000  # 32 KiB inside FairPlayIOKit dead cipher body; pi5 kext RX starts right after
HOOK_VA = 0xFFFFFE000A0A450C  # sleh_synchronous, ESR_EC == 0 callout (10 instruction slots)
HOOK_SLOTS = 10
RET_OK_VA = 0xFFFFFE000A0A4C7C
FALL_VA = 0xFFFFFE000A0A4534
TRAMP_STRIDE = 32
TRAMP_COUNT = 4  # pe_fiq_init, sleh_fiq IAR0, sleh_fiq EOIR0, sleh_irq
CACHE_SLOT = 0x400  # a76_cache.S, at the top of the shim region so --reinject never moves it
CACHE_VA = SHIM_VA + SHIM_REGION - CACHE_SLOT
FLAGM_FAST_SLOT = 0x1000  # flagm_fast.S, right below the cache slot, for the same reason
FLAGM_FAST_VA = CACHE_VA - FLAGM_FAST_SLOT
IMAGE4_GATE_SLOT = 0x80  # image4_gate.S, right below the FlagM slot, for the same reason
IMAGE4_GATE_VA = FLAGM_FAST_VA - IMAGE4_GATE_SLOT

# arm_saved_state64 offsets (flavor/count header + x[29], fp, lr, sp, pc, cpsr, aspsr, far, esr)
SS_FAR_OFF = 0x118
SS_ESR_OFF = 0x120

# Hook sites: (site VA, original instruction, kind)
PE_VA, PE_ORIG = 0xFFFFFE000A7F7B24, 0xD53800A8  # pe_fiq_init: mrs x8, mpidr_el1
IAR_VA, IAR_ORIG = 0xFFFFFE000A0A81B0, 0xD538C814  # sleh_fiq: mrs x20, icc_iar0_el1
EOIR_VA, EOIR_ORIG = 0xFFFFFE000A0A81D0, 0xD518C834  # sleh_fiq: msr icc_eoir0_el1, x20
IRQ_VA, IRQ_ORIG = 0xFFFFFE000A0A7E38, 0xD0005EA8  # sleh_irq
INIT_DIST_VA = 0xFFFFFE0007FB06CC  # AppleARMGICv2::initSharedInterface + 4
INIT_CPU_VA = 0xFFFFFE0007FB0730  # AppleARMGICv2::initBankedInterface + 4

# sleh_fiq data-layout fingerprint right after IAR_VA: proves tpidr_el1[408]->rtcPop[+112] and VMA2_RTCLOCK_INTR
SLEH_FIQ_RTCPOP_VA = 0xFFFFFE000A0A81B4
SLEH_FIQ_RTCPOP_ORIG = (
    0xD538D093,  # mrs x19, tpidr_el1
    0xF940CE68,  # ldr x8, [x19, #408]
    0x12800009,  # mov w9, #0xffffffff
    0xB9007109,  # str w9, [x8, #112]
    0x94002588,  # bl  0xfffffe000a0b17e4 (VMA2_RTCLOCK_INTR)
)

# 26B131 PL011 pe_serial_functions (0xfffffe00079c10e8): full verified instructions of all 5 functions.
# Used when --uart dw8250 redirects XNU's serial console to a 32-bit DW-APB-UART (g_pl011_base @ 0xfffffe000ac7d9c0).
PL011_BASE_VA = 0xFFFFFE000AC7D9C0
PL011_UART_HOOKS: tuple[tuple[int, tuple[int, ...], str], ...] = (
    (0xFFFFFE000A7F99D0, (0x90002428, 0xF944E108, 0xB9400108, 0x12001D00, 0xD65F03C0), "malum_dw8250_rd0"),
    (0xFFFFFE000A7F99E4, (0x90002428, 0xF944E108, 0xB9401908, 0x52800029, 0x0A681120, 0xD65F03C0),
     "malum_dw8250_rr0"),
    (0xFFFFFE000A7F99FC, (0x90002428, 0xF944E108, 0xB9000100, 0xD65F03C0), "malum_dw8250_td0"),
    (0xFFFFFE000A7F9A0C, (0x90002428, 0xF944E108, 0xB9401908, 0x52800029, 0x0A681520, 0xD65F03C0),
     "malum_dw8250_tr0"),
    (0xFFFFFE000A7F9A24, (0x90002428, 0xF944E108, 0x52806009, 0xB9003109, 0x52800E09, 0xB9002D09, 0x52806029),
     "malum_dw8250_init"),
)

# 26B131 LowResetVectorBase secondary CPU lookup (0xfffffe0009ed0410..0xfffffe0009ed0418):
# Stock vma2 masks MPIDR_EL1 with #0xff (Aff0 only), while ml_get_cpu_number, pe_fiq_init, and
# AppleARMGICv3 all mask with #0xffff (Aff1:Aff0). On MT=1 multi-cluster SoCs (Aff1 != 0),
# --mpidr-16bit widens this single mask to #0xffff (0x92403de0) while preserving Aff1==0 behavior.
LOW_RESET_MPIDR_VA = 0xFFFFFE0009ED0410
LOW_RESET_MPIDR_ORIG = (
    0xD53800AF,  # mrs x15, mpidr_el1
    0x92401DE0,  # and x0, x15, #0xff
    0xF9400661,  # ldr x1, [x19, #8]
)
LOW_RESET_MPIDR_16BIT_INSN = 0x92403DE0  # and x0, x15, #0xffff

# Tag stored in the unused trailing word (irq_t + 28) ONLY when --gicv3-ns is installed so
# --reinject can detect an existing Non-Secure GICv3 kernel without altering default Pi trampolines.
GICV3_NS_TRAMP_TAG = 0x33434947  # "GIC3"

# XNU SIP (csr_active_config, bsd/sys/csr.h) addresses in vma2 26B131
CSR_ACTIVE_CONFIG_VA = 0xFFFFFE000794A3F8
CSR_BOOTSTRAP_ZERO_VA = 0xFFFFFE000A84A814
CSR_BOOTSTRAP_ZERO_ORIG = 0xB903FA9F  # str wzr, [x20, #0x3f8]
NOP_INSN = 0xD503201F

CSR_ALLOW_UNTRUSTED_KEXTS = 1 << 0              # 0x0001
CSR_ALLOW_UNRESTRICTED_FS = 1 << 1              # 0x0002
CSR_ALLOW_TASK_FOR_PID = 1 << 2                 # 0x0004
CSR_ALLOW_KERNEL_DEBUGGER = 1 << 3              # 0x0008 (hangs boot with debug=0x14e)
CSR_ALLOW_APPLE_INTERNAL = 1 << 4               # 0x0010
CSR_ALLOW_UNRESTRICTED_DTRACE = 1 << 5          # 0x0020
CSR_ALLOW_UNRESTRICTED_NVRAM = 1 << 6           # 0x0040
CSR_ALLOW_DEVICE_CONFIGURATION = 1 << 7         # 0x0080
CSR_ALLOW_ANY_RECOVERY_OS = 1 << 8              # 0x0100
CSR_ALLOW_UNAPPROVED_KEXTS = 1 << 9             # 0x0200
CSR_ALLOW_EXECUTABLE_POLICY_OVERRIDE = 1 << 10  # 0x0400
CSR_ALLOW_UNAUTHENTICATED_ROOT = 1 << 11        # 0x0800
CSR_ALLOW_RESEARCH_GUESTS = 1 << 12             # 0x1000

CSR_BITS: dict[str, int] = {
    "untrusted_kexts": CSR_ALLOW_UNTRUSTED_KEXTS,
    "unrestricted_fs": CSR_ALLOW_UNRESTRICTED_FS,
    "task_for_pid": CSR_ALLOW_TASK_FOR_PID,
    "kernel_debugger": CSR_ALLOW_KERNEL_DEBUGGER,
    "apple_internal": CSR_ALLOW_APPLE_INTERNAL,
    "unrestricted_dtrace": CSR_ALLOW_UNRESTRICTED_DTRACE,
    "unrestricted_nvram": CSR_ALLOW_UNRESTRICTED_NVRAM,
    "device_configuration": CSR_ALLOW_DEVICE_CONFIGURATION,
    "any_recovery_os": CSR_ALLOW_ANY_RECOVERY_OS,
    "unapproved_kexts": CSR_ALLOW_UNAPPROVED_KEXTS,
    "executable_policy_override": CSR_ALLOW_EXECUTABLE_POLICY_OVERRIDE,
    "unauthenticated_root": CSR_ALLOW_UNAUTHENTICATED_ROOT,
    "research_guests": CSR_ALLOW_RESEARCH_GUESTS,
}

CSR_FORBIDDEN_MASK = CSR_ALLOW_KERNEL_DEBUGGER
CSR_BASELINE = 0x1FF7  # All 13 bits except CSR_ALLOW_KERNEL_DEBUGGER (0x8)
CSR_MINIMAL_CANDIDATE = CSR_ALLOW_UNRESTRICTED_FS | CSR_ALLOW_UNAUTHENTICATED_ROOT  # 0x0802
CSR_STRICT = 0x0000
CSR_PRESETS: dict[str, int] = {
    "baseline": CSR_BASELINE,
    "default": CSR_BASELINE,
    "minimal": CSR_MINIMAL_CANDIDATE,
    "strict": CSR_STRICT,
    "enforced": CSR_STRICT,
}


def off(va: int) -> int:
    return va - VIRT_BASE


def rd32(kc: bytearray, va: int) -> int:
    return struct.unpack_from("<I", kc, off(va))[0]


def wr32(kc: bytearray, va: int, insn: int) -> None:
    struct.pack_into("<I", kc, off(va), insn)


def enc_bl(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25)
    return 0x94000000 | (d & 0x3FFFFFF)


def enc_b(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25)
    return 0x14000000 | (d & 0x3FFFFFF)


def enc_cbz_w0(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 18) <= d < (1 << 18)
    return 0x34000000 | ((d & 0x7FFFF) << 5)


def enc_bne(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 18) <= d < (1 << 18)
    return 0x54000000 | ((d & 0x7FFFF) << 5) | 0x1


def branch_target(pc: int, insn: int) -> int | None:
    """Target of an unconditional B/BL, else None."""
    if (insn & 0x7C000000) != 0x14000000:
        return None
    imm = insn & 0x3FFFFFF
    if imm & (1 << 25):
        imm -= 1 << 26
    return pc + imm * 4


# x18 is XNU's platform register: the kernel does not preserve it across exceptions, and the shim
# runs inside the exception handler, so the compiler must never use it as a scratch register.
SHIM_CFLAGS = (
    "-ffreestanding", "-nostdlib", "-O2", "-Wall", "-Wextra", "-mcpu=cortex-a76", "-mgeneral-regs-only",
    "-ffixed-x18", "-fno-pic", "-fno-stack-protector",
)


def compile_shim(
    work: Path, *, gicv3_ns: bool = False, dw8250_uart: bool = False
) -> tuple[bytes, dict[str, int]]:
    work.mkdir(parents=True, exist_ok=True)
    script = f"""
ENTRY(malum_arm64e_el1_shim)
SECTIONS {{
  . = {SHIM_VA:#x};
  .text : {{ *(.text.entry) *(.text.gicv2) *(.text*) *(.rodata*) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
"""
    cflags = list(SHIM_CFLAGS)
    if gicv3_ns:
        cflags.append("-DMALUM_GICV3_NS")
    if dw8250_uart:
        cflags.append("-DMALUM_DW8250_UART")
    sources = [SRC / "malum_el1_shim.c", SRC / "fcma_fp.S", SRC / "lse2_ops.S"]
    if clang_tools.enabled():
        linked = clang_tools.build(work, sources, cflags, script)
        shim, syms = clang_tools.text_only(linked, "EL1 shim"), linked.symbols
    else:
        shim, syms = gnu_shim(work, sources, script, cflags)
    tramp_end = ((SHIM_VA + len(shim) + 63) & ~63) + TRAMP_COUNT * TRAMP_STRIDE
    if not shim or tramp_end > IMAGE4_GATE_VA:
        raise RuntimeError(
            f"shim ({len(shim)} B) plus trampolines does not fit below the AppleImage4 gate at {IMAGE4_GATE_VA:#x}"
        )
    return shim, syms


def gnu_shim(
    work: Path, sources: list[Path], script: str, cflags: list[str] | tuple[str, ...] = SHIM_CFLAGS
) -> tuple[bytes, dict[str, int]]:
    ld_script = work / "el1_shim.ld"
    ld_script.write_text(script)
    elf = work / "malum_el1_shim.elf"
    subprocess.run(
        [
            "aarch64-linux-gnu-gcc", *cflags, "-static", "-no-pie",
            "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments", "-Wl,-T," + str(ld_script),
            *map(str, sources), "-o", str(elf),
        ],
        check=True,
    )
    sec_out = subprocess.run(
        ["aarch64-linux-gnu-objdump", "-h", str(elf)], capture_output=True, text=True, check=True
    ).stdout
    for line in sec_out.splitlines():
        if any(x in line for x in (".data ", ".bss ", ".got", ".dynamic", ".rela")):
            raise RuntimeError("EL1 shim must be pure .text/.rodata (RX-only); found: " + line)
    syms: dict[str, int] = {}
    nm_out = subprocess.run(
        ["aarch64-linux-gnu-nm", str(elf)], capture_output=True, text=True, check=True
    ).stdout
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            syms[parts[2]] = int(parts[0], 16)
    binf = work / "malum_el1_shim.bin"
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binf)], check=True)
    return binf.read_bytes(), syms


def hook_block(syms: dict[str, int]) -> list[int]:
    """sleh_synchronous EC=0 callout: 0 -> return to EL0, 2 -> dispatch the data abort that the
    shim wrote into the saved state (reload esr/far into w20/x21, which the FALL_VA path uses),
    anything else -> normal EC=0 handling."""
    va = HOOK_VA
    return [
        0xAA1303E0,  # mov x0, x19            (saved state)
        0x2A1403E1,  # mov w1, w20            (esr)
        enc_bl(va + 8, syms["malum_arm64e_el1_shim"]),
        enc_cbz_w0(va + 12, RET_OK_VA),
        0x7100081F,  # cmp w0, #2
        enc_bne(va + 20, FALL_VA),
        0xB9400000 | ((SS_ESR_OFF // 4) << 10) | (19 << 5) | 20,  # ldr w20, [x19, #esr]
        0xF9400000 | ((SS_FAR_OFF // 8) << 10) | (19 << 5) | 21,  # ldr x21, [x19, #far]
        enc_b(va + 32, FALL_VA),
        0xD503201F,  # nop (unused slot)
    ]


def install(kc: bytearray, shim: bytes, syms: dict[str, int], *, gicv3_ns: bool = False) -> None:
    """Write shim, trampolines and the seven redirections. Callers verify site state first."""
    kc[off(SHIM_VA):off(SHIM_VA) + len(shim)] = shim
    tramp = (SHIM_VA + len(shim) + 63) & ~63
    pe_t, iar_t, eoir_t, irq_t = (tramp + i * TRAMP_STRIDE for i in range(TRAMP_COUNT))
    pe_sym = "malum_gicv3_ns_pe_fiq_init" if gicv3_ns else "malum_gicv2_pe_fiq_init"
    irq_sym = "malum_gicv3_ns_sleh_irq_hook" if gicv3_ns else "malum_gicv2_sleh_irq_hook"
    trampolines = {
        pe_t: [
            enc_bl(pe_t, syms[pe_sym]),
            enc_cbz_w0(pe_t + 4, pe_t + 12),  # GICv3 (0): run original instruction
            enc_b(pe_t + 8, 0xFFFFFE000A7F7C88),  # GICv2: pe_fiq_init epilogue
            PE_ORIG,
            enc_b(pe_t + 16, PE_VA + 4),
        ],
        iar_t: [
            0xF81F0FFE,  # str x30, [sp, #-16]!
            enc_bl(iar_t + 4, syms["malum_gic_read_iar0"]),
            0xAA0003F4,  # mov x20, x0
            0xF84107FE,  # ldr x30, [sp], #16
            0xD65F03C0,  # ret
        ],
        eoir_t: [
            0xF81F0FFE,  # str x30, [sp, #-16]!
            0xAA1403E0,  # mov x0, x20
            enc_bl(eoir_t + 8, syms["malum_gic_write_eoir0"]),
            0xF84107FE,  # ldr x30, [sp], #16
            0xD65F03C0,  # ret
        ],
        irq_t: [
            enc_bl(irq_t, syms[irq_sym]),
            0xB4000040,  # cbz x0, +8 -> already handled
            enc_b(irq_t + 8, 0xFFFFFE000A0A7E40),  # handleInterrupt (x0 = interrupt controller)
            enc_b(irq_t + 12, 0xFFFFFE000A0A7E64),  # handled in the hook
        ],
    }
    for base, code in trampolines.items():
        kc[off(base):off(base) + TRAMP_STRIDE] = b"\0" * TRAMP_STRIDE
        for i, insn in enumerate(code):
            wr32(kc, base + i * 4, insn)
    if gicv3_ns:
        wr32(kc, irq_t + 28, GICV3_NS_TRAMP_TAG)
    wr32(kc, PE_VA, enc_b(PE_VA, pe_t))
    wr32(kc, IAR_VA, enc_bl(IAR_VA, iar_t))
    wr32(kc, EOIR_VA, enc_bl(EOIR_VA, eoir_t))
    wr32(kc, IRQ_VA, enc_b(IRQ_VA, irq_t))
    wr32(kc, INIT_DIST_VA, enc_b(INIT_DIST_VA, syms["malum_gicv2_init_dist"]))
    wr32(kc, INIT_CPU_VA, enc_b(INIT_CPU_VA, syms["malum_gicv2_init_cpu"]))
    for i, insn in enumerate(hook_block(syms)):
        wr32(kc, HOOK_VA + i * 4, insn)


def check_sleh_fiq_layout(kc: bytearray) -> None:
    got = struct.unpack_from(f"<{len(SLEH_FIQ_RTCPOP_ORIG)}I", kc, off(SLEH_FIQ_RTCPOP_VA))
    if got != SLEH_FIQ_RTCPOP_ORIG:
        raise RuntimeError(
            f"unexpected sleh_fiq rtcPop/rtclock_intr layout at {SLEH_FIQ_RTCPOP_VA:#x}: {[hex(w) for w in got]}"
        )


def check_fresh(kc: bytearray) -> None:
    for va, exp in ((PE_VA, PE_ORIG), (IAR_VA, IAR_ORIG), (EOIR_VA, EOIR_ORIG), (IRQ_VA, IRQ_ORIG)):
        got = rd32(kc, va)
        if got != exp:
            raise RuntimeError(f"unexpected original instruction at {va:#x}: {got:#010x} != {exp:#010x}")
    check_sleh_fiq_layout(kc)


def check_reinject_opt_in_flags(
    kc: bytearray, *, old_end: int, gicv3_ns: bool, uart_mode: str, mpidr_16bit: bool
) -> None:
    """Refuse --reinject if it would silently strip opt-in platform flags from an injected kernelcache."""
    lo, hi = SHIM_VA, SHIM_VA + SHIM_REGION
    old_irq_t = old_end - TRAMP_STRIDE
    had_gicv3_ns = rd32(kc, old_irq_t + 28) == GICV3_NS_TRAMP_TAG
    had_dw8250 = any(
        (tgt := branch_target(va, rd32(kc, va))) is not None and lo <= tgt < hi
        for va, _, _ in PL011_UART_HOOKS
    )
    had_mpidr_16bit = rd32(kc, LOW_RESET_MPIDR_VA + 4) == LOW_RESET_MPIDR_16BIT_INSN

    missing: list[str] = []
    if had_gicv3_ns and not gicv3_ns:
        missing.append("--gicv3-ns")
    if had_dw8250 and uart_mode != "dw8250":
        missing.append("--uart dw8250")
    if had_mpidr_16bit and not mpidr_16bit:
        missing.append("--mpidr-16bit")
    if missing:
        raise RuntimeError(
            f"existing kernelcache was injected with {' '.join(missing)}; "
            "pass those flags to --reinject (refusing to silently switch targets)"
        )


def ensure_uart_hooks(
    kc: bytearray, syms: dict[str, int], *, uart_mode: str, allow_already_patched: bool = False
) -> int:
    """Verify all 5 PL011 pe_serial_functions sites and apply (dw8250) or keep/restore (pl011) atomically."""
    if uart_mode not in ("pl011", "dw8250"):
        raise ValueError(f"unsupported uart_mode: {uart_mode!r}")
    lo, hi = SHIM_VA, SHIM_VA + SHIM_REGION
    pending: list[tuple[int, int]] = []
    for va, orig, sym in PL011_UART_HOOKS:
        got = struct.unpack_from(f"<{len(orig)}I", kc, off(va))
        if got[1:] != orig[1:]:
            raise RuntimeError(f"unexpected PL011 body at {va:#x}: {[hex(w) for w in got]}")
        tgt = branch_target(va, got[0])
        is_hooked = tgt is not None and lo <= tgt < hi
        if got[0] != orig[0] and not (is_hooked and allow_already_patched):
            raise RuntimeError(f"unexpected PL011 entry at {va:#x}: {got[0]:#010x} != {orig[0]:#010x}")
        if uart_mode == "dw8250":
            pending.append((va, enc_b(va, syms[sym])))
        elif is_hooked:
            pending.append((va, orig[0]))
    for va, word in pending:
        wr32(kc, va, word)
    return len(pending) if uart_mode == "dw8250" else 0


def ensure_low_reset_mpidr_mask(
    kc: bytearray, *, mpidr_16bit: bool, allow_already_patched: bool = False
) -> bool:
    """Widen LowResetVectorBase MPIDR mask (#0xff -> #0xffff) for MT=1 multi-cluster SoCs when requested."""
    got = struct.unpack_from("<3I", kc, off(LOW_RESET_MPIDR_VA))
    if got[0] != LOW_RESET_MPIDR_ORIG[0] or got[2] != LOW_RESET_MPIDR_ORIG[2]:
        raise RuntimeError(f"unexpected LowResetVectorBase MPIDR context at {LOW_RESET_MPIDR_VA:#x}: {[hex(w) for w in got]}")
    if got[1] not in (LOW_RESET_MPIDR_ORIG[1], LOW_RESET_MPIDR_16BIT_INSN):
        raise RuntimeError(
            f"unexpected LowResetVectorBase MPIDR mask at {LOW_RESET_MPIDR_VA + 4:#x}: {got[1]:#010x}"
        )
    if got[1] == LOW_RESET_MPIDR_16BIT_INSN and not allow_already_patched:
        raise RuntimeError(f"LowResetVectorBase MPIDR mask at {LOW_RESET_MPIDR_VA + 4:#x} is already patched")
    want = LOW_RESET_MPIDR_16BIT_INSN if mpidr_16bit else LOW_RESET_MPIDR_ORIG[1]
    if got[1] != want:
        wr32(kc, LOW_RESET_MPIDR_VA + 4, want)
    return mpidr_16bit


def check_injected(kc: bytearray) -> int:
    """Verify every site branches into the shim region; return the end of the old trampolines."""
    lo, hi = SHIM_VA, SHIM_VA + SHIM_REGION
    for va in (PE_VA, IAR_VA, EOIR_VA, IRQ_VA, INIT_DIST_VA, INIT_CPU_VA, HOOK_VA + 8):
        tgt = branch_target(va, rd32(kc, va))
        if tgt is None or not lo <= tgt < hi:
            raise RuntimeError(f"site {va:#x} does not branch into the shim region; refusing --reinject")
    old_hook = [rd32(kc, HOOK_VA + i * 4) for i in range(HOOK_SLOTS)]
    if old_hook[0:2] != [0xAA1303E0, 0x2A1403E1]:
        raise RuntimeError("sleh_synchronous hook block is not a shim hook; refusing --reinject")
    old_tramps = [branch_target(va, rd32(kc, va)) for va in (PE_VA, IAR_VA, EOIR_VA, IRQ_VA)]
    if old_tramps != [old_tramps[0] + i * TRAMP_STRIDE for i in range(TRAMP_COUNT)]:
        raise RuntimeError(f"unexpected old trampoline layout {[hex(t) for t in old_tramps]}")
    return old_tramps[-1] + TRAMP_STRIDE


# halt_all_cpus(reboot), found by its two printf strings: PSCI SYSTEM_RESET (reboot) or SYSTEM_OFF via the EL2 stub, which forwards them
# to firmware. vma2's platform halt/restart targets a virtual power device the Pi does not have.
HALT_PSCI = (
    0xAA0003E1,  # mov  x1, x0
    0xD2800100,  # movz x0, #0x0008
    0xF2B08000,  # movk x0, #0x8400, lsl #16   (PSCI SYSTEM_OFF 0x84000008)
    0x34000041,  # cbz  w1, 1f
    0x91000400,  # add  x0, x0, #1             (PSCI SYSTEM_RESET 0x84000009)
    0xD4000002,  # 1: hvc #0
    0x14000000,  # b .
)
HALT_PSCI_BYTES = struct.pack(f"<{len(HALT_PSCI)}I", *HALT_PSCI)
HALT_STRINGS = (b"MACH Reboot\n\0", b"CPU halted\n\0")


TEXT_EXEC_OFF, TEXT_EXEC_SIZE = 0x00F94000, 0x028D0000  # malum_xlate.py VMA2_TEXT_EXEC_*


def find_function_by_strings(kc: bytes, needles: tuple[bytes, ...],
                              text_off: int = TEXT_EXEC_OFF, text_size: int = TEXT_EXEC_SIZE) -> int:
    """VA of the one function (PACIBSP start) that ADRP+ADD-references every needle string.

    Release kernelcaches export only KPI symbols, so unexported functions are located this way.
    """
    targets: dict[int, int] = {}  # string VA -> needle index
    for idx, needle in enumerate(needles):
        pos = kc.find(needle)
        while pos >= 0:
            targets[VIRT_BASE + pos] = idx
            pos = kc.find(needle, pos + 1)
    if {targets[va] for va in targets} != set(range(len(needles))):
        raise RuntimeError(f"not all of {needles} are present in the kernelcache")
    pages = {va & ~0xFFF for va in targets}

    funcs: list[set[int]] = [set() for _ in needles]
    words = memoryview(kc)[text_off : text_off + text_size].cast("I")
    for i in range(len(words) - 1):
        w = words[i]
        if (w & 0x9F000000) != 0x90000000:  # ADRP
            continue
        pc = VIRT_BASE + text_off + i * 4
        imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
        if imm & (1 << 20):
            imm -= 1 << 21
        page = (pc & ~0xFFF) + (imm << 12)
        if page not in pages:
            continue
        add = words[i + 1]
        rd = w & 31
        if (add & 0xFFC00000) != 0x91000000 or (add >> 5) & 31 != rd:  # ADD Xd, Xd, #imm12
            continue
        idx = targets.get(page + ((add >> 10) & 0xFFF))
        if idx is None:
            continue
        for back in range(i, max(i - 0x100, -1), -1):
            if words[back] == 0xD503237F:  # PACIBSP
                funcs[idx].add(VIRT_BASE + text_off + back * 4)
                break
    words.release()
    common = set.intersection(*funcs)
    if len(common) != 1:
        raise RuntimeError(f"expected one function referencing {needles}, found {sorted(hex(v) for v in common)}")
    return common.pop()


def ensure_halt_psci(
    kc: bytearray,
    *,
    text_off: int = TEXT_EXEC_OFF,
    text_size: int = TEXT_EXEC_SIZE,
    allow_already_patched: bool = False,
) -> tuple[int, bool]:
    """Patch halt_all_cpus(reboot) with HALT_PSCI; return (va, was_patched).

    In --reinject mode (allow_already_patched=True), an existing 4-byte-aligned HALT_PSCI
    sequence in __TEXT_EXEC is treated as already patched so reinjection is idempotent while
    still upgrading pre-PSCI extracted kernelcaches.
    """
    if allow_already_patched:
        text = bytes(kc[text_off : text_off + text_size])
        pos = text.find(HALT_PSCI_BYTES)
        while pos >= 0:
            if pos % 4 == 0:
                return VIRT_BASE + text_off + pos, False
            pos = text.find(HALT_PSCI_BYTES, pos + 1)

    halt_va = find_function_by_strings(bytes(kc), HALT_STRINGS, text_off=text_off, text_size=text_size)
    got = rd32(kc, halt_va)
    if got != 0xD503237F:
        raise RuntimeError(f"unexpected instruction at {halt_va:#x}: {got:#010x} != 0xd503237f")
    struct.pack_into(f"<{len(HALT_PSCI)}I", kc, off(halt_va), *HALT_PSCI)
    return halt_va, True


# AppleFairplayTextCrypter::start (com.apple.IOTextEncryptionFamily, exported as
# __ZN24AppleFairplayTextCrypter5startEP9IOService). It matches IOResources and calls
# waitForService("com_apple_driver_FairPlayIOKit", 30 s). FairPlayIOKit::start is stubbed (malum_xlate.py)
# and its body holds the shim and the kext, so that wait always times out. start then fails, the match
# category stays unmatched, and IOKit runs it again, for another 30 s, on every IOResources publish.
TEXT_CRYPTER_START_VA = 0xFFFFFE000966EEA0
TEXT_CRYPTER_START_ORIG = (0xD503245F, 0xD503237F, 0xD100C3FF)  # bti c; pacibsp; sub sp, sp, #0x30
TEXT_CRYPTER_TIMEOUT_OFF = 0x3C
TEXT_CRYPTER_TIMEOUT_ORIG = 0x528003C8  # mov w8, #30 (the waitForService timeout, in seconds)
RET_FALSE = (0x52800000, 0xD65F03C0)  # mov w0, #0; ret


def ensure_text_crypter_stub(kc: bytearray, *, allow_already_patched: bool = False) -> bool:
    """Make AppleFairplayTextCrypter::start return false at once; return True if this call patched it.

    bti c at +0 stays, so indirect calls still land. With allow_already_patched (--reinject) an
    existing stub is accepted and left as it is.
    """
    va = TEXT_CRYPTER_START_VA
    head = struct.unpack_from("<3I", kc, off(va))
    timeout = rd32(kc, va + TEXT_CRYPTER_TIMEOUT_OFF)
    if timeout != TEXT_CRYPTER_TIMEOUT_ORIG or head[0] != TEXT_CRYPTER_START_ORIG[0]:
        raise RuntimeError(f"AppleFairplayTextCrypter::start @ {va:#x} is not the 26B131 function")
    if head[1:] == RET_FALSE and allow_already_patched:
        return False
    if head != TEXT_CRYPTER_START_ORIG:
        raise RuntimeError(
            f"unexpected AppleFairplayTextCrypter::start prologue @ {va:#x}: {[hex(w) for w in head]}"
        )
    struct.pack_into("<2I", kc, off(va + 4), *RET_FALSE)
    return True


# Translated (Rosetta 2) threads: every EL0 exception vector reads, and the return to EL0 writes, two
# Apple IMPDEF registers, S3_6_C15_C8_3 and S3_6_C15_C2_5. The A76 has neither, so with HCR_EL2.TIDCP
# each access traps to EL2, which reads 0 and ignores the write: four EL2 round trips per syscall,
# fault or shim trap of an x86_64 process. Do the same inline: MRS -> MOV x0, #0, MSR -> NOP.
def _sysreg_x0(is_read: int, op1: int, crn: int, crm: int, op2: int) -> int:
    return 0xD5100000 | (is_read << 21) | (1 << 19) | (op1 << 16) | (crn << 12) | (crm << 8) | (op2 << 5)


TRANSLATED_IMPDEF_SITES = tuple(
    [(va, _sysreg_x0(1, 6, 15, 8, 3), 0xD2800000)
     for va in (0xFFFFFE0009ECDB54, 0xFFFFFE0009ECDD94, 0xFFFFFE0009ECDFD8, 0xFFFFFE0009ECE21C)]
    + [(va + 0xC, _sysreg_x0(1, 6, 15, 2, 5), 0xD2800000)
       for va in (0xFFFFFE0009ECDB54, 0xFFFFFE0009ECDD94, 0xFFFFFE0009ECDFD8, 0xFFFFFE0009ECE21C)]
    + [(0xFFFFFE0009ECE94C, _sysreg_x0(0, 6, 15, 8, 3), 0xD503201F),
       (0xFFFFFE0009ECE954, _sysreg_x0(0, 6, 15, 2, 5), 0xD503201F)]
)


def ensure_translated_impdef_inline(kc: bytearray, *, allow_already_patched: bool = False) -> int:
    """Inline the translated-thread IMPDEF accesses; return how many sites this call patched."""
    n = 0
    for va, orig, new in TRANSLATED_IMPDEF_SITES:
        got = rd32(kc, va)
        if got == new and allow_already_patched:
            continue
        if got != orig:
            raise RuntimeError(f"unexpected instruction at {va:#x}: {got:#010x} != {orig:#010x}")
        wr32(kc, va, new)
        n += 1
    return n


# Pointer authentication keys. When XNU signs a user pointer it asks the hypervisor for the process's key before the
# PAC instruction and to take it away after it (HVC 0xc1000005, two functions). The pager does that for every signed
# pointer of a shared cache page: 601 on average, so 1202 trips to EL2, which works without caches, for 16 KiB.
# The A76 has no keys and its PACIA1716 is a NOP; malum_el2.c returns 0 for every call 0xc100xxxx and does nothing
# else. MOV x0, #0 is the same. On a CPU that has pointer authentication this would sign with the wrong key.
PAC_KEY_FN_VA = 0xFFFFFE0009ED5128
PAC_KEY_FN = (
    0xAA0003E2, 0xF2E00000, 0xF2C00000, 0xF2B82000, 0xF28000A0,  # mov x2, x0; mov x0, #0xc1000005 in four steps
    0xD2800021, 0xD4000002, 0xB5000000,  # mov x1, #1; hvc #0; cbnz x0, .
    0xD538D081, 0xF940CC21, 0xF9410420, 0xD65F03C0,  # return the key of the CPU's current thread
    0xAA0103E2, 0xF2E00000, 0xF2C00000, 0xF2B82000, 0xF28000A0,
    0xD2800001, 0xD4000002, 0xB5000000, 0xD65F03C0,  # mov x1, #0; hvc #0; cbnz x0, .; ret
)
HVC_0 = 0xD4000002
MOV_X0_0 = 0xD2800000


def ensure_pac_key_inline(kc: bytearray, *, allow_already_patched: bool = False) -> bool:
    """Leave out the hypervisor calls that switch the PAC key; True if patched now."""
    new = tuple(MOV_X0_0 if w == HVC_0 else w for w in PAC_KEY_FN)
    got = struct.unpack_from(f"<{len(new)}I", kc, off(PAC_KEY_FN_VA))
    if got == new and allow_already_patched:
        return False
    if got != PAC_KEY_FN:
        raise RuntimeError(f"unexpected PAC key functions at {PAC_KEY_FN_VA:#x}: {[hex(w) for w in got]}")
    struct.pack_into(f"<{len(new)}I", kc, off(PAC_KEY_FN_VA), *new)
    return True


# The same keys at a context switch: when the next thread has another key than this CPU had last, XNU tells the
# hypervisor (0xc1000003 return addresses, 0xc1000004 pointers). Four copies of one block, 40 words each. The answer
# must be 0 and is dropped: x0 to x3 come back from the stack. An HVC also synchronises the CPU like an ISB, but
# nothing here can need that, because the block skips both calls when the keys are equal.
PAC_SWITCH_BLOCKS = (  # address; registers of the next thread, the CPU data, the new key, the old key, the ISB flag
    (0xFFFFFE0009ED44D0, 0, 3, 1, 2, 4),
    (0xFFFFFE0009ED45B0, 4, 7, 5, 6, 20),
    (0xFFFFFE0009ED47F0, 2, 5, 3, 4, 6),
    (0xFFFFFE0009ED4B08, 0, 3, 1, 2, 4),
)


def pac_switch_block(thread: int, cpu: int, new: int, old: int, flag: int) -> tuple[int, ...]:
    """XNU's words for one block."""
    words = [0xF940CC00 | thread << 5 | cpu, 0x52800000 | flag]  # ldr cpu, [thread, #408]; mov flag, #0
    for i in (0, 1):
        words += [
            0xF940D400 + (i << 10) | thread << 5 | new,  # ldr new, [thread, #424 or #432]
            0xF9410000 + (i << 10) | cpu << 5 | old,  # ldr old, [cpu, #512 or #520]
            0xEB00001F | old << 16 | new << 5, 0x540001C0,  # cmp new, old; b.eq behind this half
            0xA9BF07E0, 0xA9BF0FE2,  # push x0 to x3
            0xF2E00000, 0xF2C00000, 0xF2B82000, 0xF2800060 + (i << 5),  # x0 = 0xc1000003 or 0xc1000004
            0xAA0003E1 | new << 16, HVC_0, 0xB5000000,  # mov x1, new; hvc #0; cbnz x0, .
            0xA8C10FE2, 0xA8C107E0,  # pop
            0xF9010000 + (i << 10) | cpu << 5 | new, 0x52800000 | flag,  # str new, [cpu, #512 or #520]; mov flag, #0
        ]
    # cbnz flag, isb; b over it; isb; strb wzr, [cpu, #107]
    return (*words, 0x35000040 | flag, 0x14000002, 0xD5033FDF, 0x3901AC1F | cpu << 5)


def ensure_pac_switch_inline(kc: bytearray, *, allow_already_patched: bool = False) -> bool:
    """Leave out the hypervisor calls for PAC keys at a context switch; True if patched now."""
    old = [pac_switch_block(*regs) for _, *regs in PAC_SWITCH_BLOCKS]
    new = [tuple(MOV_X0_0 if w == HVC_0 else w for w in block) for block in old]
    got = [struct.unpack_from("<40I", kc, off(va)) for va, *_ in PAC_SWITCH_BLOCKS]
    if got == new and allow_already_patched:
        return False
    if got != old:
        at = [hex(va) for (va, *_), g, o in zip(PAC_SWITCH_BLOCKS, got, old) if g != o]
        raise RuntimeError(f"unexpected PAC key switch at {', '.join(at)}")
    for (va, *_), block in zip(PAC_SWITCH_BLOCKS, new):
        struct.pack_into("<40I", kc, off(va), *block)
    return True


# SECURITY: AMFI supplementalVnodeCheckSignature (the check behind F_ADDFILESUPPL, which Rosetta uses to
# attach an AOT translation to the x86_64 file it came from). When the x86_64 file is in a trust cache, a
# policy word (read by the function at AMFI_SUPPL_POLICY_FN, set on 26B131) requires the AOT file's CDHash to be
# in a trust cache too. Apple ships the CDHashes of its own AOT files in the static trust cache, so this only
# holds for AOT made by Apple's unmodified libRosettaAot; the patched one (rosetta_nep_patch.py) makes other
# bytes, and every x86_64 launch failed with "Attachment of code signature supplement failed: 1". The call
# becomes "policy off", so such a supplement takes the path every non-platform x86_64 program already takes:
# the AOT file must carry the AMFI signature that oahd-helper requests from the kernel (signer type LOCAL).
# Supplements whose CDHash is in a trust cache still take the trust-cache path.
AMFI_SUPPL_STRINGS = (b"supplementalVnodeCheckSignature\0", b"%s: entitlements present on supplemental signature")
AMFI_SUPPL_FN_VA = 0xFFFFFE00086169FC
AMFI_SUPPL_POLICY_CALL_VA = 0xFFFFFE0008616B38
AMFI_SUPPL_POLICY_FN = 0xFFFFFE000861E0A4
AMFI_SUPPL_POLICY_NEXT = 0x2A200348  # orn w8, w26, w0 (supplement in a trust cache, or policy off)
MOV_W0_0 = 0x52800000


def ensure_rosetta_aot_supplement(
    kc: bytearray,
    *,
    text_off: int = TEXT_EXEC_OFF,
    text_size: int = TEXT_EXEC_SIZE,
    allow_already_patched: bool = False,
) -> bool:
    """Let trust-cached x86_64 files take AMFI-signed (non trust-cache) AOT supplements; True if patched now."""
    fn = find_function_by_strings(bytes(kc), AMFI_SUPPL_STRINGS, text_off=text_off, text_size=text_size)
    va = AMFI_SUPPL_POLICY_CALL_VA
    if fn != AMFI_SUPPL_FN_VA or rd32(kc, va + 4) != AMFI_SUPPL_POLICY_NEXT:
        raise RuntimeError(f"supplementalVnodeCheckSignature @ {fn:#x} is not the 26B131 function")
    got = rd32(kc, va)
    if got == MOV_W0_0 and allow_already_patched:
        return False
    if got != enc_bl(va, AMFI_SUPPL_POLICY_FN):
        raise RuntimeError(f"unexpected instruction at {va:#x}: {got:#010x} != bl {AMFI_SUPPL_POLICY_FN:#x}")
    wr32(kc, va, MOV_W0_0)
    return True


HW_CRYPT_VA = 0xFFFFFE00089A88E0
HW_CRYPT_SIZE = 0x1E0
HW_CRYPT_CALLS = {  # nop slot -> corecrypto AES-256 routine
    "bl_enc_key": 0xFFFFFE000A6B6C30,
    "bl_enc_cbc": 0xFFFFFE000A6B6850,
    "bl_dec_key": 0xFFFFFE000A6B6CC4,
    "bl_dec_cbc": 0xFFFFFE000A6B69F0,
}


def assemble_hw_crypt(work: Path) -> bytes:
    src = SRC / "hw_crypt.S"
    if clang_tools.enabled():
        linked = clang_tools.build(work, [src], ["-march=armv8.5-a"], "SECTIONS { . = 0; .text : { *(.text*) } }")
        code, syms = bytearray(clang_tools.text_only(linked, "hw_crypt.S")), linked.symbols
    else:
        code, syms = gnu_hw_crypt(work, src)
    if len(code) > HW_CRYPT_SIZE:
        raise RuntimeError(f"hw_crypt.S is {len(code)} B, max {HW_CRYPT_SIZE}")
    for sym, target in HW_CRYPT_CALLS.items():
        struct.pack_into("<I", code, syms[sym], enc_bl(HW_CRYPT_VA + syms[sym], target))
    return bytes(code) + b"\x1f\x20\x03\xd5" * ((HW_CRYPT_SIZE - len(code)) // 4)


def gnu_hw_crypt(work: Path, src: Path) -> tuple[bytearray, dict[str, int]]:
    obj, binf = work / "hw_crypt.o", work / "hw_crypt.bin"
    subprocess.run(["aarch64-linux-gnu-as", "-march=armv8.5-a", str(src), "-o", str(obj)], check=True)
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(obj), str(binf)], check=True)
    syms = {p[2]: int(p[0], 16) for p in (line.split() for line in subprocess.run(
        ["aarch64-linux-gnu-nm", str(obj)], capture_output=True, text=True, check=True).stdout.splitlines())
        if len(p) == 3}
    return bytearray(binf.read_bytes()), syms


# Cortex-A76 cache maintenance (a76_cache.S). Each hook: (site VA, original words from the site on, the
# a76_cache.S symbol the site's first word branches to). Ported from Pectin (Cosmo/pectin 967b21c).
WIMG_TO_PTE_VA = 0xFFFFFE000A082488
BZERO_POST_A_VA = 0xFFFFFE000A0A3600
BZERO_POST_B_VA = 0xFFFFFE000A0A3640
BZERO_NEXT_VA = 0xFFFFFE000A0A3294  # where both cbz w25 go: advance pa (x20) by [sp, #0x28], next chunk
CACHE_HOOKS: tuple[tuple[int, tuple[int, ...], str], ...] = (
    # CleanPoC_DcacheRegion_internal: dsb sy; mov x9, #0x7f; ... lsr x1, x1, #7; dc civac, x0; add x0, x0, #0x80
    (0xFFFFFE0009ECD56C, (0xD5033F9F, 0xD2800FE9, 0x8A090002, 0x8A290000, 0x8B020021, 0xD1000421,
                          0xD347FC21, 0xD50B7E20, 0x91020000), "a76_clean_poc_dcache_region"),
    # CleanPoC_DcacheRegion_nobarrier: the same 128-byte loop without the barriers
    (0xFFFFFE0009ECD5B8, (0xD2800FE9, 0x8A090002, 0x8A290000, 0x8B020021, 0xD1000421,
                          0xD347FC21, 0xD50B7E20, 0x91020000), "a76_clean_poc_dcache_region_nobarrier"),
    # _wimg_to_pte: mov x8, x0; mov x0, #0x1c; movk x0, #0x60, lsl #48; and w8, w8, #0xff
    (WIMG_TO_PTE_VA, (0xAA0003E8, 0xD2800380, 0xF2E00C00, 0x12001D08), "a76_wimg_to_pte_hook"),
    # _bzero_phys_internal, after each chunk is zeroed: cbz w25, next_chunk. The fall-through of the
    # first site (+4) is the per-CPU window unmap; the second site's fall-through branches to it.
    (BZERO_POST_A_VA, (0x34FFE4B9, 0xAA1503E0), "a76_bzero_phys_post"),  # cbz w25, next; mov x0, x21
    (BZERO_POST_B_VA, (0x34FFE2B9, 0x17FFFFF0), "a76_bzero_phys_post"),  # cbz w25, next; b unmap
)
# In-place rewrites: (site VA, original words, new words). VM_MEM_NOT_CACHEABLE | VM_MEM_WRITE_THROUGH = 0xc.
CACHE_PATCHES: tuple[tuple[int, tuple[int, ...], tuple[int, ...]], ...] = (
    # _pmap_set_cache_attributes_priv flushes the page to PoC only when the new wimg (w25) is VM_WIMG_RT
    # (0x16) and the old one (w22) is not: cmp w25, #0x16; b.ne skip; cmp w22, #0x16; b.eq skip. Flush
    # for every non-write-back wimg instead: tst w25, #0xc; b.eq skip (same target, 0xfffffe000a0923ac).
    (0xFFFFFE000A0924DC, (0x71005B3F, 0x54FFF661, 0x71005ADF, 0x54FFF620),
     (0x721E073F, 0x54FFF660, NOP_INSN, NOP_INSN)),
    # _pmap_batch_set_cache_attributes_internal enables its pass-3 flush (w8) only for new wimg (w23) RT,
    # old (w25) not RT: cmp w23, #0x16; ccmp w25, #0x16, #4, eq; cset w8, ne. Becomes tst w23, #0xc; cset w8, ne.
    (0xFFFFFE000A0925A8, (0x71005AFF, 0x7A560B24, 0x1A9F07E8), (0x721E06FF, 0x1A9F07E8, NOP_INSN)),
)
# Kernel addresses a76_cache.S refers to. The six globals are the ones pmap's own phystokv() (ptov_table
# {pa, va, len} x 8, then gPhysBase/gVirtBase/real_phys_size) and pa_valid() (vm_first/last_phys) read
# in 26B131, at these addresses and with this layout.
CACHE_DEFSYMS: dict[str, int] = {
    "a76_vm_first_phys": 0xFFFFFE0007930150,
    "a76_vm_last_phys": 0xFFFFFE0007930158,
    "a76_ptov_table": 0xFFFFFE00078A5110,
    "a76_real_phys_size": 0xFFFFFE00078A51D0,
    "a76_gphys_base": 0xFFFFFE000796D210,
    "a76_gvirt_base": 0xFFFFFE0007969508,
    "a76_wimg_to_pte_resume": WIMG_TO_PTE_VA + 4,
    "a76_bzero_phys_next": BZERO_NEXT_VA,
    "a76_bzero_phys_unmap": BZERO_POST_A_VA + 4,
}


def link_slot(work: Path, name: str, va: int, slot: int, defsyms: dict[str, int]) -> tuple[bytes, dict[str, int]]:
    """Assemble and link <name>.S at va (at most slot bytes); return its code and its global symbols."""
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
    if clang_tools.enabled():
        linked = clang_tools.build(work, [SRC / f"{name}.S"], ["-march=armv8.2-a"], script, defsyms)
        code = clang_tools.text_only(linked, f"{name}.S")
        syms = {k: v for k, v in linked.globals.items() if k not in defsyms}
    else:
        code, syms = gnu_slot(work, name, script, defsyms)
    if not code or len(code) > slot or len(code) % 4:
        raise RuntimeError(f"{name}.S is {len(code)} B; the slot holds {slot:#x} B")
    if any(not va <= v < va + len(code) for v in syms.values()):
        raise RuntimeError(f"{name}.S symbol outside its linked code")
    return code, syms


def gnu_slot(work: Path, name: str, script: str, defsyms: dict[str, int]) -> tuple[bytes, dict[str, int]]:
    lds, obj, elf, binf = (work / f"{name}{ext}" for ext in (".ld", ".o", ".elf", ".bin"))
    lds.write_text(script)
    subprocess.run(["aarch64-linux-gnu-as", "-march=armv8.2-a", str(SRC / f"{name}.S"), "-o", str(obj)], check=True)
    subprocess.run(
        ["aarch64-linux-gnu-ld", "--build-id=none", "-T", str(lds),
         *(f"--defsym={k}={v:#x}" for k, v in defsyms.items()), str(obj), "-o", str(elf)],
        check=True,
    )
    subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", str(elf), str(binf)], check=True)
    nm_out = subprocess.run(
        ["aarch64-linux-gnu-nm", "--defined-only", str(elf)], capture_output=True, text=True, check=True
    ).stdout
    syms = {p[2]: int(p[0], 16) for p in (line.split() for line in nm_out.splitlines()) if len(p) == 3 and p[1] == "T"}
    return binf.read_bytes(), syms


def link_cache_support(work: Path) -> tuple[bytes, dict[str, int]]:
    """Assemble and link a76_cache.S at CACHE_VA; return its code and its global symbols."""
    return link_slot(work, "a76_cache", CACHE_VA, CACHE_SLOT, CACHE_DEFSYMS)


def ensure_cache_support(
    kc: bytearray, code: bytes, syms: dict[str, int], *, allow_already_patched: bool = False
) -> int:
    """Install a76_cache.S at CACHE_VA, route XNU's cache routines into it and apply CACHE_PATCHES.

    Returns the number of sites this call patched.

    Every site is checked before anything is written. With allow_already_patched (--reinject) a site that
    already branches into the cache slot is accepted and re-pointed at the current code.
    """
    lo, hi = CACHE_VA, CACHE_VA + CACHE_SLOT
    routes: list[tuple[int, int]] = []
    fresh = 0
    for va, orig, sym in CACHE_HOOKS:
        got = struct.unpack_from(f"<{len(orig)}I", kc, off(va))
        tgt = branch_target(va, got[0])
        if got == orig:
            fresh += 1
        elif not (allow_already_patched and tgt is not None and lo <= tgt < hi and got[1:] == orig[1:]):
            raise RuntimeError(f"unexpected cache-maintenance site {va:#x}: {[hex(w) for w in got]}")
        routes.append((va, syms[sym]))
    rewrites: list[tuple[int, tuple[int, ...]]] = []
    for va, orig, new in CACHE_PATCHES:
        got = struct.unpack_from(f"<{len(orig)}I", kc, off(va))
        if got == orig:
            fresh += 1
            rewrites.append((va, new))
        elif not (allow_already_patched and got == new):
            raise RuntimeError(f"unexpected cache-attribute site {va:#x}: {[hex(w) for w in got]}")
    kc[off(lo):off(hi)] = code + struct.pack("<I", NOP_INSN) * ((CACHE_SLOT - len(code)) // 4)
    for va, target in routes:
        wr32(kc, va, enc_b(va, target))
    for va, new in rewrites:
        struct.pack_into(f"<{len(new)}I", kc, off(va), *new)
    return fresh


# EL0 vector fast path for FlagM, FJCVTZS and FRINTTS (flagm_fast.S). The EL0 synchronous vector of the final
# VBAR_EL1 (0xfffffe0009ec8000 + 0x400) is one branch to XNU's stub (stp x0, x1, [sp, #-16]!; SCTLR/ACTLR
# switch; fleh_dispatch64); it is pointed at flagm_fast_entry, which branches on to the stub for everything it
# does not handle. The fast path runs while the kext sets TRAP_ABI_FLAG_FLAGM_FAST (malum_flagm_patch bit 0, on
# by default); otherwise it costs every EL0 synchronous exception one store pair, one load pair, an MRS and two
# branches. The FP instructions are computed by the shim's flagm_fp_regs (fp_fast_regs).
EL0_SYNC_VECTOR_VA = 0xFFFFFE0009EC8400
XNU_EL0_SYNC_STUB_VA = 0xFFFFFE0009ECDADC
XNU_EL0_SYNC_STUB_HEAD = 0xA9BF07E0  # stp x0, x1, [sp, #-16]!
FLAGM_DEFSYMS: dict[str, int] = {
    "flagm_xnu_el0_sync": XNU_EL0_SYNC_STUB_VA,
    "flagm_trap_abi": 0xFFFFFE000AD1E000,  # TRAP_ABI_VA, the kext RW region
    "flagm_ptov_table": CACHE_DEFSYMS["a76_ptov_table"],
    "flagm_real_phys_size": CACHE_DEFSYMS["a76_real_phys_size"],
    "flagm_gphys_base": CACHE_DEFSYMS["a76_gphys_base"],
    "flagm_gvirt_base": CACHE_DEFSYMS["a76_gvirt_base"],
}


def link_flagm_fast(work: Path, shim_syms: dict[str, int]) -> tuple[bytes, dict[str, int]]:
    """Assemble and link flagm_fast.S at FLAGM_FAST_VA against the shim's symbols (from compile_shim); return
    its code and its global symbols."""
    fp_regs = shim_syms.get("flagm_fp_regs")
    if fp_regs is None or not SHIM_VA <= fp_regs < FLAGM_FAST_VA:
        raise RuntimeError("the EL1 shim has no flagm_fp_regs for flagm_fast.S to call")
    defsyms = {**FLAGM_DEFSYMS, "flagm_fp_regs": fp_regs}
    return link_slot(work, "flagm_fast", FLAGM_FAST_VA, FLAGM_FAST_SLOT, defsyms)


def ensure_flagm_fast(
    kc: bytearray, code: bytes, syms: dict[str, int], *, allow_already_patched: bool = False
) -> bool:
    """Install flagm_fast.S at FLAGM_FAST_VA and point the EL0 synchronous vector at it.

    Returns True if the vector was newly patched. With allow_already_patched (--reinject) a vector that already
    branches into the slot is accepted and re-pointed at the current entry."""
    lo, hi = FLAGM_FAST_VA, FLAGM_FAST_VA + FLAGM_FAST_SLOT
    if rd32(kc, XNU_EL0_SYNC_STUB_VA) != XNU_EL0_SYNC_STUB_HEAD:
        raise RuntimeError(f"unexpected XNU EL0 synchronous stub at {XNU_EL0_SYNC_STUB_VA:#x}")
    got = rd32(kc, EL0_SYNC_VECTOR_VA)
    tgt = branch_target(EL0_SYNC_VECTOR_VA, got)
    fresh = got == enc_b(EL0_SYNC_VECTOR_VA, XNU_EL0_SYNC_STUB_VA)
    if not fresh and not (allow_already_patched and tgt is not None and lo <= tgt < hi and (got >> 26) == 0x05):
        raise RuntimeError(f"unexpected EL0 synchronous vector at {EL0_SYNC_VECTOR_VA:#x}: {got:#010x}")
    kc[off(lo):off(hi)] = code + struct.pack("<I", NOP_INSN) * ((FLAGM_FAST_SLOT - len(code)) // 4)
    wr32(kc, EL0_SYNC_VECTOR_VA, enc_b(EL0_SYNC_VECTOR_VA, syms["flagm_fast_entry"]))
    return fresh


# FEAT_LSE2 (lse2_emulate.h, lse2_ops.S). Three places in 26B131:
#   - handle_user_abort's call for alignment faults goes to malum_lse2_align_fault, which passes on what it leaves.
#   - The table of code that may fault on user memory ({start, end, recovery}, relative to the table) is full. Two
#     neighbours, the 4 and 8 byte copyout, have the same recovery and only stack frame code in between: one entry
#     covers both, and the other becomes lse2_ops.S.
#   - handle_kernel_abort uses that table for fault codes above 0x30 as well (malum_lse2_kernel_fault).
LSE2_CALL_VA = 0xFFFFFE000A0A5688
LSE2_ALIGN_FAULT_VA = 0xFFFFFE000A0A70B8
LSE2_KFAULT_VA = 0xFFFFFE000A0A6008
LSE2_KFAULT_ORIG = 0x7100C07F  # cmp w3, #0x30
LSE2_TABLE_VA = 0xFFFFFE0007040E20
LSE2_RECOVERY_VA = 0xFFFFFE0009ED52FC
LSE2_COPYOUT_VA = 0xFFFFFE0009ED5548
LSE2_ENTRIES_VA = LSE2_TABLE_VA + 8 * 24
LSE2_CONTEXT: tuple[tuple[int, tuple[int, ...]], ...] = (
    # str wzr, [sp, #0x20]; str xzr, [x22, #0x140]; str xzr, [x22, #0x128]; add x1, sp, #0x20; mov x0, x20
    (LSE2_CALL_VA - 20, (0xB90023FF, 0xF900A2DF, 0xF90096DF, 0x910083E1, 0xAA1403E0)),
    (LSE2_CALL_VA + 4, (0x35000540, 0x97FFFB71)),  # cbnz w0, signal; bl thread_exception_return
    (LSE2_ALIGN_FAULT_VA, (0xD503237F, 0xD10483FF, 0xA90C6FFC, 0xA90D67FA)),
    (0xFFFFFE000A0A52B8, (0xD503237F, 0xD10343FF, 0xA9076FFC, 0xA90867FA)),  # handle_user_abort
    (0xFFFFFE000A09909C, (0xD503237F, 0xD10183FF, 0xA9025FF8, 0xA90357F6)),  # copyin
    # b.hi panic; mov w8, w3; cmp x8, #0x21; b.ne; cbz x27, panic; str x23, [x22, #0x140]; str x21, [x22, #0x128];
    # mov w8, #14
    (LSE2_KFAULT_VA + 4, (0x540026C8, 0x2A0303E8, 0xF100851F, 0x540024A1, 0xB400275B, 0xF900A2D7, 0xF90096D5,
                          0x528001C8)),
    (LSE2_RECOVERY_VA, (0x910003BF, 0xA8C17BFD, 0xD65F03C0)),  # mov sp, x29; ldp x29, x30, [sp], #16; ret
    # str w0, [x1]; mov x0, #0; epilogue; pacibsp; prologue; str x0, [x1]
    (LSE2_COPYOUT_VA, (0xB9000020, 0xD2800000, 0x910003BF, 0xA8C17BFD, 0xD65F03C0, 0xD503237F, 0xA9BF7BFD,
                       0x910003FD, 0xF9000020)),
)


def lse2_entries(ranges: tuple[tuple[int, int], tuple[int, int]]) -> tuple[int, ...]:
    return tuple(va - LSE2_TABLE_VA for start, end in ranges for va in (start, end, LSE2_RECOVERY_VA))


def ensure_lse2(kc: bytearray, syms: dict[str, int], *, allow_already_patched: bool = False) -> bool:
    """Send unaligned atomics inside 16 bytes to the shim; return True if this call patched a fresh kernel.

    Everything is checked before anything is written. With allow_already_patched (--reinject) a kernel that has the
    patch is accepted and re-pointed at the current shim.
    """
    for va, words in LSE2_CONTEXT:
        got = struct.unpack_from(f"<{len(words)}I", kc, off(va))
        if got != words:
            raise RuntimeError(f"unexpected code for unaligned atomics at {va:#x}: {[hex(w) for w in got]}")
    call, kfault = rd32(kc, LSE2_CALL_VA), rd32(kc, LSE2_KFAULT_VA)
    entries = struct.unpack_from("<6q", kc, off(LSE2_ENTRIES_VA))
    w4, w8 = LSE2_COPYOUT_VA, LSE2_COPYOUT_VA + 0x20
    fresh = (call == enc_bl(LSE2_CALL_VA, LSE2_ALIGN_FAULT_VA) and kfault == LSE2_KFAULT_ORIG
             and entries == lse2_entries(((w4, w4 + 4), (w8, w8 + 4))))
    if not fresh:
        def in_shim(va: int | None) -> bool:
            return va is not None and SHIM_VA <= va < FLAGM_FAST_VA

        start, end = (LSE2_TABLE_VA + v for v in entries[3:5])
        if not (allow_already_patched and call >> 26 == 0x25 and in_shim(branch_target(LSE2_CALL_VA, call))
                and kfault >> 26 == 0x05 and in_shim(branch_target(LSE2_KFAULT_VA, kfault))
                and in_shim(start) and in_shim(end) and entries == lse2_entries(((w4, w8 + 4), (start, end)))):
            raise RuntimeError(f"unexpected alignment-fault call {call:#010x}, kernel fault check {kfault:#010x} "
                               f"or fault table entries {[hex(v) for v in entries]}")
    wr32(kc, LSE2_CALL_VA, enc_bl(LSE2_CALL_VA, syms["malum_lse2_align_fault"]))
    wr32(kc, LSE2_KFAULT_VA, enc_b(LSE2_KFAULT_VA, syms["malum_lse2_kernel_fault"]))
    struct.pack_into("<6q", kc, off(LSE2_ENTRIES_VA),
                     *lse2_entries(((w4, w8 + 4), (syms["malum_lse2_start"], syms["malum_lse2_end"]))))
    return fresh


# AppleImage4::start -> kmod_expert_finalize waits forever for IOAESAccelerator. The driver then never finishes
# starting, so IOKit never goes quiet, and InterfaceNamer (configd) times out after 240 s. The call goes to
# image4_gate.S instead, which leaves the function out unless the boot-arg malum_image4_wait=1 asks for it.
# Left out with it: Image4's boot UUID and nonces, which were never set behind the endless wait either.
IMAGE4_FINALIZE_CALL_VA = 0xFFFFFE000844379C
PE_PARSE_BOOT_ARGN_VA = 0xFFFFFE000A7F6874
IMAGE4_GATE_CALLEES: dict[str, tuple[int, tuple[int, ...]]] = {  # symbol in image4_gate.S: (VA, first words)
    "image4_finalize": (0xFFFFFE0008450BC0, (0xD503245F, 0xD503237F)),  # bti c; pacibsp
    "image4_parse_boot_argn": (PE_PARSE_BOOT_ARGN_VA, (0xAA0203E3, 0xAA0103E2)),  # mov x3, x2; mov x2, x1
}


def link_image4_gate(work: Path) -> tuple[bytes, dict[str, int]]:
    """Assemble and link image4_gate.S at IMAGE4_GATE_VA; return its code and its global symbols."""
    return link_slot(work, "image4_gate", IMAGE4_GATE_VA, IMAGE4_GATE_SLOT,
                     {name: va for name, (va, _) in IMAGE4_GATE_CALLEES.items()})


def ensure_image4_gate(
    kc: bytearray, code: bytes, syms: dict[str, int], *, allow_already_patched: bool = False
) -> bool:
    """Install image4_gate.S at IMAGE4_GATE_VA and point AppleImage4::start's call at it.

    Returns True if the call was newly patched. With allow_already_patched (--reinject) a call into the slot is
    re-pointed, and the NOP that older injections left there is replaced."""
    va = IMAGE4_FINALIZE_CALL_VA
    for name, (fn, words) in IMAGE4_GATE_CALLEES.items():
        if struct.unpack_from(f"<{len(words)}I", kc, off(fn)) != words:
            raise RuntimeError(f"{name} @ {fn:#x} is not the 26B131 function")
    got = rd32(kc, va)
    tgt = branch_target(va, got)
    ours = tgt is not None and IMAGE4_GATE_VA <= tgt < FLAGM_FAST_VA and got >> 26 == 0x25
    if got != enc_bl(va, IMAGE4_GATE_CALLEES["image4_finalize"][0]) and not (
        allow_already_patched and (ours or got == NOP_INSN)
    ):
        raise RuntimeError(f"unexpected instruction at {va:#x}: {got:#010x}")
    kc[off(IMAGE4_GATE_VA):off(FLAGM_FAST_VA)] = code + b"\0" * (IMAGE4_GATE_SLOT - len(code))
    wr32(kc, va, enc_bl(va, syms["image4_gate"]))
    return not ours


# _darwin_el2_entangle_nonce answers EAGAIN while IOAESAccelerator, which the Pi does not have, is missing. XNU's
# sysctl calls a handler again for as long as it answers EAGAIN, so one request for a nonce proposal (mobileassetd
# makes one when it has mounted an update) kept a core busy in the kernel for good and filled the serial log. It
# answers ENOSYS instead, as AppleImage4 does for chips that cannot entangle. The request still fails: no nonce is made.
IMAGE4_ENTANGLE_FN = (0xFFFFFE0008451E54, (0xD503245F, 0xD503237F))  # bti c; pacibsp
IMAGE4_NO_AES_VA = 0xFFFFFE0008451F94
IMAGE4_NO_AES_ORIG = (0x52800473, 0xF90003F3)  # mov w19, #EAGAIN; str x19, [sp] (for the log line)
IMAGE4_NO_AES_NEW = 0x528009D3  # mov w19, #ENOSYS


def ensure_image4_no_aes(kc: bytearray, *, allow_already_patched: bool = False) -> bool:
    """Make a nonce request without the AES accelerator fail for good. Returns True if newly patched."""
    fn, words = IMAGE4_ENTANGLE_FN
    first, log = (rd32(kc, IMAGE4_NO_AES_VA + 4 * i) for i in range(2))
    done = allow_already_patched and first == IMAGE4_NO_AES_NEW
    if (struct.unpack_from("<2I", kc, off(fn)) != words or log != IMAGE4_NO_AES_ORIG[1]
            or not (done or first == IMAGE4_NO_AES_ORIG[0])):
        raise RuntimeError(f"unexpected nonce code at {IMAGE4_NO_AES_VA:#x}: {first:#010x} {log:#010x}")
    wr32(kc, IMAGE4_NO_AES_VA, IMAGE4_NO_AES_NEW)
    return not done


def parse_csr_config(spec: str, *, allow_kernel_debugger: bool = False) -> int:
    """Parse a CSR value from a preset name, integer literal, or flag list."""
    raw = spec.strip()
    if not raw:
        raise ValueError("empty CSR configuration")

    low = raw.lower()
    if low in CSR_PRESETS:
        val = CSR_PRESETS[low]
    else:
        try:
            val = int(raw, 0)
        except ValueError:
            val = 0
            tokens = [tok.strip().lower() for tok in raw.replace("|", ",").replace("+", ",").split(",")]
            if not tokens or any(not tok for tok in tokens):
                raise ValueError(f"invalid CSR configuration: {spec!r}")
            for tok in tokens:
                norm = tok.replace("-", "_")
                if norm.startswith("csr_allow_"):
                    norm = norm[len("csr_allow_"):]
                if norm in CSR_BITS:
                    val |= CSR_BITS[norm]
                elif norm in CSR_PRESETS:
                    val |= CSR_PRESETS[norm]
                else:
                    try:
                        val |= int(tok, 0)
                    except ValueError as exc:
                        known = ", ".join(sorted(CSR_PRESETS)) + " | " + ", ".join(CSR_BITS)
                        raise ValueError(f"unknown CSR flag {tok!r} (expected hex/int or: {known})") from exc

    if not (0 <= val <= 0xFFFFFFFF):
        raise ValueError(f"CSR value out of 32-bit range: {val:#x}")
    if (val & CSR_FORBIDDEN_MASK) and not allow_kernel_debugger:
        raise ValueError(
            f"CSR value {val:#x} sets CSR_ALLOW_KERNEL_DEBUGGER ({CSR_ALLOW_KERNEL_DEBUGGER:#x}), "
            "which causes debug=0x14e to hang boot (pass --allow-kernel-debugger to override)"
        )
    return val


def format_csr_flags(value: int) -> str:
    """Format a csr_active_config bitmask as human-readable flag names."""
    if value == 0:
        return "none (SIP fully enforced)"
    names = [name for name, mask in CSR_BITS.items() if value & mask]
    known_mask = 0
    for mask in CSR_BITS.values():
        known_mask |= mask
    unknown = value & ~known_mask
    if unknown:
        names.append(f"unknown:{unknown:#x}")
    return ",".join(names)


def read_csr_config(kc: bytes | bytearray) -> int:
    """Read the patched csr_active_config global from a vma2 kernelcache."""
    return struct.unpack_from("<I", kc, off(CSR_ACTIVE_CONFIG_VA))[0]


def patch_csr_config(kc: bytearray, csr_config: int, *, reinject: bool = False) -> None:
    """Set csr_active_config and ensure csr_bootstrap does not zero it."""
    if not (0 <= csr_config <= 0xFFFFFFFF):
        raise ValueError(f"CSR value out of 32-bit range: {csr_config:#x}")
    got = rd32(kc, CSR_BOOTSTRAP_ZERO_VA)
    if reinject:
        if got != NOP_INSN:
            raise RuntimeError(
                f"unexpected instruction at csr_bootstrap {CSR_BOOTSTRAP_ZERO_VA:#x}: "
                f"{got:#010x} != {NOP_INSN:#010x} (expected prior NOP patch)"
            )
    else:
        if got != CSR_BOOTSTRAP_ZERO_ORIG:
            raise RuntimeError(
                f"unexpected instruction at csr_bootstrap {CSR_BOOTSTRAP_ZERO_VA:#x}: "
                f"{got:#010x} != {CSR_BOOTSTRAP_ZERO_ORIG:#010x}"
            )
        wr32(kc, CSR_BOOTSTRAP_ZERO_VA, NOP_INSN)
    struct.pack_into("<I", kc, off(CSR_ACTIVE_CONFIG_VA), csr_config)


def one_time_patches(
    kc: bytearray,
    halt_va: int,
    hw_crypt: bytes,
    csr_config: int = CSR_BASELINE,
) -> None:
    """Boot patches applied once to a fresh kernelcache (not shim relocation)."""
    def patch(va: int, expect: int, new_words: tuple[int, ...]) -> None:
        got = rd32(kc, va)
        if got != expect:
            raise RuntimeError(f"unexpected instruction at {va:#x}: {got:#010x} != {expect:#010x}")
        struct.pack_into(f"<{len(new_words)}I", kc, off(va), *new_words)

    # Deferred IPIs on AppleARMGICv2: cbnz w2, panic -> nop (immediate SGI #1); cancelDeferredIPI -> ret
    patch(0xFFFFFE0007FB0574, 0x35000242, (0xD503201F,))
    wr32(kc, 0xFFFFFE0007FB1408, 0xD65F03C0)
    # Standard ARM GICv2m MSI_TYPER (bit 31 clear) accepted by AppleVirtualPlatformPCIEMSIController
    patch(0xFFFFFE0008AACA64, 0x36F80468, (0xD503201F,))
    # IOPCIDevice::extendedFindPCICapability: always walk the real capability list
    patch(0xFFFFFE000952D1B8, 0xB40002C9, (0x14000016,))
    # SECURITY: SIP configuration (default csr_active_config = 0x1ff7; bit 3 / 0x8 stays off because
    # debug=0x14e otherwise hangs boot), sealed-root hash authentication off, and the mandatory sealed
    # root snapshot lookup skipped. csr_bootstrap zeroes csr_active_config before reading
    # /chosen/asmb/lp-sip0 (absent here), so patch_csr_config NOPs that store as well.
    patch_csr_config(kc, csr_config, reinject=False)
    patch(0xFFFFFE0009BCC3EC, 0xD503237F, (0x52800000, 0xD65F03C0))
    patch(0xFFFFFE0009BD431C, 0x360016C0, (0xD503201F,))
    # __darwin_trap_ignition_get_blob: return ENOENT instead of waiting forever for an AVP/SEP blob
    patch(0xFFFFFE000844C74C, 0xD503237F, (0x52800040, 0xD65F03C0))
    # SECURITY: cs_validate_page accepts pages the shim rewrote in place (it would otherwise mark them
    # tainted and fail with EBADMACHO). This also hides any other modification of those pages.
    patch(0xFFFFFE000A52FE20, 0x340003C0, (0x1400001E,))
    # waitQuiet timeouts shortened (di_root_ramfile_init -1 -> ~1 s, post-mountroot 30 s -> ~1 s)
    patch(0xFFFFFE000A7BD7C0, 0x92800001, (0xD2A80001,))
    patch(0xFFFFFE000A7E811C, 0xD2958001, (0xD2A80001, 0xD503201F, 0xD503201F))
    # Skip blocking SecureRootName/xART callback and ARV rootvp check (ephemeral RestoreRamDisk)
    patch(0xFFFFFE000A474EDC, 0x940D1D9F, (0xD503201F,))
    patch(0xFFFFFE000A475128, 0x35004168, (0xD503201F,))
    # AppleKeyStore::secureRoot -> false: late_init otherwise blocks holding the workloop, hanging every IOServiceOpen
    patch(0xFFFFFE00089AE00C, 0xD503237F, (0x52800000, 0xD65F03C0))
    # AppleVPKeyStore _avp_late_init: skip the unbounded wait for AppleVirtualPlatformSealedRegisters (no Pi equivalent)
    patch(0xFFFFFE00089A86A8, 0xF0FF52A0, (enc_b(0xFFFFFE00089A86A8, 0xFFFFFE00089A878C),))
    # AppleVPKeyStore _xart_{seed,seed_storage,seed_status,locker}_call: callPlatformFunction waitForFunction 1 -> 0
    for va in (0xFFFFFE00089A8B48, 0xFFFFFE00089A8BDC, 0xFFFFFE00089A8C70, 0xFFFFFE00089A8D04):
        patch(va, 0x52800022, (0x52800002,))
    # SECURITY: AppleVirtualPlatformXART keeps xART seeds in memory only, with an all-zero derivation key:
    # skip initialize_key, load and save, which wait forever for IOAESAccelerator and AppleNVMeEAN (absent
    # on BCM2712) under the xART gate and hang every AppleKeyStore client
    for va, expect in ((0xFFFFFE0008AAE410, 0x97FFFC78), (0xFFFFFE0008AAE428, 0x97FFFCD0),
                       (0xFFFFFE0008AAE4C8, 0x97FFFD7D)):
        patch(va, expect, (0xD503201F,))
    # SECURITY: AppleVPKeyStore _hw_crypt waits forever for IOAESAccelerator; replace it with software
    # AES keyed by a fixed UID baked into hw_crypt.S, so keybag protection is not device-unique
    patch(HW_CRYPT_VA, 0xD503245F, struct.unpack(f"<{len(hw_crypt) // 4}I", hw_crypt))
    patch(halt_va, 0xD503237F, HALT_PSCI)  # pacibsp
    # filt_wlupdate(): dispatch_sync()'s guess of a queue's owner (fflags 0x200) is taken even beside a
    # request for a thread. The thread then comes, is given no event and leaves, and the waiters hang.
    # Take the guess only when nothing was asked for: request state (+0xb3) and its QoS (+0xb6) both 0.
    for va, expect in ((0xFFFFFE000A49EFB0, 0x3942CE88), (0xFFFFFE000A49EFB8, 0x54000721),
                       (0xFFFFFE000A49EFBC, 0xF8498288), (0xFFFFFE000A49EFC0, 0xF100011F)):
        if (got := rd32(kc, va)) != expect:
            raise RuntimeError(f"unexpected instruction at {va:#x}: {got:#010x} != {expect:#010x}")
    patch(0xFFFFFE000A49EFB4, 0x7100151F, (0x3942DA8A, 0x2A0A0108, 0x35FFFCA8, 0x14000039))
    # AppleFairplayTextCrypter::start -> false instead of a 30 s FairPlayIOKit wait per IOResources pass
    ensure_text_crypter_stub(kc)
    ensure_translated_impdef_inline(kc)
    ensure_rosetta_aot_supplement(kc)


def build_parser() -> argparse.ArgumentParser:
    work_default = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--kc-in", type=Path, default=work_default / "vma2_arm64.img")
    ap.add_argument("--kc-out", type=Path, default=work_default / "vma2_arm64_e.img")
    ap.add_argument("--work-dir", type=Path, default=work_default)
    ap.add_argument("--reinject", action="store_true",
                    help="replace the shim in a kernelcache that already has one injected")
    ap.add_argument(
        "--csr-config",
        default=None,
        help=(
            "csr_active_config bitmask (hex/int), preset (baseline=0x1ff7, minimal=0x802, strict=0x0), "
            "or comma-separated CSR_ALLOW_* flag names. Defaults to 0x1ff7 on fresh inject; on --reinject "
            "updates csr_active_config only when explicitly passed."
        ),
    )
    ap.add_argument(
        "--allow-kernel-debugger",
        action="store_true",
        help="permit CSR_ALLOW_KERNEL_DEBUGGER (0x8), which is rejected by default because debug=0x14e hangs boot",
    )
    ap.add_argument(
        "--uart",
        choices=("pl011", "dw8250"),
        default="pl011",
        help="serial console register model for XNU pe_serial_functions (default: pl011; dw8250 for 32-bit DW-APB-UART)",
    )
    ap.add_argument(
        "--mpidr-16bit",
        action="store_true",
        help="widen LowResetVectorBase secondary CPU MPIDR mask from #0xff to #0xffff for MT=1 multi-cluster SoCs",
    )
    ap.add_argument(
        "--gicv3-ns",
        action="store_true",
        help="route pe_fiq_init and sleh_irq through Non-Secure GICv3 (GICD_CTLR.DS==0) Group 1 NS vtimer hooks",
    )
    return ap


def main(argv: list[str] | None = None) -> None:
    ap = build_parser()
    args = ap.parse_args(argv)

    csr_override: int | None = None
    if args.csr_config is not None:
        try:
            csr_override = parse_csr_config(
                args.csr_config, allow_kernel_debugger=args.allow_kernel_debugger
            )
        except ValueError as exc:
            ap.error(str(exc))

    shim, syms = compile_shim(args.work_dir, gicv3_ns=args.gicv3_ns, dw8250_uart=(args.uart == "dw8250"))
    cache_code, cache_syms = link_cache_support(args.work_dir)
    flagm_code, flagm_syms = link_flagm_fast(args.work_dir, syms)
    gate_code, gate_syms = link_image4_gate(args.work_dir)
    kc = bytearray(args.kc_in.read_bytes())
    if args.reinject:
        old_end = check_injected(kc)
        check_sleh_fiq_layout(kc)
        check_reinject_opt_in_flags(
            kc, old_end=old_end, gicv3_ns=args.gicv3_ns, uart_mode=args.uart, mpidr_16bit=args.mpidr_16bit
        )
        kc[off(SHIM_VA):off(old_end)] = b"\0" * (old_end - SHIM_VA)
        install(kc, shim, syms, gicv3_ns=args.gicv3_ns)
        halt_va, halt_patched = ensure_halt_psci(kc, allow_already_patched=True)
        print(f"[EL1-SHIM] halt_all_cpus @ {halt_va:#x}: {'patched' if halt_patched else 'already patched'} (PSCI)")
        tc_patched = ensure_text_crypter_stub(kc, allow_already_patched=True)
        print(f"[EL1-SHIM] AppleFairplayTextCrypter::start @ {TEXT_CRYPTER_START_VA:#x}: "
              f"{'patched' if tc_patched else 'already patched'} (return false)")
        n = ensure_translated_impdef_inline(kc, allow_already_patched=True)
        print(f"[EL1-SHIM] translated-thread IMPDEF accesses: {n} of {len(TRANSLATED_IMPDEF_SITES)} sites newly inlined")
        aot_patched = ensure_rosetta_aot_supplement(kc, allow_already_patched=True)
        print(f"[EL1-SHIM] AMFI AOT supplement policy @ {AMFI_SUPPL_POLICY_CALL_VA:#x}: "
              f"{'patched' if aot_patched else 'already patched'} (AMFI-signed AOT for trust-cached files)")
        if csr_override is not None:
            patch_csr_config(kc, csr_override, reinject=True)
        active_csr = read_csr_config(kc)
    else:
        active_csr = CSR_BASELINE if csr_override is None else csr_override
        check_fresh(kc)
        install(kc, shim, syms, gicv3_ns=args.gicv3_ns)
        one_time_patches(
            kc,
            find_function_by_strings(bytes(kc), HALT_STRINGS),
            assemble_hw_crypt(args.work_dir),
            csr_config=active_csr,
        )
    if args.uart == "dw8250":
        uart_patched = ensure_uart_hooks(kc, syms, uart_mode=args.uart, allow_already_patched=args.reinject)
        print(f"[EL1-SHIM] DW-8250 UART console: redirected {uart_patched} PL011 pe_serial_functions")
    if args.mpidr_16bit:
        ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True, allow_already_patched=args.reinject)
        print(f"[EL1-SHIM] LowResetVectorBase @ {LOW_RESET_MPIDR_VA + 4:#x}: MPIDR mask widened #0xff -> #0xffff")
    cache_new = ensure_cache_support(kc, cache_code, cache_syms, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] A76 cache maintenance: {len(cache_code)} B @ {CACHE_VA:#x}, "
          f"{cache_new} of {len(CACHE_HOOKS) + len(CACHE_PATCHES)} sites newly patched")
    flagm_new = ensure_flagm_fast(kc, flagm_code, flagm_syms, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] EL0 vector fast path (FlagM, FJCVTZS, FRINTTS): {len(flagm_code)} B @ {FLAGM_FAST_VA:#x}, "
          f"EL0 sync vector {'newly patched' if flagm_new else 'already patched'} "
          "(malum_flagm_patch=0 turns it off)")
    pac_new = ensure_pac_key_inline(kc, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] PAC key switches @ {PAC_KEY_FN_VA:#x}: {'newly patched' if pac_new else 'already patched'}")
    switch_new = ensure_pac_switch_inline(kc, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] PAC keys at a context switch, {len(PAC_SWITCH_BLOCKS)} places: "
          f"{'newly patched' if switch_new else 'already patched'}")

    lse2_new = ensure_lse2(kc, syms, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] unaligned atomics inside 16 bytes: alignment faults @ {LSE2_CALL_VA:#x} "
          f"{'newly patched' if lse2_new else 'already patched'}")
    gate_new = ensure_image4_gate(kc, gate_code, gate_syms, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] AppleImage4 start: {len(gate_code)} B @ {IMAGE4_GATE_VA:#x}, call "
          f"{'newly patched' if gate_new else 'already patched'}, no wait for IOAESAccelerator "
          "(malum_image4_wait=1 brings it back)")
    aes_new = ensure_image4_no_aes(kc, allow_already_patched=args.reinject)
    print(f"[EL1-SHIM] AppleImage4 nonces without IOAESAccelerator @ {IMAGE4_NO_AES_VA:#x}: ENOSYS, "
          f"{'newly patched' if aes_new else 'already patched'}")

    tmp = args.kc_out.with_name(args.kc_out.name + ".tmp")
    tmp.write_bytes(kc)
    os.replace(tmp, args.kc_out)
    tramp = (SHIM_VA + len(shim) + 63) & ~63
    print(f"[EL1-SHIM] {len(shim)} B @ {SHIM_VA:#x}, trampolines @ {tramp:#x}, "
          f"csr={active_csr:#x} ({format_csr_flags(active_csr)}), "
          f"{'reinjected' if args.reinject else 'injected'} -> {args.kc_out}")


if __name__ == "__main__":
    main()
