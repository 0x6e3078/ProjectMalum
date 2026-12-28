"""Tests for Stage-1 EL2 identity-mapped D-cache around bulk copy64."""

import importlib.util
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
PACK_PATH = REPO_ROOT / "boards/raspberry-pi-5/boot/malum_pack.py"


def _load_pack():
    if str(PACK_PATH.parent) not in sys.path:
        sys.path.insert(0, str(PACK_PATH.parent))
    spec = importlib.util.spec_from_file_location("malum_pack_dcache_test", PACK_PATH)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestL1PageTableSpec(unittest.TestCase):
    def test_constants_and_alignment(self) -> None:
        mp = _load_pack()
        self.assertEqual(mp.STAGE1_PT_PA % 0x1000, 0, "L1 table must be 4 KiB aligned")
        self.assertGreaterEqual(mp.STAGE1_PT_PA, mp.MBOX_BUF_PA + 0x1000)
        self.assertLess(mp.STAGE1_PT_PA + 0x1000, mp.INITRD_STAGE_PA)

        # MAIR_EL2: Attr0 = 0xFF (Normal Outer/Inner WB Non-transient RW-Alloc), Attr1 = 0x00 (Device-nGnRnE)
        self.assertEqual(mp.STAGE1_MAIR_EL2 & 0xFF, 0xFF)
        self.assertEqual((mp.STAGE1_MAIR_EL2 >> 8) & 0xFF, 0x00)

        # TCR_EL2 (Non-VHE EL2): T0SZ=25 (39-bit VA), IRGN0=WBWA, ORGN0=WBWA, SH0=ISH, TG0=4K, PS=40b, RES1(31,23)
        tcr = mp.STAGE1_TCR_EL2
        self.assertEqual(tcr & 0x3F, 25)
        self.assertEqual((tcr >> 8) & 0x3, 0b01)
        self.assertEqual((tcr >> 10) & 0x3, 0b01)
        self.assertEqual((tcr >> 12) & 0x3, 0b11)
        self.assertEqual((tcr >> 14) & 0x3, 0b00)
        self.assertEqual((tcr >> 16) & 0x7, 0b010)
        self.assertEqual((tcr >> 23) & 1, 1)
        self.assertEqual((tcr >> 31) & 1, 1)

    def test_l1_descriptors_cover_4_8_16gb_dram_and_bcm2712_mmio(self) -> None:
        mp = _load_pack()
        descs = mp.stage1_l1_descriptors()
        self.assertEqual(len(descs), 512)

        # 0..15 GiB: Normal WB RW-Alloc DRAM (4/8/16 GB Pi 5)
        for i in range(16):
            d = descs[i]
            self.assertEqual(d & 0x3, 0b01, f"L1[{i}] must be valid block descriptor")
            self.assertEqual((d >> 2) & 0x7, 0, f"L1[{i}] must use MAIR AttrIndx=0 (Normal WB WA)")
            self.assertEqual((d >> 6) & 0x3, 0b01, f"L1[{i}] must be RW with AP[1]=1 (RES1 in EL2)")
            self.assertEqual((d >> 8) & 0x3, 0b11, f"L1[{i}] must be Inner Shareable")
            self.assertEqual((d >> 10) & 1, 1, f"L1[{i}] must set AF=1")
            self.assertEqual((d >> 54) & 1, 0, f"L1[{i}] must be executable for Stage-1 text")
            self.assertEqual((d >> 30) & 0x3FFFF, i, f"L1[{i}] must identity-map PA={i} GiB")

        # Spot-check all key DRAM addresses across 4/8/16 GB profiles
        for addr in (
            mp.STAGE_ADDR,
            mp.MBOX_BUF_PA,
            mp.STAGE1_PT_PA,
            mp.INITRD_STAGE_PA,
            mp.EL2_PA,
            mp.PHYS_BASE,
            mp.KC_PA,
            mp.DT_PA,
            mp.BA_PA,
            mp.RD_PA,
            mp.PHYS_BASE + mp.MEM_PROFILES[3] - 1,   # 4 GB Pi 5 top (~0xFEF03FFF)
            mp.PHYS_BASE + mp.MEM_PROFILES[7] - 1,   # 8 GB Pi 5 top (~0x1FEF03FFF)
            mp.PHYS_BASE + mp.MEM_PROFILES[15] - 1,  # 16 GB Pi 5 top (~0x3FEF03FFF)
        ):
            idx = addr >> 30
            self.assertEqual(descs[idx] & 0x3, 0b01)
            self.assertEqual((descs[idx] >> 2) & 0x7, 0)

        # 64..127 GiB (0x10_0000_0000 .. 0x1F_FFFF_FFFF): Device-nGnRnE, XN
        for i in range(64, 128):
            d = descs[i]
            self.assertEqual(d & 0x3, 0b01, f"L1[{i}] must be valid block descriptor")
            self.assertEqual((d >> 2) & 0x7, 1, f"L1[{i}] must use MAIR AttrIndx=1 (Device-nGnRnE)")
            self.assertEqual((d >> 6) & 0x3, 0b01)
            self.assertEqual((d >> 10) & 1, 1)
            self.assertEqual((d >> 54) & 1, 1, f"L1[{i}] MMIO must be XN=1")
            self.assertEqual((d >> 30) & 0x3FFFF, i)

        # Spot-check BCM2712 + RP1 MMIO addresses
        for mmio in (
            mp.ARM_IO_BASE,
            mp.VC_MBOX_PA,
            mp.CONSOLE_UART_PA["debug"],
            mp.CONSOLE_UART_PA["rp1"],
            0x107D208000,  # RNG200
            0x107FFF9000,  # GIC-400
            0x1F00100000,  # RP1 GEM
        ):
            idx = mmio >> 30
            self.assertEqual(descs[idx] & 0x3, 0b01)
            self.assertEqual((descs[idx] >> 2) & 0x7, 1)
            self.assertEqual((descs[idx] >> 54) & 1, 1)

        # Unmapped gaps must be strictly 0 (invalid)
        for i in (*range(16, 64), *range(128, 512)):
            self.assertEqual(descs[i], 0, f"L1[{i}] should be unmapped (0)")


