#!/usr/bin/env python3
"""
Boot 26 full kernel patcher (starting cleanly from kernel_2712.boot12.img):
  1. Recompile & re-inject pure-EL1 malum_arm64e_el1_shim.c with FEAT_SHA3
     (EOR3 / BCAX / RAX1 / XAR) emulation at 0xfffffe0008d80000 + update all 7
     GICv2/EL1-shim trampolines (preserving all Boot 12 trustcache/kexts!).
  2. Patch com.apple.driver.AppleVPKeyStore:
     a) _avp_late_init+0x74 (0xfffffe00089a86a8): skip waitForMatchingService("AppleVirtualPlatformSealedRegisters", -1)
     b) _hw_crypt (0xfffffe00089a88e0): clean-room in-kernel corecrypto AES-256-CBC (replaces infinite IOAESAccelerator wait)
     c) _xart_seed_call+0x6c         (0xfffffe00089a8b48): callPlatformFunction waitForFunction=1 -> 0
     d) _xart_seed_storage_call+0x6c (0xfffffe00089a8bdc): callPlatformFunction waitForFunction=1 -> 0
     e) _xart_seed_status_call+0x6c  (0xfffffe00089a8c70): callPlatformFunction waitForFunction=1 -> 0
     f) _xart_locker_call+0x6c       (0xfffffe00089a8d04): callPlatformFunction waitForFunction=1 -> 0
"""
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

TFTP_DIR   = Path(os.environ.get("MALUM_TFTP_DIR", "build/tftp"))
SHIM_SRC   = Path(__file__).resolve().parents[3] / "core/kernel/malum_el1_shim.c"
SRC_IMG    = TFTP_DIR / "kernel_2712.boot12.img"
OUT_IMG    = TFTP_DIR / "kernel_2712.boot32.img"
ACTIVE_IMG = TFTP_DIR / "kernel_2712.img"

FILESET_OFF = 0x81C40
VIRT_BASE   = 0xFFFFFE0007004000
SHIM_VA     = 0xFFFFFE0008D80000
SHIM_MAX_SZ = 0x8000
HOOK_VA     = 0xFFFFFE000A0A450C
RET_OK_VA   = 0xFFFFFE000A0A4C7C
FALL_VA     = 0xFFFFFE000A0A4534

VA_AVP_LATE_INIT_PATCH    = 0xFFFFFE00089A86A8
VA_AVP_LATE_INIT_EPILOGUE = 0xFFFFFE00089A878C
VA_HW_CRYPT               = 0xFFFFFE00089A88E0
SZ_HW_CRYPT               = 0x1E0
VA_AES_ENC_KEY256         = 0xFFFFFE000A6B6C30
VA_AES_DEC_KEY256         = 0xFFFFFE000A6B6CC4
VA_AES_ENC_CBC            = 0xFFFFFE000A6B6850
VA_AES_DEC_CBC            = 0xFFFFFE000A6B69F0


def va_to_fo(va: int) -> int:
    return FILESET_OFF + (va - VIRT_BASE)


def enc_bl(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25), f"BL out of range: {tgt-pc:#x}"
    return 0x94000000 | (d & 0x3FFFFFF)


def enc_b(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25), f"B out of range: {tgt-pc:#x}"
    return 0x14000000 | (d & 0x3FFFFFF)


def enc_cbz_w0(pc: int, tgt: int) -> int:
    d = (tgt - pc) >> 2
    assert -(1 << 18) <= d < (1 << 18)
    return 0x34000000 | ((d & 0x7FFFF) << 5)


