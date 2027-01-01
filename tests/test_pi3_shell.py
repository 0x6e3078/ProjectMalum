# SPDX-License-Identifier: MIT
"""The Raspberry Pi 3 SD card files and the Cortex-A53 erratum 843419 workaround."""
from pathlib import Path
import re
import shutil
import subprocess
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

PI3 = Path(__file__).resolve().parents[1] / "boards/experimental/raspberry-pi-3/boot"
sys.path[:0] = [str(PI3), str(PI3.parent)]

import pi3_el1_shim as shim  # noqa: E402
import a53_errata as errata  # noqa: E402
import build_sd_pi3 as sd  # noqa: E402

ADRP_X8 = 0x90000008
LDR_W9_X10 = 0xB9400149   # ldr w9, [x10]
LDR_X8_X10 = 0xF9400148   # ldr x8, [x10]: replaces the ADRP result
ADD_W9 = 0x11000529
STR_W9_X8 = 0xB9000109    # str w9, [x8]
B_NEXT = 0x14000001
NOP = 0xD503201F


def text(offset, *words):
    buf = bytearray(struct.pack("<I", NOP) * 0x800)
    struct.pack_into(f"<{len(words)}I", buf, offset, *words)
    return buf


class TestErratum843419(unittest.TestCase):
    def test_finds_only_real_sequences(self):
        def find(*a):
            return errata.find_843419(text(*a), 0, 0x2000)
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), [0x1004])
        self.assertEqual(find(0xFFC, ADRP_X8, LDR_W9_X10, STR_W9_X8), [0x1004])
        self.assertEqual(find(0xFF4, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_X8_X10, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, ADD_W9, ADD_W9, STR_W9_X8), [])
        self.assertEqual(find(0xFF8, ADRP_X8, LDR_W9_X10, B_NEXT, STR_W9_X8), [])

    def test_fix_and_unfix(self):
        before = text(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8)
        buf = bytearray(before)
        self.assertEqual(errata.fix_843419(buf, 0, 0x2000, 0x1F00, 0x2000), 1)
        veneer = errata._branch_target(0x1004, errata._word(buf, 0x1004))
        self.assertEqual(veneer, 0x1FF8)
        self.assertEqual(errata._word(buf, veneer), STR_W9_X8)
        self.assertEqual(errata._branch_target(veneer + 4, errata._word(buf, veneer + 4)), 0x1008)
        errata.unfix_843419(buf, 0x1F00, 0x2000)
        self.assertEqual(buf[:0x1F00], before[:0x1F00])

    def test_no_room(self):
        with self.assertRaises(RuntimeError):
            errata.fix_843419(text(0xFF8, ADRP_X8, LDR_W9_X10, ADD_W9, STR_W9_X8), 0, 0x2000, 0x2000, 0x2000)