class TestPackerWiringAndCli(unittest.TestCase):
    def test_cli_kill_switch(self) -> None:
        mp = _load_pack()
        p = mp.build_parser()
        self.assertTrue(p.parse_args([]).stage1_dcache)
        self.assertTrue(p.parse_args(["--stage1-dcache"]).stage1_dcache)
        self.assertFalse(p.parse_args(["--no-stage1-dcache"]).stage1_dcache)

    def test_copy_sequence_ordering_and_kill_switch(self) -> None:
        mp = _load_pack()
        on_asm = mp.stage1_dcache_copy_asm(0x20000, 0x100000, 0x200000, enabled=True)
        en = on_asm.index("bl      stage1_mmu_enable")
        cp_kc = on_asm.index("bl      copy64")
        fl_kc = on_asm.index("bl      stage1_dc_civac")
        cp_rd = on_asm.index("bl      copy64", fl_kc)
        fl_rd = on_asm.index("bl      stage1_dc_civac", cp_rd)
        dis = on_asm.index("bl      stage1_mmu_disable")
        self.assertTrue(en < cp_kc < fl_kc < cp_rd < fl_rd < dis)

        off_asm = mp.stage1_dcache_copy_asm(0x20000, 0x100000, 0x200000, enabled=False)
        self.assertNotIn("stage1_mmu_enable", off_asm)
        self.assertNotIn("stage1_dc_civac", off_asm)
        self.assertNotIn("stage1_mmu_disable", off_asm)
        self.assertEqual(off_asm.count("bl      copy64"), 2)

    def test_teardown_architectural_sequence(self) -> None:
        mp = _load_pack()
        helpers = mp.stage1_dcache_helpers_asm()
        dis_body = helpers.split("stage1_mmu_disable:", 1)[1]
        # Must clean barriers -> clear M|C -> barrier -> tlbi alle2 -> ic iallu -> barrier -> ret
        p_dsb1 = dis_body.index("dsb     sy")
        p_msr = dis_body.index("msr     sctlr_el2, x28", p_dsb1)
        p_dsb2 = dis_body.index("dsb     sy", p_msr)
        p_tlbi = dis_body.index("tlbi    alle2", p_dsb2)
        p_ic = dis_body.index("ic      iallu", p_tlbi)
        p_isb = dis_body.index("isb", p_ic)
        self.assertTrue(p_dsb1 < p_msr < p_dsb2 < p_tlbi < p_ic < p_isb)