ASM_HW_CRYPT = r"""
.text
.global _hw_crypt
_hw_crypt:
    bti     c
    pacibsp
    tst     w4, #0xf
    b.eq    1f
    mov     w0, #0
    ret
1:
    cbnz    w4, 2f
    mov     w0, #1
    ret
2:
    sub     sp, sp, #0x180
    stp     x21, x22, [sp, #0x150]
    stp     x19, x20, [sp, #0x160]
    stp     x29, x30, [sp, #0x170]
    add     x29, sp, #0x170

    mov     w19, w0
    cmp     w19, #0
    csel    x20, x2, x3, ne
    csel    x21, x3, x2, ne
    lsr     w22, w4, #4

    stp     xzr, xzr, [sp, #0x140]
    cbz     x1, 3f
    ldp     x8, x9, [x1]
    stp     x8, x9, [sp, #0x140]
3:
    adr     x0, uid_key
    mov     x1, sp
    cbz     w19, do_decrypt

do_encrypt:
.global bl_enc_key
bl_enc_key:
    nop
    mov     x0, x20
    add     x1, sp, #0x140
    mov     w2, w22
    mov     x3, x21
    mov     x4, sp
.global bl_enc_cbc
bl_enc_cbc:
    nop
    b       done

do_decrypt:
.global bl_dec_key
bl_dec_key:
    nop
    mov     x0, x20
    add     x1, sp, #0x140
    mov     w2, w22
    mov     x3, x21
    mov     x4, sp
.global bl_dec_cbc
bl_dec_cbc:
    nop

done:
    cmp     w0, #0
    cset    w0, eq

    ldp     x29, x30, [sp, #0x170]
    ldp     x19, x20, [sp, #0x160]
    ldp     x21, x22, [sp, #0x150]
    add     sp, sp, #0x180
    ret

    .balign 16
uid_key:
    .ascii  "RavynOS-Pi5-BCM2712-AKS-UID-Key!"
"""