class TestPi3Shell(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
    def test_console_alphabet(self):
        with tempfile.TemporaryDirectory() as td:
            binary = Path(td, "glyph")
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2", "-I", str(sd.base.DRIVER),
                            str(Path(__file__).with_name("pi3_glyph.c")), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)

    @unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
    def test_guest_table_bounds(self):
        source = """
#include "shadow_mmu.h"
int main(void) {
    for (unsigned n = 1; n <= 8; n *= 2) {
        if (!guest_lse_valid(PI3_PHYS_BASE, n) || !guest_lse_valid(PI3_PANIC_PA - n, n)
            || guest_lse_valid(PI3_PHYS_BASE - n, n) || guest_lse_valid(PI3_PANIC_PA, n)
            || !guest_lse_valid(PI3_PHYS_BASE, 0x80100 | n)) return 1;
    }
    if (!guest_lse_valid(PI3_PANIC_PA - 16, 0x208) || !guest_lse_valid(PI3_PHYS_BASE, 0x204)
        || guest_lse_valid(PI3_PANIC_PA - 8, 0x208) || guest_lse_valid(UINT64_MAX - 7, 0x208)
        || guest_lse_valid(0x100000000ULL | PI3_PHYS_BASE, 8)
        || guest_lse_valid(PI3_EL2_ARENA_BASE, 8) || guest_lse_valid(PI3_PHYS_BASE + 1, 4)) return 2;
    const unsigned bad[] = {0, 3, 9, 0x202, 0x308, 0x90108, 0x10008};
    for (unsigned i = 0; i < sizeof(bad) / sizeof(*bad); i++)
        if (guest_lse_valid(PI3_PHYS_BASE, bad[i])) return 3;
    return !guest_table_in_ram(PI3_PHYS_BASE) || !guest_table_in_ram(PI3_PANIC_PA - 16384)
        || guest_table_in_ram(PI3_PHYS_BASE - 16384) || guest_table_in_ram(PI3_PHYS_BASE + 4096)
        || guest_table_in_ram(PI3_PANIC_PA) || guest_table_in_ram(PI3_ARM_IO_BASE)
        || guest_table_in_ram(0xaaa8aaa88000ULL) || guest_table_in_ram(UINT64_MAX - 16383);
}
"""
        with tempfile.TemporaryDirectory() as td:
            binary = Path(td, "bounds")
            subprocess.run(["cc", "-Wall", "-Werror", "-I", str(PI3), "-x", "c", "-", "-o", str(binary)],
                           input=source, text=True, check=True)
            subprocess.run([str(binary)], check=True, timeout=5)

    @unittest.skipUnless(shutil.which("qemu-system-aarch64") and shutil.which("clang"),
                         "needs QEMU and clang")
    def test_el1_traps(self):
        with tempfile.TemporaryDirectory() as td, patch.dict("os.environ", MALUM_TOOLS="clang"):
            work = Path(td)
            sd.base.build_el2(work)
            entry = 0x05ED0480  # PI3_KC_ENTRY_PA
            sources = [Path(__file__).with_name("pi3_traps.S"), PI3 / "lse_el1.S", PI3 / "lse_el1.c",
                       PI3 / "crypto_core.c", PI3 / "crypto_vregs.S"]
            script = f"SECTIONS {{ . = {entry:#x}; .text : {{ *(.text*) *(.rodata*) }} }}"
            linked = shim.clang_tools.build(work, sources, shim.PI3_LSE_CFLAGS, script)
            (work / "guest.bin").write_bytes(linked.data(".text"))
            # Only the synthetic test payload uses semihosting to return its result.
            qemu = ["qemu-system-aarch64", "-M", "raspi3b", "-display", "none", "-serial", "stdio",
                    "-semihosting", "-kernel", "vma2_el2_pi3.bin", "-device",
                    f"loader,file=guest.bin,addr={entry:#x},force-raw=on"]
            subprocess.run(qemu, cwd=work, check=True, timeout=10)
            probe = "if (!el1_translate_write(addr, &ipa)) return 0;"
            mutations = (
                ("read probe", (("at s1e1w", "at s1e1r"),)),
                ("fault forwarded as an undefined instruction",
                 (('__asm__ volatile("msr far_el1, %0\\nmsr esr_el1, %1" ::"r"(va), "r"(esr) : "memory");',
                   "(void)esr;"),)),
                ("probe only before the HVC",
                 ((probe, ""), ("if (!hvc_lse_el2(ipa,", "if (!el1_translate_write(addr, &ipa) || !hvc_lse_el2(ipa,"))),
            )
            for name, changes in mutations:
                with self.subTest(name):
                    source = (PI3 / "lse_el1.c").read_text()
                    for old, new in changes:
                        self.assertIn(old, source)
                        source = source.replace(old, new)
                    bad_c = work / "lse_el1_bad.c"
                    bad_c.write_text(source)
                    linked = shim.clang_tools.build(
                        work, [bad_c if src.name == "lse_el1.c" else src for src in sources],
                        [*shim.PI3_LSE_CFLAGS, f"-I{PI3}"], script)
                    (work / "guest.bin").write_bytes(linked.data(".text"))
                    # A nested abort arrives with the emulator's registers, so the stage number can be anything.
                    self.assertNotEqual(subprocess.run(qemu, cwd=work, capture_output=True, timeout=10).returncode, 0)

    @unittest.skipUnless(shutil.which("qemu-system-aarch64") and shutil.which("clang"),
                         "needs QEMU and clang")
    def test_vgic_qemu(self):
        with tempfile.TemporaryDirectory() as td, patch.dict("os.environ", MALUM_TOOLS="clang"):
            work = Path(td)
            flags = ["-ffreestanding", "-nostdlib", "-Os", "-Wall", "-Wextra", "-Werror",
                     "-mcpu=cortex-a53", "-mgeneral-regs-only", "-mstrict-align",
                     f"-I{PI3}", f"-I{sd.base.DRIVER}"]
            sources = [Path(__file__).with_name("pi3_vgic_qemu.c"), sd.base.DRIVER / "vgic_bcm2837.c"]
            linked = shim.clang_tools.build(work, sources, flags, (PI3 / "malum_el2_pi3.ld").read_text())
            (work / "vgic_test.bin").write_bytes(linked.binary())
            subprocess.run(["qemu-system-aarch64", "-M", "raspi3b", "-display", "none", "-serial", "stdio",
                            "-semihosting", "-kernel", "vgic_test.bin"],
                           cwd=work, check=True, timeout=10)

    @unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
    def test_vgic_unexpected_irq_sources(self):
        vgic_src = (sd.base.DRIVER / "vgic_bcm2837.c").read_text()

        def build_case(src_text: str) -> str:
            patched = src_text
            for old, new in (
                ("PI3_ARM_LOCAL_PA", "((uint64_t)(uintptr_t)sim_arm_local)"),
                ("PI3_ARMCTRL_IC_PA", "((uint64_t)(uintptr_t)sim_armctrl_ic)"),
                ("ARM_LOCAL_IRQ_SRC(0)", "sim_read_irq_src()"),
                ('__asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));', "hcr = sim_hcr_el2;"),
                ('__asm__ volatile("msr hcr_el2, %0\\nisb" ::"r"(hcr) : "memory");', "sim_hcr_el2 = hcr;"),
                ('__asm__ volatile("dsb sy\\nisb" ::: "memory");', "sim_flush_mmio();"),
            ):
                self.assertGreaterEqual(patched.count(old), 1, old)
                patched = patched.replace(old, new)
            return patched

        harness = """
#include <stdint.h>
static uint8_t sim_arm_local[0x100];
static uint8_t sim_armctrl_ic[0x40];
static uint64_t sim_hcr_el2;
static uint32_t sim_arriving_mboxes;
static uint32_t sim_raw_timers, sim_raw_mboxes, sim_raw_gpu1, sim_raw_gpu2, sim_raw_gpub;
static uint32_t sim_raw_pmu, sim_raw_axi, sim_ltimer_flag, sim_raw_sticky;
static uint32_t sim_gpu_en1, sim_gpu_en2, sim_gpu_en_basic, sim_pm_en;

static uint32_t *reg32(uint8_t *base, uint32_t off) { return (uint32_t *)(base + off); }

static void sim_flush_mmio(void) {
    if (*reg32(sim_arm_local, 0x14u) & 1u) {
        sim_pm_en &= ~1u;
        *reg32(sim_arm_local, 0x14u) = 0u;
    }
    if (*reg32(sim_arm_local, 0x38u) & (1u << 31)) {
        sim_ltimer_flag = 0u;
        *reg32(sim_arm_local, 0x38u) = 0u;
    }
    sim_gpu_en1 &= ~(*reg32(sim_armctrl_ic, 0x1cu));
    sim_gpu_en2 &= ~(*reg32(sim_armctrl_ic, 0x20u));
    sim_gpu_en_basic &= ~(*reg32(sim_armctrl_ic, 0x24u));
    *reg32(sim_armctrl_ic, 0x1cu) = 0u;
    *reg32(sim_armctrl_ic, 0x20u) = 0u;
    *reg32(sim_armctrl_ic, 0x24u) = 0u;
}

static uint32_t sim_read_irq_src(void) {
    uint32_t tctrl = *reg32(sim_arm_local, 0x40u);
    uint32_t mctrl = *reg32(sim_arm_local, 0x50u);
    uint32_t axi_ctrl = *reg32(sim_arm_local, 0x30u);
    uint32_t lt_ctrl = *reg32(sim_arm_local, 0x34u);
    uint32_t src = sim_raw_timers & tctrl & 0x0fu;
    src |= (sim_raw_mboxes & mctrl & 0x0fu) << 4;
    if ((sim_raw_gpu1 & sim_gpu_en1) || (sim_raw_gpu2 & sim_gpu_en2) || (sim_raw_gpub & sim_gpu_en_basic))
        src |= 1u << 8;
    if (sim_raw_pmu & sim_pm_en & 1u) src |= 1u << 9;
    if (sim_raw_axi && (axi_ctrl & (1u << 20))) src |= 1u << 10;
    if (sim_ltimer_flag && (lt_ctrl & (1u << 29))) src |= 1u << 11;
    src |= sim_raw_sticky;
    sim_raw_mboxes |= sim_arriving_mboxes;
    sim_arriving_mboxes = 0u;
    return src;
}
"""
        tests_main = """
static void wr_mmio(uint64_t ipa, uint32_t val) {
    TrapFrame tf = {0};
    tf.x[0] = val;
    if (!vgic_handle_mmio(&tf, ipa, (0x24ULL << 26) | (1ULL << 24) | (2ULL << 22) | (1ULL << 6))) __builtin_trap();
}
static uint32_t rd_mmio(uint64_t ipa) {
    TrapFrame tf = {0};
    if (!vgic_handle_mmio(&tf, ipa, (0x24ULL << 26) | (1ULL << 24) | (2ULL << 22))) __builtin_trap();
    return (uint32_t)tf.x[0];
}
int main(void) {
    uint32_t last_src = 0, unk_cnt = 0, unk_mask = 0;
    vgic_init();
    wr_mmio(PI3_VGICD_IPA + 0x000u, 1u);
    wr_mmio(PI3_VGICC_IPA + 0x000u, 1u);
    wr_mmio(PI3_VGICC_IPA + 0x004u, 0xffu);
    wr_mmio(PI3_VGICD_IPA + 0x100u, 1u << 27);

    /* Spurious (0) must not pend PPI 27 or count as unknown. */
    if (vgic_handle_phys_irq() != 0u || (sim_hcr_el2 & HCR_VI)) return 1;
    vgic_phys_irq_stats(&last_src, &unk_cnt, &unk_mask);
    if (last_src != 0u || unk_cnt != 0u || unk_mask != 0u) return 2;

    /* Timer alone delivers PPI 27 and re-enables CNTVIRQ on EOI. */
    sim_raw_timers = 1u << 3;
    if (vgic_handle_phys_irq() != 0u || !(sim_hcr_el2 & HCR_VI)) return 3;
    if (*reg32(sim_arm_local, 0x40u) & (1u << 3)) return 4;
    if (rd_mmio(PI3_VGICC_IPA + 0x00cu) != 27u) return 5;
    sim_raw_timers = 0u;
    wr_mmio(PI3_VGICC_IPA + 0x010u, 27u);
    if (!(*reg32(sim_arm_local, 0x40u) & (1u << 3)) || (sim_hcr_el2 & HCR_VI)) return 6;

    /* Each maskable unknown source alone clears cleanly without hanging or pending PPI 27. */
    *reg32(sim_arm_local, 0x40u) |= 0x07u;
    sim_raw_timers = 0x05u;
    *reg32(sim_arm_local, 0x50u) = 0x0fu;
    sim_raw_mboxes = 0x0au;
    sim_gpu_en1 = 0x10u; sim_raw_gpu1 = 0x10u;
    sim_pm_en = 1u; sim_raw_pmu = 1u;
    *reg32(sim_arm_local, 0x30u) = 1u << 20; sim_raw_axi = 1u;
    *reg32(sim_arm_local, 0x34u) = 1u << 29; sim_ltimer_flag = 1u;
    if (vgic_handle_phys_irq() != 0u || (sim_hcr_el2 & HCR_VI)) return 7;
    if (sim_read_irq_src() != 0u) return 8;
    vgic_phys_irq_stats(&last_src, &unk_cnt, &unk_mask);
    if (unk_cnt != 1u || unk_mask != 0xfa5u || !(*reg32(sim_arm_local, 0x40u) & (1u << 3))) return 9;

    /* Timer + unknown together: masks both, delivers PPI 27, EOI re-enables CNTVIRQ only. */
    *reg32(sim_arm_local, 0x50u) = 1u; sim_raw_mboxes = 1u;
    *reg32(sim_arm_local, 0x40u) |= 1u << 1; sim_raw_timers = (1u << 3) | (1u << 1);
    if (vgic_handle_phys_irq() != 0u || !(sim_hcr_el2 & HCR_VI)) return 10;
    if (*reg32(sim_arm_local, 0x40u) & ((1u << 3) | (1u << 1))) return 11;
    if (*reg32(sim_arm_local, 0x50u) & 1u) return 12;
    if (rd_mmio(PI3_VGICC_IPA + 0x00cu) != 27u) return 13;
    sim_raw_timers = 0u;
    wr_mmio(PI3_VGICC_IPA + 0x010u, 27u);
    if ((*reg32(sim_arm_local, 0x40u) & 0x0fu) != (1u << 3)) return 14;

    /* Mailbox 1 asserts between sampling mailbox 0 and checking its mask. */
    *reg32(sim_arm_local, 0x50u) = 3u;
    sim_raw_mboxes = 1u;
    sim_arriving_mboxes = 2u;
    if (vgic_handle_phys_irq() != 0u) return 17;
    if (sim_read_irq_src() != (1u << 5)) return 18;
    if (vgic_handle_phys_irq() != 0u || sim_read_irq_src() != 0u) return 19;
    vgic_phys_irq_stats(&last_src, &unk_cnt, &unk_mask);
    if (last_src != (1u << 5) || unk_cnt != 4u) return 20;

    /* Unmaskable / sticky line returns non-zero remaining so EL2 can stop rather than loop silently. */
    sim_raw_sticky = 1u << 12;
    if (vgic_handle_phys_irq() != (1u << 12)) return 15;
    vgic_phys_irq_stats(&last_src, &unk_cnt, &unk_mask);
    if (unk_cnt != 5u || !(unk_mask & (1u << 12))) return 16;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src_good = Path(td, "vgic_good.c")
            src_bad = Path(td, "vgic_bad.c")
            exe_good = Path(td, "vgic_good")
            exe_bad = Path(td, "vgic_bad")
            src_good.write_text(harness + build_case(vgic_src) + tests_main)
            bad_src = vgic_src.replace("vgic_mask_unexpected(unexpected);", "(void)unexpected;")
            self.assertNotEqual(bad_src, vgic_src)
            src_bad.write_text(harness + build_case(bad_src) + tests_main)
            cflags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                      "-I", str(PI3), "-I", str(sd.base.DRIVER)]
            subprocess.run(["cc", *cflags, str(src_good), "-o", str(exe_good)], check=True)
            subprocess.run([str(exe_good)], check=True, timeout=5)
            subprocess.run(["cc", *cflags, str(src_bad), "-o", str(exe_bad)], check=True)
            bad_run = subprocess.run([str(exe_bad)], timeout=5)
            self.assertNotEqual(bad_run.returncode, 0)

    @unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
    def test_shadow_mmu_cache_ordering(self):
        mmu_src = (PI3 / "shadow_mmu.c").read_text()
        cut_end = mmu_src.index("/* Convert guest 16 KiB leaf descriptor")
        slice_src = mmu_src[:cut_end]

        def build_model_src(text: str) -> str:
            patched = text
            replacements = (
                ("#define SHADOW_POOL_PA 0x00700000ULL",
                 "#define SHADOW_POOL_PA ((uint64_t)(uintptr_t)model_cpu_pool)"),
                ("#define SHADOW_POOL_END 0x02E00000ULL",
                 "#define SHADOW_POOL_END ((uint64_t)(uintptr_t)(model_cpu_pool + MODEL_POOL_PAGES))"),
                ("static volatile GuestPtMeta *const g_pt_meta = (volatile GuestPtMeta *)PT_META_PA;",
                 "static GuestPtMeta model_pt_meta[16]; static volatile GuestPtMeta *const g_pt_meta = model_pt_meta;"),
                ('__asm__ volatile("dc cvac, %0" ::"r"(p) : "memory");', "model_dc_cvac(p);"),
                ('__asm__ volatile("dsb ish\\ntlbi vmalle1is\\ndsb ish\\nisb" ::: "memory");',
                 "model_dsb(); model_tlbi();"),
                ('__asm__ volatile("dsb ish\\nisb" ::: "memory");', "model_dsb();"),
                ('__asm__ volatile("dsb ish" ::: "memory");', "model_dsb();"),
                ("parent[idx] = child | 3ULL;", "model_publish_table(&parent[idx], child | 3ULL);"),
                ("l2[l2_i] = 0;", "model_publish_l2(&l2[l2_i], 0ULL);"),
                ("l2[l2_i] = new_l3 | 3ULL;", "model_publish_l2(&l2[l2_i], new_l3 | 3ULL);"),
                ("p[i] = 0ULL;", "model_write_u64((uint64_t *)&p[i], 0ULL);"),
                ("child[0] = g_free_head;", "model_write_u64(&child[0], g_free_head);"),
                ("l3p[m] = (blk_pa + ((uint64_t)m << 12)) | attrs;",
                 "model_write_u64(&l3p[m], (blk_pa + ((uint64_t)m << 12)) | attrs);"),
                ("l3p[l3_i] = desc_4k;", "model_write_u64(&l3p[l3_i], desc_4k);"),
                ("l2[l2_i] = desc_2m;", "model_write_u64(&l2[l2_i], desc_2m);"),
                ("l3[l3_i] = desc_4k;", "model_write_u64(&l3[l3_i], desc_4k);"),
                ("parent[idx] = 0ULL;", "model_write_u64(&parent[idx], 0ULL);"),
            )
            # Not reached by the model: halts must fail the test, and stage 2 protection is out of scope.
            # Without these the slice only assembles on an arm64 host.
            replacements += (
                ('__asm__ volatile("wfe");', "__builtin_trap();"),
                ('__asm__ volatile("tlbi ipas2e1is, %0" ::"r"(ipa_shifted) : "memory");',
                 "(void)ipa_shifted; __builtin_trap();"),
                ('__asm__ volatile("dsb ish\\ntlbI vmalle1is\\ndsb ish\\nisb" ::: "memory");', "__builtin_trap();"),
                ('__asm__ volatile("tlbi ipas2e1is, %0\\ndsb ish\\ntlbi vmalle1is\\ndsb ish\\nisb" '
                 '::"r"(ipa_shifted)\n                     : "memory");', "(void)ipa_shifted; __builtin_trap();"),
            )
            for old, new in replacements:
                self.assertGreaterEqual(patched.count(old), 1, old)
                patched = patched.replace(old, new)
            self.assertNotIn("__asm__", patched)
            return patched

        preamble = """