class TestQemuEl2Execution(unittest.TestCase):
    def test_real_el2_mmu_copy64_and_clean_teardown_under_qemu(self) -> None:
        if not shutil.which("qemu-system-aarch64") or not shutil.which("aarch64-linux-gnu-gcc"):
            self.skipTest("qemu-system-aarch64 or aarch64-linux-gnu-gcc not available")
        mp = _load_pack()
        helpers = mp.stage1_dcache_helpers_asm()

        # Bare-metal EL2 test harness for QEMU -M virt,virtualization=on -cpu cortex-a76:
        # QEMU virt RAM starts at 0x40000000 (GiB 1 -> L1[1], Normal WB WA).
        # Kernel loaded at 0x40100000; page table at 0x40200000; src at 0x40300000; dst at 0x40400000 (64 KiB).
        # PL011 UART at 0x09000000 (used only while MMU is OFF, before enable and after teardown).
        harness = f"""
.section .text.boot, "ax"
.global _start
_start:
    msr     daifset, #0xf
    ldr     x20, =0x09000000            /* QEMU virt PL011 UART (must survive intact in x20) */
    ldr     x19, =0x40200000            /* pt_pa (4 KiB aligned) */

    /* Confirm we are at EL2 (CurrentEL == 0x8) */
    mrs     x0, CurrentEL
    cmp     x0, #0x8
    b.ne    fail_el

    /* Save initial SCTLR_EL2 in x21 */
    mrs     x21, sctlr_el2
    bic     x21, x21, #(1 << 0)
    bic     x21, x21, #(1 << 2)

    /* Fill 64 KiB src @ 0x40300000 with deterministic pattern, poison dst @ 0x40400000 */
    ldr     x0, =0x40300000
    ldr     x1, =0x40400000
    mov     x2, #0x10000
    ldr     x3, =0xa5a5000000000000
    ldr     x4, =0xdeadbeefdeadbeef
fill_loop:
    orr     x5, x3, x2
    str     x5, [x0], #8
    str     x4, [x1], #8
    subs    x2, x2, #8
    b.ne    fill_loop
    dsb     sy

    /* 1. Enable EL2 Stage-1 identity-mapped MMU + D-cache */
    mov     x0, x19
    bl      stage1_mmu_enable

    /* 2. Verify SCTLR_EL2.M|C|I == 1 and WXN == 0 */
    mrs     x0, sctlr_el2
    tbz     x0, #0, fail_mmu_on
    tbz     x0, #2, fail_mmu_on
    tbz     x0, #12, fail_mmu_on
    tbnz    x0, #19, fail_mmu_on

    /* 3. Verify TTBR0_EL2, MAIR_EL2, TCR_EL2 */
    mrs     x0, ttbr0_el2
    cmp     x0, x19
    b.ne    fail_regs
    mrs     x0, mair_el2
    movz    x1, #{hex(mp.STAGE1_MAIR_EL2)}
    cmp     x0, x1
    b.ne    fail_regs
    mrs     x0, tcr_el2
    ldr     x1, ={hex(mp.STAGE1_TCR_EL2)}
    cmp     x0, x1
    b.ne    fail_regs

    /* 4. Hardware AT S1E2R checks while MMU is ON */
    /* 4a. DRAM (0x40300000): F=0, PA=0x40300000, ATTR=0xFF (WB WA), SH=0b11 (ISH) */
    ldr     x0, =0x40300000
    at      s1e2r, x0
    isb
    mrs     x1, par_el1
    tbnz    x1, #0, fail_at_dram
    lsr     x2, x1, #56
    cmp     x2, #0xff
    b.ne    fail_at_dram
    ubfx    x2, x1, #7, #2
    cmp     x2, #3
    b.ne    fail_at_dram

    /* 4b. RP1 UART0 MMIO (0x1c00030000): F=0, ATTR=0x00 (Device-nGnRnE) */
    ldr     x0, ={hex(mp.CONSOLE_UART_PA["rp1"])}
    at      s1e2r, x0
    isb
    mrs     x1, par_el1
    tbnz    x1, #0, fail_at_mmio
    lsr     x2, x1, #56
    cbnz    x2, fail_at_mmio

    /* 4c. Debug UART MMIO (0x107d001000): F=0, ATTR=0x00 (Device-nGnRnE) */
    ldr     x0, ={hex(mp.CONSOLE_UART_PA["debug"])}
    at      s1e2r, x0
    isb
    mrs     x1, par_el1
    tbnz    x1, #0, fail_at_mmio
    lsr     x2, x1, #56
    cbnz    x2, fail_at_mmio

    /* 4d. Unmapped gap (0x04_0000_0000 = 16 GiB): MUST fault (PAR_EL1.F == 1) */
    ldr     x0, =0x0400000000
    at      s1e2r, x0
    isb
    mrs     x1, par_el1
    tbz     x1, #0, fail_at_gap

    /* 5. Bulk copy64 (64 KiB) with D-cache ON + dc civac clean+invalidate */
    ldr     x0, =0x40300000
    ldr     x1, =0x40400000
    mov     x2, #0x10000
    bl      copy64
    ldr     x0, =0x40400000
    mov     x1, #0x10000
    bl      stage1_dc_civac

    /* 6. Clean teardown: disable MMU + D-cache, flush TLB + I-cache */
    bl      stage1_mmu_disable

    /* 7. Verify SCTLR_EL2 restored (M=0, C=0) and x20 preserved */
    mrs     x0, sctlr_el2
    tbnz    x0, #0, fail_mmu_off
    tbnz    x0, #2, fail_mmu_off
    cmp     x0, x21
    b.ne    fail_mmu_off
    ldr     x1, =0x09000000
    cmp     x20, x1
    b.ne    fail_x20

    /* 8. Verify 64 KiB copied data bit-for-bit with MMU OFF */
    ldr     x0, =0x40400000
    mov     x2, #0x10000
    ldr     x3, =0xa5a5000000000000
verify_loop:
    orr     x5, x3, x2
    ldr     x6, [x0], #8
    cmp     x6, x5
    b.ne    fail_data
    subs    x2, x2, #8
    b.ne    verify_loop

    /* 9. Verify L1 table entries: DRAM[0..15], gap[16..63]=0, MMIO[64..127], gap[128..511]=0 */
    mov     x0, x19
    mov     x1, #0
    mov     x2, #0x40000000
    movz    x3, #{hex(mp.STAGE1_L1_DRAM_ATTR)}
chk_dram:
    ldr     x4, [x0, x1, lsl #3]
    cmp     x4, x3
    b.ne    fail_pt
    add     x3, x3, x2
    add     x1, x1, #1
    cmp     x1, #16
    b.lo    chk_dram
chk_gap1:
    ldr     x4, [x0, x1, lsl #3]
    cbnz    x4, fail_pt
    add     x1, x1, #1
    cmp     x1, #64
    b.lo    chk_gap1
    ldr     x3, ={hex((64 << 30) | mp.STAGE1_L1_MMIO_ATTR)}
chk_mmio:
    ldr     x4, [x0, x1, lsl #3]
    cmp     x4, x3
    b.ne    fail_pt
    add     x3, x3, x2
    add     x1, x1, #1
    cmp     x1, #128
    b.lo    chk_mmio
chk_gap2:
    ldr     x4, [x0, x1, lsl #3]
    cbnz    x4, fail_pt
    add     x1, x1, #1
    cmp     x1, #512
    b.lo    chk_gap2

    adr     x0, msg_pass
    bl      uart_puts
    b       exit_qemu

fail_el:      adr x0, msg_fail_el;      b fail_out
fail_mmu_on:  adr x0, msg_fail_mmu_on;  b fail_out
fail_regs:    adr x0, msg_fail_regs;    b fail_out
fail_at_dram: adr x0, msg_fail_at_dram; b fail_out
fail_at_mmio: adr x0, msg_fail_at_mmio; b fail_out
fail_at_gap:  adr x0, msg_fail_at_gap;  b fail_out
fail_mmu_off: adr x0, msg_fail_mmu_off; b fail_out
fail_x20:     adr x0, msg_fail_x20;     b fail_out
fail_data:    adr x0, msg_fail_data;    b fail_out
fail_pt:      adr x0, msg_fail_pt;      b fail_out

fail_out:
    bl      uart_puts
exit_qemu:
    /* ARM64 semihosting SYS_EXIT (0x18), ADP_Stopped_ApplicationExit (0x20026) */
    mov     w0, #0x18
    ldr     x1, =0x20026
    hlt     #0xf000
1:  wfe
    b       1b

uart_puts:
    ldrb    w1, [x0], #1
    cbz     w1, 2f
    str     w1, [x20]
    b       uart_puts
2:  ret

copy64:
    cbz     x2, copy_done
copy_loop:
    ldp     x3, x4, [x0], #16
    ldp     x5, x6, [x0], #16
    stp     x3, x4, [x1], #16
    stp     x5, x6, [x1], #16
    ldp     x3, x4, [x0], #16
    ldp     x5, x6, [x0], #16
    stp     x3, x4, [x1], #16
    stp     x5, x6, [x1], #16
    subs    x2, x2, #64
    b.hi    copy_loop
copy_done:
    ret
{helpers}

msg_pass:         .asciz "W57_QEMU_EL2_PASS\n"
msg_fail_el:      .asciz "FAIL:not_el2\n"
msg_fail_mmu_on:  .asciz "FAIL:mmu_on\n"
msg_fail_regs:    .asciz "FAIL:regs\n"
msg_fail_at_dram: .asciz "FAIL:at_dram\n"
msg_fail_at_mmio: .asciz "FAIL:at_mmio\n"
msg_fail_at_gap:  .asciz "FAIL:at_gap\n"
msg_fail_mmu_off: .asciz "FAIL:mmu_off\n"
msg_fail_x20:     .asciz "FAIL:x20\n"
msg_fail_data:    .asciz "FAIL:data\n"
msg_fail_pt:      .asciz "FAIL:pt\n"\n"""
        with tempfile.TemporaryDirectory() as td:
            s_path = Path(td) / "el2_test.S"
            ld_path = Path(td) / "el2_test.ld"
            elf_path = Path(td) / "el2_test.elf"
            bin_path = Path(td) / "el2_test.bin"
            s_path.write_text(harness)
            ld_path.write_text(
                "ENTRY(_start) SECTIONS { . = 0x40100000; .text : { *(.text.boot) *(.text*) *(.rodata*) } }"
            )
            subprocess.run(
                ["aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-Wl,-T," + str(ld_path),
                 str(s_path), "-o", str(elf_path)],
                check=True,
            )
            subprocess.run(
                ["aarch64-linux-gnu-objcopy", "-O", "binary", str(elf_path), str(bin_path)],
                check=True,
            )
            proc = subprocess.run(
                [
                    "qemu-system-aarch64",
                    "-M", "virt,virtualization=on",
                    "-cpu", "cortex-a76",
                    "-m", "256M",
                    "-nographic",
                    "-semihosting-config", "enable=on,target=native",
                    "-device", f"loader,file={bin_path},addr=0x40100000,cpu-num=0",
                    "-device", "loader,addr=0x40100000,cpu-num=0",
                ],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertIn("W57_QEMU_EL2_PASS", proc.stdout, f"stdout={proc.stdout!r} stderr={proc.stderr!r}")


if __name__ == "__main__":
    unittest.main()