def compile_el1_shim():
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        ld_script = td / "el1_shim.ld"
        ld_script.write_text(f"""
ENTRY(malum_arm64e_el1_shim)
SECTIONS {{
  . = {SHIM_VA:#x};
  .text : {{ *(.text.entry) *(.text.gicv2) *(.text*) *(.rodata*) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
""")
        elf = td / "malum_el1_shim.elf"
        binp = td / "malum_el1_shim.bin"
        subprocess.run([
            "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-O2",
            "-mcpu=cortex-a76", "-mgeneral-regs-only", "-ffixed-x18", "-fno-pic", "-fno-stack-protector",
            "-Wl,-T," + str(ld_script), str(SHIM_SRC), str(SHIM_SRC.with_name("fcma_fp.S")),
            str(SHIM_SRC.with_name("lse2_ops.S")), "-o", str(elf)
        ], check=True)
        sec_out = subprocess.check_output(["aarch64-linux-gnu-objdump", "-h", str(elf)], text=True)
        for line in sec_out.splitlines():
            if any(x in line for x in (".data ", ".bss ")):
                raise RuntimeError("EL1 shim must be RX-only! Found: " + line)
        syms = {}
        for line in subprocess.check_output(["aarch64-linux-gnu-nm", str(elf)], text=True).splitlines():
            parts = line.split()
            if len(parts) >= 3:
                syms[parts[2]] = int(parts[0], 16)
        subprocess.run(["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf), str(binp)], check=True)
        shim_bytes = binp.read_bytes()
    assert 0 < len(shim_bytes) <= SHIM_MAX_SZ - 256, f"Shim too large: {len(shim_bytes)}"
    print(f"[BOOT26] Compiled pure-EL1 arm64e+SHA3+GICv2 shim: {len(shim_bytes)} bytes @ {SHIM_VA:#x}")
    return shim_bytes, syms


def assemble_hw_crypt() -> bytes:
    with tempfile.TemporaryDirectory() as td:
        s_path = os.path.join(td, "hw_crypt.S")
        o_path = os.path.join(td, "hw_crypt.o")
        b_path = os.path.join(td, "hw_crypt.bin")
        with open(s_path, "w") as f:
            f.write(ASM_HW_CRYPT)
        subprocess.check_call(["aarch64-linux-gnu-as", "-march=armv8.5-a", s_path, "-o", o_path])
        subprocess.check_call(["aarch64-linux-gnu-objcopy", "-O", "binary", "-j", ".text", o_path, b_path])
        syms = {}
        for line in subprocess.check_output(["aarch64-linux-gnu-nm", o_path], text=True).splitlines():
            parts = line.split()
            if len(parts) == 3:
                syms[parts[2]] = int(parts[0], 16)
        code = bytearray(open(b_path, "rb").read())
    assert len(code) <= SZ_HW_CRYPT
    for sym, target in [
        ("bl_enc_key", VA_AES_ENC_KEY256),
        ("bl_enc_cbc", VA_AES_ENC_CBC),
        ("bl_dec_key", VA_AES_DEC_KEY256),
        ("bl_dec_cbc", VA_AES_DEC_CBC),
    ]:
        off = syms[sym]
        struct.pack_into("<I", code, off, enc_bl(VA_HW_CRYPT + off, target))
    while len(code) < SZ_HW_CRYPT:
        code += struct.pack("<I", 0xD503201F)
    return bytes(code)


def main():
    shim_bytes, syms = compile_el1_shim()
    hw_bytes = assemble_hw_crypt()

    img = bytearray(SRC_IMG.read_bytes())

    # 1. Inject new EL1 shim + trampolines at SHIM_VA
    shim_fo = va_to_fo(SHIM_VA)
    # Zero entire SHIM_MAX_SZ region with NOPs first so no stale code remains
    for o in range(0, SHIM_MAX_SZ, 4):
        struct.pack_into("<I", img, shim_fo + o, 0xD503201F)
    img[shim_fo : shim_fo + len(shim_bytes)] = shim_bytes

    # Re-link sleh_synchronous hook
    hook_insns = [
        0xAA1303E0,
        0x2A1403E1,
        enc_bl(HOOK_VA + 8, syms["malum_arm64e_el1_shim"]),
        enc_cbz_w0(HOOK_VA + 12, RET_OK_VA),
        enc_b(HOOK_VA + 16, FALL_VA),
    ]
    for i, insn in enumerate(hook_insns):
        struct.pack_into("<I", img, va_to_fo(HOOK_VA) + i * 4, insn)

    # Re-link GICv2/v3 trampolines right after shim_bytes
    tramp_va = (SHIM_VA + len(shim_bytes) + 63) & ~63

    pe_va = 0xFFFFFE000A7F7B24
    pe_tramp = tramp_va
    pe_code = [
        enc_bl(pe_tramp + 0, syms["malum_gicv2_pe_fiq_init"]),
        enc_cbz_w0(pe_tramp + 4, pe_tramp + 12),
        enc_b(pe_tramp + 8, 0xFFFFFE000A7F7C88),
        0xD53800A8,
        enc_b(pe_tramp + 16, pe_va + 4),
    ]
    for i, insn in enumerate(pe_code):
        struct.pack_into("<I", img, va_to_fo(pe_tramp) + i * 4, insn)
    struct.pack_into("<I", img, va_to_fo(pe_va), enc_b(pe_va, pe_tramp))
    tramp_va += 32

    iar_va = 0xFFFFFE000A0A81B0
    iar_tramp = tramp_va
    iar_code = [
        0xF81F0FFE,
        enc_bl(iar_tramp + 4, syms["malum_gic_read_iar0"]),
        0xAA0003F4,
        0xF84107FE,
        0xD65F03C0,
    ]
    for i, insn in enumerate(iar_code):
        struct.pack_into("<I", img, va_to_fo(iar_tramp) + i * 4, insn)
    struct.pack_into("<I", img, va_to_fo(iar_va), enc_bl(iar_va, iar_tramp))
    tramp_va += 32

    eoir_va = 0xFFFFFE000A0A81D0
    eoir_tramp = tramp_va
    eoir_code = [
        0xF81F0FFE,
        0xAA1403E0,
        enc_bl(eoir_tramp + 8, syms["malum_gic_write_eoir0"]),
        0xF84107FE,
        0xD65F03C0,
    ]
    for i, insn in enumerate(eoir_code):
        struct.pack_into("<I", img, va_to_fo(eoir_tramp) + i * 4, insn)
    struct.pack_into("<I", img, va_to_fo(eoir_va), enc_bl(eoir_va, eoir_tramp))
    tramp_va += 32

    struct.pack_into("<I", img, va_to_fo(0xFFFFFE0007FB06CC), enc_b(0xFFFFFE0007FB06CC, syms["malum_gicv2_init_dist"]))
    struct.pack_into("<I", img, va_to_fo(0xFFFFFE0007FB0730), enc_b(0xFFFFFE0007FB0730, syms["malum_gicv2_init_cpu"]))

    irq_va = 0xFFFFFE000A0A7E38
    irq_tramp = tramp_va
    irq_code = [
        enc_bl(irq_tramp + 0, syms["malum_gicv2_sleh_irq_hook"]),
        0xB4000040,
        enc_b(irq_tramp + 8, 0xFFFFFE000A0A7E40),
        enc_b(irq_tramp + 12, 0xFFFFFE000A0A7E64),
    ]
    for i, insn in enumerate(irq_code):
        struct.pack_into("<I", img, va_to_fo(irq_tramp) + i * 4, insn)
    struct.pack_into("<I", img, va_to_fo(irq_va), enc_b(irq_va, irq_tramp))
    print(f"[BOOT26] Re-linked all 7 EL1-shim/GICv2 trampolines (end VA {tramp_va + 32:#x})")

    # 2a. Patch _avp_late_init skip AppleVirtualPlatformSealedRegisters infinite wait
    fo_late = va_to_fo(VA_AVP_LATE_INIT_PATCH)
    assert struct.unpack_from("<I", img, fo_late)[0] == 0xF0FF52A0
    struct.pack_into("<I", img, fo_late, enc_b(VA_AVP_LATE_INIT_PATCH, VA_AVP_LATE_INIT_EPILOGUE))
    print(f"[BOOT26] Patched _avp_late_init+0x74 @ {VA_AVP_LATE_INIT_PATCH:#x}")

    # 2b. Patch _hw_crypt with clean-room corecrypto AES-256-CBC
    fo_hw = va_to_fo(VA_HW_CRYPT)
    assert struct.unpack_from("<III", img, fo_hw) == (0xD503245F, 0xD503237F, 0xD102C3FF)
    img[fo_hw : fo_hw + SZ_HW_CRYPT] = hw_bytes
    print(f"[BOOT26] Patched _hw_crypt @ {VA_HW_CRYPT:#x} ({SZ_HW_CRYPT} bytes)")

    # 2c..f. Patch all 4 xART callPlatformFunction(..., waitForFunction=TRUE) -> waitForFunction=FALSE!
    for label, va in [
        ("_xart_seed_call+0x6c",         0xFFFFFE00089A8B48),
        ("_xart_seed_storage_call+0x6c", 0xFFFFFE00089A8BDC),
        ("_xart_seed_status_call+0x6c",  0xFFFFFE00089A8C70),
        ("_xart_locker_call+0x6c",       0xFFFFFE00089A8D04),
    ]:
        fo = va_to_fo(va)
        orig = struct.unpack_from("<I", img, fo)[0]
        assert orig == 0x52800022, f"{label} @ {va:#x}: expected 0x52800022, got {orig:#x}"
        struct.pack_into("<I", img, fo, 0x52800002)  # mov w2, #0 (waitForFunction = false)
        print(f"[BOOT27] Patched {label:30s} @ {va:#x}: mov w2, #1 -> mov w2, #0")

    # 3. Make AppleVirtualPlatformXART operate purely in RAM (skip NVMe EAN & IOAESAccelerator waits)
    #    initialize_key, load, and save are all void methods called by callPlatformFunctionGated;
    #    the actual xART locker get/set/delete/get_state routines operate on the in-memory linked list!
    for label, va in [
        ("AppleVirtualPlatformXART::initialize_key+4", 0xFFFFFE0008AAD5F4),
        ("AppleVirtualPlatformXART::load+4",           0xFFFFFE0008AAD76C),
        ("AppleVirtualPlatformXART::save+4",           0xFFFFFE0008AADAC0),
    ]:
        fo = va_to_fo(va)
        orig = struct.unpack_from("<I", img, fo)[0]
        assert orig == 0xD503237F, f"{label} @ {va:#x}: expected pacibsp (0xd503237f), got {orig:#x}"
        struct.pack_into("<I", img, fo, 0xD65F03C0)  # ret (keep bti c at +0)
        print(f"[BOOT29] Patched {label:44s} @ {va:#x}: pacibsp -> ret")

    # 4. Patch AppleKeyStore::secureRoot() (0xfffffe00089ae008) to return false immediately.
    #    AppleKeyStore::late_init() calls secureRoot() while holding AppleKeyStore::fWorkLoop,
    #    which calls AppleARMPE::callPlatformFunction("SecureRoot") and blocks forever waiting
    #    for the SecureRootName callback (bypassed for non-sealed bare-metal APFS roots).
    va_sr = 0xFFFFFE00089AE00C
    fo_sr = va_to_fo(va_sr)
    orig_sr = struct.unpack_from("<II", img, fo_sr)
    assert orig_sr == (0xD503237F, 0xA9BD57F6), f"Unexpected AppleKeyStore::secureRoot: {[hex(x) for x in orig_sr]}"
    struct.pack_into("<II", img, fo_sr, 0x52800000, 0xD65F03C0)  # mov w0, #0; ret
    print(f"[BOOT29] Patched AppleKeyStore::secureRoot+4 @ {va_sr:#x}: return false (0)")

    OUT_IMG.write_bytes(img)
    shutil.copy2(OUT_IMG, ACTIVE_IMG)
    print(f"[BOOT26] Wrote {OUT_IMG} and updated {ACTIVE_IMG} ({len(img):,} bytes)")


if __name__ == "__main__":
    main()