#include <stdint.h>
#include <string.h>
#define MODEL_POOL_PAGES 16u
typedef struct { uint64_t words[512]; } Page4k;
_Alignas(4096) static Page4k model_cpu_pool[MODEL_POOL_PAGES];
_Alignas(4096) static Page4k model_staged_pool[MODEL_POOL_PAGES];
_Alignas(4096) static Page4k model_poc_pool[MODEL_POOL_PAGES];
static uint8_t model_line_cleaned[MODEL_POOL_PAGES][64];
static uint64_t model_l0[512];
static uint64_t model_l0_poc[512];
static uint32_t model_tlbi_count = 0u;
static int model_check_failed = 0;

void uart_puts_raw(const char *s) { (void)s; }
void uart_hex_raw(uint64_t v) { (void)v; }
void bcm_screen_alert(void) {}

static void model_write_u64(uint64_t *slot, uint64_t val) {
    *slot = val;
    uintptr_t p = (uintptr_t)slot;
    uintptr_t base = (uintptr_t)model_cpu_pool;
    if (p >= base && p < base + sizeof(model_cpu_pool)) {
        size_t off = (size_t)(p - base);
        size_t pg = off >> 12;
        size_t line = (off & 0xfffu) >> 6;
        model_line_cleaned[pg][line] = 0u;
    }
}
static void model_dc_cvac(const void *ptr) {
    uintptr_t p = (uintptr_t)ptr;
    uintptr_t base = (uintptr_t)model_cpu_pool;
    if (p >= base && p < base + sizeof(model_cpu_pool)) {
        size_t off = ((size_t)(p - base)) & ~63u;
        size_t pg = off >> 12;
        size_t line = (off & 0xfffu) >> 6;
        memcpy((uint8_t *)model_staged_pool + off, (const uint8_t *)model_cpu_pool + off, 64u);
        model_line_cleaned[pg][line] = 1u;
    } else if (p >= (uintptr_t)model_l0 && p < (uintptr_t)model_l0 + sizeof(model_l0)) {
        size_t off = ((size_t)(p - (uintptr_t)model_l0)) & ~63u;
        memcpy((uint8_t *)model_l0_poc + off, (const uint8_t *)model_l0 + off, 64u);
    }
}
static void model_dsb(void) {
    for (size_t pg = 0; pg < MODEL_POOL_PAGES; ++pg) {
        for (size_t line = 0; line < 64u; ++line) {
            if (model_line_cleaned[pg][line]) {
                size_t off = (pg << 12) + (line << 6);
                memcpy((uint8_t *)model_poc_pool + off, (const uint8_t *)model_staged_pool + off, 64u);
                model_line_cleaned[pg][line] = 0u;
            }
        }
    }
}
static void model_tlbi(void) { model_tlbi_count++; }
static void model_publish_table(uint64_t *slot, uint64_t val) {
    uint64_t child = val & ~0xfffULL;
    size_t pg = (size_t)(((uintptr_t)child - (uintptr_t)model_cpu_pool) >> 12);
    for (size_t i = 0; i < 512u; ++i) {
        if (model_poc_pool[pg].words[i] != 0ULL) model_check_failed = 1;
    }
    model_write_u64(slot, val);
}
static void model_publish_l2(uint64_t *slot, uint64_t val) {
    if (val != 0ULL) {
        if (*slot != 0ULL || model_tlbi_count == 0u) model_check_failed = 2;
        uint64_t child = val & ~0xfffULL;
        size_t pg = (size_t)(((uintptr_t)child - (uintptr_t)model_cpu_pool) >> 12);
        for (size_t i = 0; i < 512u; ++i) {
            if ((model_poc_pool[pg].words[i] & 3ULL) != 3ULL) model_check_failed = 3;
        }
    }
    model_write_u64(slot, val);
}
"""
        test_main = """
int main(void) {
    for (size_t pg = 0; pg < MODEL_POOL_PAGES; ++pg) {
        for (size_t i = 0; i < 512u; ++i) {
            model_cpu_pool[pg].words[i] = 0xdeadbeefdeadbeefULL;
            model_staged_pool[pg].words[i] = 0xdeadbeefdeadbeefULL;
            model_poc_pool[pg].words[i] = 0xdeadbeefdeadbeefULL;
        }
    }
    /* 1. Fresh 4K shadow table allocations: PoC RAM must be all zero before parent publish. */
    shadow_map_4k_page((uint64_t)(uintptr_t)model_l0, 0x00000000ULL, 0x08000703ULL);
    if (model_check_failed) return 1;

    /* Populate all 64 cache lines of the L3 table in PoC RAM, then free and recycle it. */
    for (uint32_t i = 0; i < 512u; ++i) {
        shadow_map_4k_page((uint64_t)(uintptr_t)model_l0, (uint64_t)i << 12,
                           (0x08000000ULL + ((uint64_t)i << 12)) | 0x703ULL);
    }
    for (uint32_t pg = 0; pg < MODEL_POOL_PAGES; ++pg) {
        for (uint32_t line = 0; line < 64u; ++line)
            model_dc_cvac(&model_cpu_pool[pg].words[line * 8u]);
    }
    model_dsb();
    uint32_t tlbi_before_free = model_tlbi_count;
    shadow_unmap_32m((uint64_t)(uintptr_t)model_l0, 0x00000000ULL);
    shadow_map_4k_page((uint64_t)(uintptr_t)model_l0, 0x02000000ULL, 0x09000703ULL);
    if (model_check_failed || model_tlbi_count <= tlbi_before_free) return 2;

    /* 2. Preserve break-before-make when splitting a live 2 MiB block. */
    model_tlbi_count = 0u;
    shadow_map_2m_block((uint64_t)(uintptr_t)model_l0, 0x04000000ULL, 0x04000701ULL);
    if (model_check_failed) return 3;
    shadow_map_4k_page((uint64_t)(uintptr_t)model_l0, 0x04001000ULL, 0x04001703ULL);
    if (model_check_failed || model_tlbi_count == 0u) return 4;
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            cflags = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                      "-Wno-unused-variable", "-Wno-unused-const-variable",
                      "-I", str(PI3), "-I", str(sd.base.DRIVER)]
            good_path = Path(td, "mmu_good.c")
            good_exe = Path(td, "mmu_good")
            good_path.write_text(preamble + build_model_src(slice_src) + test_main)
            subprocess.run(["cc", *cflags, str(good_path), "-o", str(good_exe)], check=True)
            subprocess.run([str(good_exe)], check=True, timeout=5)

            mutations = (
                ("no clean", "dcache_clean_4k(child);", "(void)child;"),
                ("no barrier before publish",
                 '    dcache_clean_4k(child);\n    __asm__ volatile("dsb ish" ::: "memory");',
                 "    dcache_clean_4k(child);"),
                ("partial 2K clean", "off < 0x1000ULL", "off < 0x800ULL"),
            )
            for name, old, new in mutations:
                with self.subTest(name):
                    mutated = slice_src.replace(old, new, 1)
                    self.assertNotEqual(mutated, slice_src, name)
                    bad_path = Path(td, "mmu_bad.c")
                    bad_exe = Path(td, "mmu_bad")
                    bad_path.write_text(preamble + build_model_src(mutated) + test_main)
                    subprocess.run(["cc", *cflags, str(bad_path), "-o", str(bad_exe)], check=True)
                    self.assertNotEqual(subprocess.run([str(bad_exe)], timeout=5).returncode, 0)

    def test_slot(self):
        shim.check_handler_slot()
        with patch.object(shim, "PI3_LSE_EL1_VA", shim.kext.KEXT_RX_VA), self.assertRaises(ValueError):
            shim.check_handler_slot()
        end = shim.kext.KEXT_RX2_VA + shim.kext.KEXT_RX2_MAX
        with patch.object(shim, "PI3_LSE_EL1_VA", end - 4), self.assertRaises(ValueError):
            shim.check_handler_slot()

    def test_wrong_kernel(self):
        with self.assertRaisesRegex(ValueError, "26B131"):
            shim.translate(bytes(4096))

    def test_smoke(self):
        output = (b"START42\nDarwin Kernel Version 27.2.0 arm64\nSystem bin usr\n"
                  b"hw.ncpu: 1\nhw.activecpu: 1\nFINISH42\n")
        prompt = sd.base.PROMPT
        self.assertFalse(sd.base.check_shell(prompt + sd.base.CHECK + prompt))
        self.assertFalse(sd.base.check_shell(output))
        self.assertTrue(sd.base.check_shell(output + prompt))
        for field in (b"hw.activecpu: 1", b"hw.ncpu: 1", b"Darwin", b"System"):
            with self.assertRaises(RuntimeError):
                sd.base.check_shell(output.replace(field, b"unexpected") + prompt)


class TestSdFiles(unittest.TestCase):
    def test_layout_matches_header(self):
        header = (PI3 / "pi3_layout.h").read_text()
        for name, value in (("PHYS_BASE", sd.base.PHYS_BASE), ("TC_PA", sd.base.TC_PA), ("KC_PA", sd.base.KC_PA),
                            ("DT_PA", sd.base.DT_PA), ("BA_PA", sd.base.BA_PA), ("RD_PA", sd.base.RD_PA),
                            ("MEM_TOP", sd.base.MEM_TOP)):
            self.assertEqual(int(re.search(rf"#define PI3_{name}\s+(0x[0-9A-Fa-f]+)", header)[1], 16), value, name)

    def test_config(self):
        lines = (sd.CONFIG + sd.CONFIG_SCREEN).splitlines()
        self.assertIn("hdmi_cvt=800 480 60 6 0 0 0", lines)
        self.assertIn(f"initramfs {sd.PAYLOAD} {sd.base.PHYS_BASE:#010x}", lines)
        self.assertIn("gpu_mem=16", lines)
        self.assertLessEqual(max(map(len, lines)), 98)  # the firmware ignores the rest of a longer line

    def test_console(self):
        for serial, option in ((True, b"serial=3"), (False, b"serial=0")):
            args = sd.base.build_boot_args(0x1000, 0, "", serial)
            self.assertIn(option, args)
            self.assertEqual(struct.unpack_from("<Q", args, 48)[0], 0)  # text mode, or XNU draws nothing

    def test_failed_build_does_not_publish(self):
        with tempfile.TemporaryDirectory() as td:
            dest = Path(td, "boot")
            with patch.object(sys, "argv", ["builder", "--test", "--firmware", td, "--out", str(dest)]):
                with self.assertRaisesRegex(SystemExit, "missing or invalid firmware"):
                    sd.main()
                self.assertFalse(dest.exists())
                Path(td, "bootcode.bin").write_bytes(b"bad")
                with self.assertRaisesRegex(SystemExit, "unexpected bootcode.bin"):
                    sd.main()
                self.assertFalse(dest.exists())
                dest.mkdir()
                marker = dest / "config.txt"
                marker.write_bytes(b"existing")
                with patch("sys.stderr"), self.assertRaises(SystemExit):
                    sd.main()
                self.assertEqual(marker.read_bytes(), b"existing")

    def test_payload(self):
        with tempfile.TemporaryDirectory() as td:
            a, b, out = Path(td, "a"), Path(td, "b"), Path(td, "out")
            a.write_bytes(b"first")
            b.write_bytes(b"second")
            start = sd.base.PHYS_BASE
            manifest = sd.write_payload(out, [("a", start, a), ("b", start + 0x100, b)])
            self.assertEqual(manifest[1], ("b", start + 0x100, 6, zlib.crc32(b"second")))
            self.assertEqual(out.read_bytes(), b"first" + bytes(0xFB) + b"second")
            with self.assertRaises(SystemExit):
                sd.write_payload(out, [("a", start, a), ("b", start + 4, b)])
            self.assertEqual(out.read_bytes(), b"first" + bytes(0xFB) + b"second")
            with self.assertRaises(SystemExit):
                sd.write_payload(Path(td, "oversize"), [("a", sd.base.PANIC_PA - 4, a)])
            b.write_bytes(b"")
            with self.assertRaises(SystemExit):
                sd.write_payload(Path(td, "empty"), [("b", start, b)])


if __name__ == "__main__":
    unittest.main()
