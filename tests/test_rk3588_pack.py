"""Host unit tests for RK3588 EL2 topology, Non-Secure GICv3 IRQ dispatch, DW-8250 shim, and packer."""
from __future__ import annotations

import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
XLATE = ROOT / "malum-xlate"
if str(XLATE) not in sys.path:
    sys.path.insert(0, str(XLATE))

import inject_el1_shim as inj  # noqa: E402
import malum_pack_rk3588 as rk  # noqa: E402


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


def _synthetic_macho(vm_span: int, file_size: int | None = None) -> bytes:
    """Build a minimal valid 64-bit ARM64 Mach-O with one LC_SEGMENT_64."""
    fsz = vm_span if file_size is None else file_size
    buf = bytearray(max(fsz, 0x1000))
    struct.pack_into("<8I", buf, 0, rk.MH_MAGIC_64, rk.CPU_TYPE_ARM64, 0, 2, 1, 72, 0, 0)
    struct.pack_into("<2I", buf, 32, rk.LC_SEGMENT_64, 72)
    struct.pack_into("<16s4Q", buf, 40, b"__TEXT\x00".ljust(16, b"\x00"), rk.KC_VIRT_BASE, vm_span, 0, fsz)
    return bytes(buf)


def _synthetic_kc_for_uart_tests() -> bytearray:
    """Create a minimal buffer large enough to hold the 26B131 PL011 stubs and sleh_fiq rtcPop site."""
    end_va = max(va + len(words) * 4 for va, words, _ in inj.PL011_UART_HOOKS)
    end_va = max(end_va, inj.SLEH_FIQ_RTCPOP_VA + len(inj.SLEH_FIQ_RTCPOP_ORIG) * 4)
    end_va = max(end_va, inj.LOW_RESET_MPIDR_VA + len(inj.LOW_RESET_MPIDR_ORIG) * 4)
    kc = bytearray(end_va - inj.VIRT_BASE + 64)
    struct.pack_into(
        f"<{len(inj.SLEH_FIQ_RTCPOP_ORIG)}I",
        kc,
        inj.off(inj.SLEH_FIQ_RTCPOP_VA),
        *inj.SLEH_FIQ_RTCPOP_ORIG,
    )
    struct.pack_into(
        f"<{len(inj.LOW_RESET_MPIDR_ORIG)}I",
        kc,
        inj.off(inj.LOW_RESET_MPIDR_VA),
        *inj.LOW_RESET_MPIDR_ORIG,
    )
    for va, words, _ in inj.PL011_UART_HOOKS:
        struct.pack_into(f"<{len(words)}I", kc, inj.off(va), *words)
    return kc


class TestRk3588HostC(unittest.TestCase):
    def test_topology_and_gicv3_ns_state_machine_debug_and_release(self) -> None:
        src = ROOT / "tests" / "rk3588_host_test.c"
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"rk3588_host_test_{tag}"
                subprocess.run(
                    ["clang", "-Wall", "-Wextra", "-Werror", *flags, str(src), "-o", str(exe)],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], check=True)


class TestRk3588El2AndStage1(unittest.TestCase):
    def test_el2_builds_for_all_topologies_without_rwx(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for name, topo in rk.CPU_SETS.items():
                for m0 in (False, True) if name == "a55-1" else (False,):
                    blob, memsz = rk.compile_el2(work, topo, m0_probe=m0)
                    self.assertGreater(len(blob), 512)
                    self.assertLessEqual(memsz, rk.EL2_MAX_MEM)
            blob12, memsz12 = rk.compile_el2(work, rk.CPU_SETS["all"], m0_probe=False, mem=rk.MEM_PROFILES[12])
            self.assertGreater(len(blob12), 512)
            self.assertLessEqual(memsz12, rk.EL2_MAX_MEM)

    def test_stage1_assembles_for_m0_and_m1_with_ramdisk(self) -> None:
        cases = (
            (True, 0, False, rk.MEM_PROFILES[3], 0x48800000),
            (False, 0, True, rk.MEM_PROFILES[3], 0x48800000),
            (False, 0x4000, True, rk.MEM_PROFILES[3], 0x48800000),
            (False, 0, False, rk.MEM_PROFILES[3], 0x48800000),
            (False, 0x4000, True, rk.MEM_PROFILES[12], 0x106800000),
        )
        for m0, rd_sz, rtc_shim, mem, top_kd in cases:
            blob = rk.build_stage1(
                total_sz=0x40000,
                el2_off=rk.STAGE1_LIMIT,
                el2_sz=0x2400,
                tc_off=0x5000,
                tc_sz=0x1000,
                dt_off=0x6000,
                dt_sz=0xE000,
                off_fdt=0x100,
                ba_off=0x14000,
                ba_sz=0x1000,
                kc_off=0x15000,
                kc_sz=0x20000,
                rd_sz=rd_sz,
                rd_magic_off=0x200,
                rd_magic_u64=struct.unpack_from("<Q", b"EFI PART", 0)[0],
                rd_crc32=0x12345678,
                top_kd=top_kd,
                m0_probe=m0,
                use_rtc_scratch=rtc_shim,
                mem=mem,
            )
            self.assertLessEqual(len(blob), rk.STAGE1_LIMIT)
            self.assertEqual(blob[0x38:0x3C], b"ARM\x64")


class TestRk3588LayoutAndContracts(unittest.TestCase):
    def test_phys_virt_alignment_invariant(self) -> None:
        rk.check_phys_virt_alignment(rk.PHYS_BASE, rk.VIRT_BASE)
        self.assertEqual(rk.TC_PA, rk.PHYS_BASE)
        self.assertLess(rk.TC_PA, rk.KC_PA)
        self.assertEqual(rk.VIRT_BASE + (rk.KC_PA - rk.PHYS_BASE), rk.KC_VIRT_BASE)
        with self.assertRaises(ValueError):
            rk.check_phys_virt_alignment(0x42000000, rk.VIRT_BASE)  # wrong 32 MiB offset
        with self.assertRaises(ValueError):
            rk.check_phys_virt_alignment(0x43005000, rk.VIRT_BASE)  # not 16 KiB aligned

    def test_memory_layout_positive_and_negative_bounds(self) -> None:
        intervals, top_kd, panic_pa, managed_mem = rk.validate_memory_layout(
            el2_mem_sz=0x10000,
            img_sz=0x05200000,
            kc_vm_span=0x04DE4000,
            dt_sz=0xE000,
            tc_sz=0x80000,
            rd_sz=358 * 1024 * 1024,
            m0_probe=False,
        )
        self.assertIn("fdt_copy", intervals)
        self.assertIn("el2_stacks", intervals)
        self.assertIn("rtc_scratch_shim", intervals)
        self.assertEqual(intervals["rtc_scratch_shim"], (rk.RTC_SCRATCH_PA, rk.RTC_SCRATCH_PA + rk.RTC_SCRATCH_SIZE))
        self.assertEqual(rk.RTC_SCRATCH_PA % 0x4000, 0)
        self.assertEqual(rk.RTC_SCRATCH_SIZE % 0x4000, 0)
        self.assertLess(top_kd, panic_pa)
        self.assertEqual(panic_pa + rk.PANIC_SIZE, rk.PHYS_BASE + rk.MEM_SIZE)
        self.assertEqual(managed_mem, rk.MEM_SIZE - rk.PANIC_SIZE)

        # TrustCache colliding with KC_PA (exceeding pre-kernel 1 MiB window) must fail
        with self.assertRaises(ValueError):
            rk.validate_memory_layout(
                el2_mem_sz=0x10000,
                img_sz=0x05200000,
                kc_vm_span=0x04DE4000,
                dt_sz=0xE000,
                tc_sz=(rk.KC_PA - rk.TC_PA) + 0x40,
                rd_sz=0,
            )

        # Kernel VM span colliding with DT_PA must fail
        with self.assertRaises(ValueError):
            rk.validate_memory_layout(
                el2_mem_sz=0x10000,
                img_sz=0x05200000,
                kc_vm_span=(rk.DT_PA - rk.KC_PA) + 0x4000,
                dt_sz=0xE000,
                tc_sz=0x80000,
                rd_sz=0,
            )

        # Preloaded RAMDisk colliding with U-Boot image load @ 0x28000000 must fail
        with self.assertRaises(ValueError):
            rk.validate_memory_layout(
                el2_mem_sz=0x10000,
                img_sz=0x05200000,
                kc_vm_span=0x04DE4000,
                dt_sz=0xE000,
                tc_sz=0x80000,
                rd_sz=(rk.UBOOT_IMAGE_PA - rk.INITRD_STAGE_PA) + 0x1000,
            )

        # DRAM exceeding RK3588 safe ceiling 0xec000000 must fail
        with self.assertRaises(ValueError):
            rk.validate_memory_layout(
                el2_mem_sz=0x10000,
                img_sz=0x10000,
                kc_vm_span=0x10000,
                dt_sz=0x1000,
                tc_sz=0x1000,
                rd_sz=0,
                mem_size=0xB0000000,
            )

        # 12 GiB High-DRAM profile (16 GB ROCK 5B Bank 1) must validate cleanly and stay below 0x3fc000000
        mem12 = rk.MEM_PROFILES[12]
        rk.check_phys_virt_alignment(mem12.phys_base, rk.VIRT_BASE)
        iv12, top12, panic12, man12 = rk.validate_memory_layout(
            el2_mem_sz=0x10000,
            img_sz=0x05200000,
            kc_vm_span=0x04DE4000,
            dt_sz=0xE000,
            tc_sz=0x80000,
            rd_sz=358 * 1024 * 1024,
            m0_probe=False,
            mem=mem12,
        )
        self.assertGreaterEqual(iv12["trustcache"][0], 0x100000000)
        self.assertLessEqual(panic12 + rk.PANIC_SIZE, rk.HIGH_DRAM_CEILING)
        self.assertGreater(man12, 11 * 1024**3)
        self.assertLess(top12, panic12)
        with self.assertRaises(ValueError):
            rk.validate_memory_layout(
                el2_mem_sz=0x10000,
                img_sz=0x10000,
                kc_vm_span=0x10000,
                dt_sz=0x1000,
                tc_sz=0x1000,
                rd_sz=0,
                mem=mem12,
                mem_size=0x300000000,  # exceeds HIGH_DRAM_CEILING 0x3fc000000
            )

    def test_macho_vm_span_respects_vmsize_over_filesize(self) -> None:
        buf = _synthetic_macho(vm_span=0x05000000, file_size=0x2000)
        self.assertEqual(rk.parse_macho_vm_span(buf), 0x05000000)
        with self.assertRaises(ValueError):
            rk.parse_macho_vm_span(b"not-a-macho" * 8)

    def test_ramdisk_header_and_uboot_script(self) -> None:
        gpt = bytearray(0x2000)
        gpt[0x200:0x208] = b"EFI PART"
        off, magic = rk.check_ramdisk_header(bytes(gpt))
        self.assertEqual(off, 0x200)
        self.assertEqual(magic, struct.unpack_from("<Q", b"EFI PART", 0)[0])

        with self.assertRaises(ValueError):
            rk.check_ramdisk_header(bytes(0x2000))

        script = rk.render_uboot_script("kernel_rk3588_macos27.img", 0x12345, "ramdisk_gpt.raw", 0x67890)
        self.assertIn('test "${filesize}" != "12345"', script)
        self.assertIn('test "${filesize}" != "67890"', script)
        self.assertIn("booti 0x28000000 - ${fdtcontroladdr}", script)
        self.assertNotIn("usb start", script)

        usb_script = rk.render_uboot_script(
            "kernel_rk3588_macos27.img", 0x12345, "ramdisk_gpt.raw", 0x67890, init_dwc3_usb=True
        )
        self.assertIn("unbind /usb@fc800000", usb_script)
        self.assertIn("usb start", usb_script)


class TestDw8250ShimInjection(unittest.TestCase):
    def test_dw8250_hooks_validate_inject_reinject_and_restore(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            shim, syms = inj.compile_shim(Path(td))
        self.assertGreater(len(shim), 1024)
        for _, _, sym in inj.PL011_UART_HOOKS:
            self.assertIn(sym, syms)
            self.assertTrue(inj.SHIM_VA <= syms[sym] < inj.CACHE_VA)

        kc = _synthetic_kc_for_uart_tests()
        inj.check_sleh_fiq_layout(kc)

        # Default --uart pl011 leaves all 5 PL011 functions untouched
        orig_snapshot = bytes(kc)
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011"), 0)
        self.assertEqual(bytes(kc), orig_snapshot)

        # --uart dw8250 patches all 5 functions cleanly
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250"), 5)
        for va, orig, sym in inj.PL011_UART_HOOKS:
            self.assertEqual(inj.branch_target(va, inj.rd32(kc, va)), syms[sym])
            tail = struct.unpack_from(f"<{len(orig) - 1}I", kc, inj.off(va + 4))
            self.assertEqual(tail, orig[1:])

        # --reinject --uart dw8250 is idempotent
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250", allow_already_patched=True), 5)

        # --reinject --uart pl011 restores original PL011 stubs
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011", allow_already_patched=True), 0)
        self.assertEqual(bytes(kc), orig_snapshot)

        # Malformed surrounding instruction aborts without mutating any byte
        bad = bytearray(orig_snapshot)
        va0, _, _ = inj.PL011_UART_HOOKS[2]
        inj.wr32(bad, va0 + 8, 0xD503201F)
        bad_before = bytes(bad)
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(bad, syms, uart_mode="dw8250")
        self.assertEqual(bytes(bad), bad_before)

        # Out-of-range symbol rejected without mutating any byte
        bad_syms = dict(syms)
        bad_syms["malum_dw8250_td0"] = inj.CACHE_VA + 0x100
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(kc, bad_syms, uart_mode="dw8250")
        self.assertEqual(bytes(kc), orig_snapshot)

    def test_low_reset_mpidr_16bit_patch_reinject_restore_and_reject(self) -> None:
        kc = _synthetic_kc_for_uart_tests()
        orig = bytes(kc)
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False))
        self.assertEqual(bytes(kc), orig)

        self.assertTrue(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True))
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 4), inj.LOW_RESET_MPIDR_16BIT_INSN)
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA), inj.LOW_RESET_MPIDR_ORIG[0])
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 8), inj.LOW_RESET_MPIDR_ORIG[2])

        # Idempotent --reinject
        self.assertTrue(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True, allow_already_patched=True))
        # Restore back to stock #0xff
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False, allow_already_patched=True))
        self.assertEqual(bytes(kc), orig)

        # Malformed neighbor rejected without mutation
        bad = bytearray(orig)
        inj.wr32(bad, inj.LOW_RESET_MPIDR_VA, 0xD503201F)
        snap = bytes(bad)
        with self.assertRaises(RuntimeError):
            inj.ensure_low_reset_mpidr_mask(bad, mpidr_16bit=True)
        self.assertEqual(bytes(bad), snap)


class TestRk3588KextAndUsb(unittest.TestCase):
    def test_rk3588_kext_compiles_cleanly_with_synthetic_kpi(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            subprocess.run(
                [
                    "python3",
                    str(ROOT / "malum-kext" / "build_rk3588_kext.py"),
                    "--compile-only",
                    "--synthetic-kpi",
                    "--build-dir",
                    td,
                ],
                env=_clean_env(),
                check=True,
            )

    def test_single_interrupter_patches_apply_reapply_and_fail_closed(self) -> None:
        sys.path.insert(0, str(ROOT / "malum-kext"))
        import build_rk3588_kext as rk_kext

        base = 0x10000
        sym_bases: dict[str, int] = {}
        cursor = base
        for sym, _, _, _, _ in rk_kext.SINGLE_INTERRUPTER_PATCHES:
            if sym not in sym_bases:
                sym_bases[sym] = cursor
                cursor += 0x4000
        kc = bytearray(cursor - base + 0x4000)
        for sym, rel, expected, _, _ in rk_kext.SINGLE_INTERRUPTER_PATCHES:
            struct.pack_into("<I", kc, (sym_bases[sym] + rel) - base, expected)
        orig = bytes(kc)

        log1 = rk_kext.apply_single_interrupter_patches(kc, sym_bases, virt_base=base)
        self.assertEqual(len(log1), len(rk_kext.SINGLE_INTERRUPTER_PATCHES))
        for sym, rel, _, repl, _ in rk_kext.SINGLE_INTERRUPTER_PATCHES:
            self.assertEqual(struct.unpack_from("<I", kc, (sym_bases[sym] + rel) - base)[0], repl)

        # Idempotent re-application succeeds
        log2 = rk_kext.apply_single_interrupter_patches(kc, sym_bases, virt_base=base)
        self.assertEqual(len(log2), len(rk_kext.SINGLE_INTERRUPTER_PATCHES))

        # Unexpected instruction aborts atomically without mutating any byte
        bad = bytearray(orig)
        bad_sym, bad_rel, _, _, _ = rk_kext.SINGLE_INTERRUPTER_PATCHES[-1]
        struct.pack_into("<I", bad, (sym_bases[bad_sym] + bad_rel) - base, 0xDEADBEEF)
        bad_snap = bytes(bad)
        with self.assertRaises(RuntimeError):
            rk_kext.apply_single_interrupter_patches(bad, sym_bases, virt_base=base)
        self.assertEqual(bytes(bad), bad_snap)

    def test_dma32_pool_and_tables_debug_and_release(self) -> None:
        cpp_src = r"""
#include "rk3588_dma32.hpp"
using namespace ravyn::rk3588_dma32;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
int main() {
    PageBitmapPool<64u> pool;
    CHECK(!pool.init(0x50000000ULL, 0x100000u, 0u));
    CHECK(!pool.init(0x50000000ULL, 0x100000u, 65u));
    CHECK(!pool.init(0x50001000ULL, 0x100000u, 16u)); /* misaligned PA */
    CHECK(!pool.init(0x50000000ULL, 0x101000u, 16u)); /* misaligned VA */
    CHECK(!pool.init(0x100000000ULL, 0x100000u, 16u)); /* >= 4 GiB */
    CHECK(pool.init(0x50000000ULL, 0x200000u, 16u));
    CHECK(pool.total_pages() == 16u && pool.used_pages() == 0u);

    auto a1 = pool.alloc_pages(3u, 1u);
    CHECK(a1.valid() && a1.pa == 0x50000000ULL && a1.va == 0x200000u && a1.pages == 3u);
    auto a2 = pool.alloc_pages(4u, 4u); /* aligned to 4 pages -> starts at page 4 */
    CHECK(a2.valid() && a2.pa == 0x50000000ULL + 4u * kPageSize && a2.pages == 4u);
    CHECK(!pool.alloc_pages(1u, 3u).valid()); /* non power-of-2 align */
    CHECK(!pool.alloc_pages(10u, 1u).valid()); /* > remaining contiguous */
    auto a3 = pool.alloc_pages(8u, 1u); /* pages 8..15 */
    CHECK(a3.valid() && a3.pa == 0x50000000ULL + 8u * kPageSize);
    CHECK(pool.used_pages() == 15u);
    CHECK(!pool.free_pages(0x4FFF0000ULL, 1u)); /* below base */
    CHECK(!pool.free_pages(0x50001000ULL, 1u)); /* misaligned */
    CHECK(pool.free_pages(a2.pa, a2.pages));
    CHECK(!pool.free_pages(a2.pa, a2.pages)); /* double free rejected */
    CHECK(pool.used_pages() == 11u);
    auto a4 = pool.alloc_pages(4u, 4u);
    CHECK(a4.valid() && a4.pa == a2.pa);

    RingTable<4u> rings;
    int m1 = 1, m2 = 2;
    RingEntry r1{&m1, 0x50000000ULL, 0x200000u, 0x101000000ULL, 0x4000u, 1u};
    CHECK(rings.insert(r1) && rings.count() == 1u);
    CHECK(!rings.insert(r1)); /* duplicate rejected */
    CHECK(rings.find(&m1) && rings.find(&m1)->low_pa == 0x50000000ULL);
    CHECK(!rings.find(&m2));
    RingEntry out_r{};
    CHECK(rings.remove(&m1, out_r) && out_r.low_va == 0x200000u && rings.count() == 0u);
    CHECK(!rings.remove(&m1, out_r));

    BounceTable<4u> bounces;
    int c1 = 1, c2 = 2;
    CHECK(bounces.add({&c1, 0x102000000ULL, 0x51000000ULL, 0x300000u, 0x4000u, 1u, 1u}));
    CHECK(bounces.add({&c1, 0x102004000ULL, 0x51004000ULL, 0x304000u, 0x2000u, 1u, 1u}));
    CHECK(bounces.add({&c2, 0x103000000ULL, 0x51008000ULL, 0x308000u, 0x4000u, 1u, 2u}));
    CHECK(bounces.count() == 3u);
    BounceEntry out_b{};
    CHECK(bounces.remove_by_pa(0x51004000ULL, out_b) && out_b.length == 0x2000u && bounces.count() == 2u);
    CHECK(bounces.pop_for_cmd(&c1, out_b) && out_b.bounce_pa == 0x51000000ULL);
    CHECK(!bounces.pop_for_cmd(&c1, out_b));
    CHECK(bounces.pop_for_cmd(&c2, out_b) && out_b.bounce_pa == 0x51008000ULL && bounces.count() == 0u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_dma32.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_dma32_{tag}"
                subprocess.run(
                    [
                        "clang++",
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{ROOT / 'malum-kext'}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_dma32_bounce_patches_and_12g_layout_and_root_dev(self) -> None:
        sys.path.insert(0, str(ROOT / "malum-kext"))
        import build_rk3588_kext as rk_kext

        # Validate --mem-gb 12 reserves Low-DRAM DMA pool without any overlap
        intervals, _, _, _ = rk.validate_memory_layout(
            el2_mem_sz=0x6000,
            img_sz=86 * 1024 * 1024,
            kc_vm_span=81 * 1024 * 1024,
            dt_sz=0x10000,
            tc_sz=0x4000,
            rd_sz=0,
            apple_usb=True,
            mem=rk.MEM_PROFILES[12],
        )
        self.assertEqual(intervals["usb_low_dram_dma32"], rk.USB_DMA32_POOL_REGION)

        # Validate --root-dev boot-args variants and malformed input rejection
        topo = rk.CPU_SETS["all"]
        ba_disk = rk.build_boot_args(
            dt_sz=0x1000, managed_mem=0x10000000, top_kd=0x107000000, topo=topo,
            rd_sz=0, extra_args="malum_usb=apple", root_dev="disk2s1", mem=rk.MEM_PROFILES[12],
        )
        cmd_disk = ba_disk[0x6C : 0x6C + 512].split(b"\0", 1)[0].decode()
        self.assertIn("rd=disk2s1", cmd_disk)
        self.assertNotIn("rd=disk1s1", cmd_disk)

        ba_sys = rk.build_boot_args(
            dt_sz=0x1000, managed_mem=0x10000000, top_kd=0x107000000, topo=topo,
            rd_sz=0, extra_args="malum_usb=apple", root_dev="system", mem=rk.MEM_PROFILES[12],
        )
        cmd_sys = ba_sys[0x6C : 0x6C + 512].split(b"\0", 1)[0].decode()
        self.assertNotIn("rd=", cmd_sys)

        with self.assertRaises(ValueError):
            rk.build_boot_args(
                dt_sz=0x1000, managed_mem=0x10000000, top_kd=0x107000000, topo=topo,
                rd_sz=0, extra_args="", root_dev="disk2s1 -s", mem=rk.MEM_PROFILES[12],
            )

        # Validate apply_dma32_bounce_patches fail-closed on missing layout instructions
        kc = bytearray(0x4000)
        kc_syms = {
            "__ZN12IODMACommand8completeEbb": 0x10000,
            "__ZN24IOBufferMemoryDescriptor14getBytesNoCopyEv": 0x10100,
            "__ZN24IOBufferMemoryDescriptor14getBytesNoCopyEmm": 0x10120,
            "__ZN24IOBufferMemoryDescriptor4freeEv": 0x10140,
            rk_kext.DMA32_GOT_IMPORT: 0x10200,
        }
        kext_syms = {
            "ravyn_apple_usb_get_bytes_hook": 0x11000,
            "ravyn_apple_usb_get_bytes_range_hook": 0x11040,
            "ravyn_apple_usb_iobuf_free_hook": 0x11080,
            rk_kext.DMA32_GOT_WRAPPER: 0x110C0,
        }
        with self.assertRaises(RuntimeError):
            rk_kext.apply_dma32_bounce_patches(kc, bytes(kc), kc_syms, kext_syms, 0x11000, 0x12000, virt_base=0x10000)
        # Put layout words in place, but wrong instruction at getBytesNoCopy -> must still fail closed
        struct.pack_into("<I", kc, 0x20, rk_kext.LDR_X22_X0_112)
        struct.pack_into("<I", kc, 0x24, rk_kext.LDR_X19_X22_176)
        snap = bytes(kc)
        with self.assertRaises(RuntimeError):
            rk_kext.apply_dma32_bounce_patches(kc, snap, kc_syms, kext_syms, 0x11000, 0x12000, virt_base=0x10000)
        self.assertEqual(bytes(kc), snap)

    def test_dwmmc_proto_helpers_debug_and_release(self) -> None:
        cpp_src = r"""
#include "rk3588_dwmmc_proto.hpp"
#include "sd_cid.hpp"
using namespace ravyn::rk3588_dwmmc;
#define CHECK(cond) do { if (!(cond)) return __LINE__; } while (0)
int main() {
    /* CMD0 with init sequence */
    const uint32_t c0 = encode_cmd(0u, RespType::None, false, false, false, true);
    CHECK((c0 & 0x3Fu) == 0u && (c0 & kCmdStart) && (c0 & kCmdUseHoldReg) && (c0 & kCmdInit));
    CHECK((c0 & (kCmdRespExp | kCmdDataExp)) == 0u);

    /* CMD18 multi-block read with auto-stop */
    const uint32_t c18 = encode_cmd(18u, RespType::R1, true, false, true, false);
    CHECK((c18 & 0x3Fu) == 18u && (c18 & kCmdRespExp) && (c18 & kCmdRespCrc));
    CHECK((c18 & kCmdDataExp) && !(c18 & kCmdDataWr) && (c18 & kCmdSendStop) && (c18 & kCmdPrvDatWait));

    /* CMD25 multi-block write with auto-stop */
    const uint32_t c25 = encode_cmd(25u, RespType::R1, true, true, true, false);
    CHECK((c25 & 0x3Fu) == 25u && (c25 & kCmdDataExp) && (c25 & kCmdDataWr) && (c25 & kCmdSendStop));

    /* CSD v2.0 (SDXC 128 GiB: C_SIZE = 249855 -> (249855+1)*1024 = 255852544 blocks = 122 GiB) */
    const uint32_t c_size = 249855u; /* 0x03CFFF */
    const uint32_t csd_v2[4] = {0u, (c_size & 0xFFFFu) << 16, (c_size >> 16) & 0x3Fu, 0x400E0032u};
    CHECK(decode_csd_blocks(csd_v2) == (static_cast<uint64_t>(c_size) + 1ULL) * 1024ULL);

    /* CSD v1.0 (SDSC: READ_BL_LEN=9 (512B), C_SIZE=3999, C_SIZE_MULT=7 (mult=512) -> 4000*512 blocks) */
    const uint32_t c1 = 3999u;
    const uint32_t csd_v1[4] = {0u, ((c1 & 0x3u) << 30) | (7u << 15), (9u << 16) | (c1 >> 2), 0x00260032u};
    CHECK(decode_csd_blocks(csd_v1) == 4000ULL * 512ULL);

    /* Invalid CSD structure (2) returns 0 */
    const uint32_t csd_bad[4] = {0u, 0u, 0u, 0x80000000u};
    CHECK(decode_csd_blocks(csd_bad) == 0ULL);

    /* dw_mmc raw R2 CID -> SDHCI shift -> ravyn::sd::decode_sdhci_cid */
    /* MID=0x1b (Samsung), OID="SM", PNM="ED2S5", PRV=0x30 (3.0) */
    const uint32_t cid_dw[4] = {0x00000001u, 0x35300000u, 0x44325335u, 0x1B534D45u};
    uint32_t cid_sdhci[4] = {};
    dwmmc_r2_to_sdhci(cid_dw, cid_sdhci);
    const auto id = ravyn::sd::decode_sdhci_cid(cid_sdhci, true);
    CHECK(id.valid && id.mid == 0x1Bu && id.oid[0] == 'S' && id.oid[1] == 'M');
    CHECK(id.pnm[0] == 'E' && id.pnm[1] == 'D' && id.pnm[2] == '2' && id.pnm[3] == 'S' && id.pnm[4] == '5');

    /* Bounds & overflow validation */
    CHECK(validate_io_range(0ULL, 128ULL, 1000ULL, 128ULL * 512ULL));
    CHECK(!validate_io_range(0ULL, 0ULL, 1000ULL, 512ULL));
    CHECK(!validate_io_range(1000ULL, 1ULL, 1000ULL, 512ULL));
    CHECK(!validate_io_range(999ULL, 2ULL, 1000ULL, 1024ULL));
    CHECK(!validate_io_range(0ULL, 2ULL, 1000ULL, 512ULL));
    CHECK(!validate_io_range(0ULL, UINT64_MAX, UINT64_MAX, UINT64_MAX));

    /* HCON & FIFOTH helpers */
    CHECK(hcon_data_width_bits(1u << 7) == 32u);
    CHECK(hcon_data_width_bits(2u << 7) == 64u);
    CHECK(fifo_count(128u << 17) == 128u);
    CHECK(((fifoth_value(256u) >> 16) & 0xFFFu) == 127u);
    CHECK((fifoth_value(256u) & 0xFFFu) == 128u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_dwmmc.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_dwmmc_{tag}"
                subprocess.run(
                    [
                        "clang++",
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{ROOT / 'malum-kext'}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_trustcache_merge_and_sd_image_layout(self) -> None:
        import build_rk3588_sd_image as sd_img
        import trustcache_merge as tcm

        # Synthetic TCv1 (22B entries) + TCv2 (24B entries with non-zero constraint) -> sorted deduped v2
        h_a = bytes([0xAA]) * 20
        h_b = bytes([0x11]) * 20
        h_c = bytes([0x55]) * 20
        uid = bytes(range(16))
        tc1 = struct.pack("<I", 1) + uid + struct.pack("<I", 2) + (h_a + b"\x02\x00") + (h_b + b"\x02\x01")
        tc2 = struct.pack("<I", 2) + uid + struct.pack("<I", 2) + (h_a + b"\x02\x00\x05\x00") + (h_c + b"\x02\x00\x07\x00")
        merged, cnt = tcm.merge_trustcaches([tc1, tc2])
        self.assertEqual(cnt, 3)
        self.assertEqual(struct.unpack_from("<II", merged, 0), (1, 8))
        self.assertEqual(struct.unpack_from("<I", merged, 8)[0], 2)
        self.assertEqual(struct.unpack_from("<I", merged, 28)[0], 3)
        ents = [merged[32 + i * 24 : 32 + (i + 1) * 24] for i in range(3)]
        self.assertEqual([e[:20] for e in ents], [h_b, h_c, h_a])
        for e in ents:
            self.assertEqual(e[22:24], b"\x00\x00")  # constraint_category cleared
        with self.assertRaises(ValueError):
            tcm.merge_trustcaches([b"bad"])

        # Validate ROCK 5B SD card 3-partition GPT layout math
        lay = sd_img.compute_sd_layout(sd_img.parse_size_bytes("28g"))
        self.assertEqual(lay.boot_first_lba, 32768)
        self.assertEqual(lay.apfs_first_lba, lay.boot_last_lba + 1)
        self.assertEqual(lay.isc_first_lba, lay.apfs_last_lba + 1)
        self.assertLess(lay.isc_last_lba, lay.total_lbas - 34)
        for lba in (lay.boot_first_lba, lay.apfs_first_lba, lay.isc_first_lba):
            self.assertEqual((lba * 512) % (1 << 20), 0)
        with self.assertRaises(ValueError):
            sd_img.compute_sd_layout(sd_img.parse_size_bytes("16g"))
        scr = sd_img.make_uboot_scr(b"echo hi\n", "test")
        self.assertEqual(struct.unpack_from(">I", scr, 0)[0], 0x27051956)

    def test_rtl8125_proto_host_unit(self) -> None:
        """Compile and run Debug+Release host unit tests for RK3588 RTL8125B protocol logic."""
        import shutil

        if shutil.which("clang++") is None:
            self.skipTest("clang++ not installed")

        uboot_pcie = rk.render_uboot_script("k.img", 0x1000, None, 0, init_dwc3_usb=True, init_pcie=True)
        self.assertIn("pci enum\n", uboot_pcie)
        self.assertIn("usb start\n", uboot_pcie)

        cpp_src = r"""
#include <stdio.h>
#include <stdlib.h>
#include "rk3588_rtl8125_proto.hpp"

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
            return 1;                                                                                 \
        }                                                                                             \
    } while (0)

int main() {
    using namespace ravyn::rk3588_rtl8125;

    // 1. PCIe LTSSM L0 + link-up detection
    CHECK(ltssm_link_up(0x00030011u));
    CHECK(!ltssm_link_up(0x00020011u));
    CHECK(!ltssm_link_up(0x00030000u));
    CHECK(!ltssm_link_up(0x00000000u));
    CHECK(atu_cfg0_target(0x41u, 0u, 0u) == 0x41000000u);

    // 2. PCI VID/DID + BAR2 decoding and DTB range translation
    CHECK(is_supported_rtl8125_id(0x812510ECu));
    CHECK(!is_supported_rtl8125_id(0x816810ECu));
    CHECK(!is_supported_rtl8125_id(0xFFFFFFFFu));

    uint64_t pci_addr = 0;
    CHECK(decode_pci_mem_bar(0xF4200004u, 0x00000000u, pci_addr) && pci_addr == 0xF4200000ULL);
    CHECK(pci_bar_to_cpu_pa(pci_addr, kRtl8125MmioSize) == 0xF4200000ULL);
    CHECK(decode_pci_mem_bar(0x4000000Cu, 0x00000000u, pci_addr) && pci_addr == 0x40000000ULL);
    CHECK(pci_bar_to_cpu_pa(pci_addr, kRtl8125MmioSize) == 0x0A00000000ULL);
    CHECK(pci_bar_to_cpu_pa(0x40010000ULL, kRtl8125MmioSize) == 0x0A00010000ULL);
    CHECK(!decode_pci_mem_bar(0x00001001u, 0u, pci_addr)); // I/O BAR rejected
    CHECK(!decode_pci_mem_bar(0x00000004u, 0u, pci_addr)); // zero address rejected
    CHECK(!decode_pci_mem_bar(0xFFFFFFFFu, 0xFFFFFFFFu, pci_addr));
    CHECK(pci_bar_to_cpu_pa(0xF4FFE000ULL, kRtl8125MmioSize) == 0ULL); // straddles end of MMIO32
    CHECK(pci_bar_to_cpu_pa(0x10000000ULL, kRtl8125MmioSize) == 0ULL); // outside DTB ranges
    CHECK(pci_bar_to_cpu_pa(0xFFFFFFFFFFFFF000ULL, kRtl8125MmioSize) == 0ULL); // overflow guard

    // 3. PHYstatus decoding (2500/1000/100/10, duplex, link down, 0xFFFF PCIe fault)
    auto p2500 = decode_phy_status(kPhyLinkStatus | kPhy2500MbpsF | kPhyFullDup);
    CHECK(p2500.up && p2500.speed_mbps == 2500u && p2500.full_duplex && !p2500.hw_fault);
    auto p1000 = decode_phy_status(kPhyLinkStatus | kPhy1000MbpsF | kPhyFullDup);
    CHECK(p1000.up && p1000.speed_mbps == 1000u && p1000.full_duplex && !p1000.hw_fault);
    auto p100h = decode_phy_status(kPhyLinkStatus | kPhy100Mbps);
    CHECK(p100h.up && p100h.speed_mbps == 100u && !p100h.full_duplex && !p100h.hw_fault);
    auto p10f = decode_phy_status(kPhyLinkStatus | kPhy10Mbps | kPhyFullDup);
    CHECK(p10f.up && p10f.speed_mbps == 10u && p10f.full_duplex && !p10f.hw_fault);
    auto pdown = decode_phy_status(0x0000u);
    CHECK(!pdown.up && pdown.speed_mbps == 0u && !pdown.hw_fault);
    auto pfault = decode_phy_status(0xFFFFu);
    CHECK(!pfault.up && pfault.hw_fault);

    // 4. RX/TX descriptor encoding & FCS-stripping RX decode
    CHECK(encode_rx_desc_opts1(2048u, false) == (kDescOwn | 2048u));
    CHECK(encode_rx_desc_opts1(2048u, true) == (kDescOwn | kDescRingEnd | 2048u));
    uint32_t flen = 0u;
    CHECK(decode_rx_desc(kDescFirstFrag | kDescLastFrag | 64u, 2044u, flen) && flen == 60u);
    CHECK(!decode_rx_desc(kDescOwn | kDescFirstFrag | kDescLastFrag | 64u, 2044u, flen));
    CHECK(!decode_rx_desc(kDescFirstFrag | kDescLastFrag | kRxDescResErr | 64u, 2044u, flen));
    CHECK(!decode_rx_desc(kDescFirstFrag | 64u, 2044u, flen));
    CHECK(!decode_rx_desc(kDescFirstFrag | kDescLastFrag | 17u, 2044u, flen)); // runt < 14+4
    CHECK(!decode_rx_desc(kDescFirstFrag | kDescLastFrag | 2050u, 2044u, flen)); // > max
    CHECK(encode_tx_desc_opts1(1514u, true, true, true) ==
          (kDescOwn | kDescFirstFrag | kDescLastFrag | kDescRingEnd | 1514u));

    // 5. RxConfig, GPHY_OCP encoding, & MAC validation
    CHECK((build_rx_config(false) & kRcrAcceptAllPhys) == 0u);
    CHECK((build_rx_config(true) & kRcrAcceptAllPhys) == kRcrAcceptAllPhys);
    CHECK((build_rx_config(false) & kRcrFetchDflt8125) == kRcrFetchDflt8125);
    CHECK(is_valid_ocp_reg(kOcpPhyBmcr) && is_valid_ocp_reg(kOcpPhy2500Adv));
    CHECK(!is_valid_ocp_reg(0u) && !is_valid_ocp_reg(0xA401u));
    CHECK(encode_gphy_ocp_read(kOcpPhyBmcr) == 0x52000000u);
    CHECK(encode_gphy_ocp_write(kOcpPhyBmcr, 0x1200u) == 0xD2001200u);
    CHECK(encode_gphy_ocp_write(kOcpPhy2500Adv, kAdv2500Full) ==
          (kOcpArFlag | (static_cast<uint32_t>(kOcpPhy2500Adv) << 15) | kAdv2500Full));
    uint8_t fb[6] = {};
    fill_fallback_mac(fb);
    CHECK(is_valid_unicast_mac(fb) && (fb[0] & 0x03u) == 0x02u);
    const uint8_t zero_mac[6] = {};
    const uint8_t bcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const uint8_t mcast_mac[6] = {0x01, 0x00, 0x5E, 0x00, 0x00, 0x01};
    CHECK(!is_valid_unicast_mac(zero_mac));
    CHECK(!is_valid_unicast_mac(bcast_mac));
    CHECK(!is_valid_unicast_mac(mcast_mac));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_rtl8125.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_rtl8125_{tag}"
                subprocess.run(
                    [
                        "clang++",
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{ROOT / 'malum-kext'}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_hdmi_vop2_proto_host_unit(self) -> None:
        """Compile and run Debug+Release host unit tests for RK3588 HDMI0/VOP2 protocol logic."""
        import shutil

        if shutil.which("clang++") is None:
            self.skipTest("clang++ not installed")

        cpp_src = r"""
#include <stdio.h>
#include "rk3588_hdmi_proto.hpp"

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
            return 1;                                                                                 \
        }                                                                                             \
    } while (0)

int main() {
    using namespace ravyn::rk3588_hdmi;

    // 1. HIWORD_UPDATE & CRU offsets
    CHECK(hiword_update(0x0001u, 0x0003u) == 0x00030001u);
    CHECK(hiword_update(0x00FFu, 0x000Fu) == 0x000F000Fu);
    CHECK(cru_clksel(112u) == 0x04C0u);
    CHECK(cru_clkgate(52u) == 0x08D0u);
    CHECK(cru_softrst(64u) == 0x0B00u);
    CHECK(cru_softrst(72u) == 0x0B20u);
    CHECK(cru_softrst(73u) == 0x0B24u);

    // 1b. DW-HDMI-QP CMU_STATUS AVP clock lock gate
    CHECK(dw_hdmi_qp_avp_clocks_ready(0x15u));
    CHECK(dw_hdmi_qp_avp_clocks_ready(0x000003D5u)); /* ignores unrelated audio/eARC bits */
    CHECK(!dw_hdmi_qp_avp_clocks_ready(0x00u));
    CHECK(!dw_hdmi_qp_avp_clocks_ready(0x2Au));
    CHECK(!dw_hdmi_qp_avp_clocks_ready(0x17u)); /* IPI_CLK_OFF still set */
    CHECK(!dw_hdmi_qp_avp_clocks_ready(0x05u)); /* LINKQPCLK not locked */

    // 2. CEA-861 VIC 16 (1920x1080@60Hz) VOP2 timing math
    CHECK(vop2_htotal_hs_end(kTiming1080p60) == ((2200u << 16) | 44u));
    CHECK(vop2_hact_st_end(kTiming1080p60) == ((192u << 16) | 2112u));
    CHECK(vop2_vtotal_vs_end(kTiming1080p60) == ((1125u << 16) | 5u));
    CHECK(vop2_vact_st_end(kTiming1080p60) == ((41u << 16) | 1121u));
    CHECK(vop2_pre_scan_htiming(kTiming1080p60, kVopVp0BgDlySdr) == (((54u + 960u - 1u) << 16) | 44u));
    CHECK(vop2_act_dsp_info(1920u, 1080u) == ((1079u << 16) | 1919u));
    CHECK(vop2_vir_stride_words(1920u * 4u) == 1920u);

    // 3. CEA-861 AVI InfoFrame checksum & DW-HDMI-QP register packing
    uint8_t avi[17] = {};
    build_avi_infoframe(16u, avi);
    CHECK(avi[0] == 0x82u && avi[1] == 0x02u && avi[2] == 0x0Du && avi[7] == 16u);
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 17u; ++i) sum += avi[i];
    CHECK((sum & 0xFFu) == 0u);

    uint32_t regs[5] = {};
    pack_dw_hdmi_qp_avi(avi, regs);
    CHECK(regs[0] == ((0x02u << 8) | (0x0Du << 16)));
    CHECK((regs[1] & 0xFFu) == avi[3]);
    CHECK(((regs[1] >> 8) & 0xFFu) == 0x10u);
    CHECK(((regs[2] >> 0) & 0xFFu) == 16u);

    // 4. Overlay/cursor edge clipping (HDMI-M2 2-layer compositor)
    ClipRect os{}, od{};
    CHECK(clip_overlay_rects({0, 0, 32, 32}, {100, 200, 32, 32}, 1920u, 1080u, os, od));
    CHECK(os.x == 0 && os.y == 0 && os.w == 32 && os.h == 32);
    CHECK(od.x == 100 && od.y == 200 && od.w == 32 && od.h == 32);
    // Partially off top-left edge
    CHECK(clip_overlay_rects({0, 0, 32, 32}, {-10, -4, 32, 32}, 1920u, 1080u, os, od));
    CHECK(os.x == 10 && os.y == 4 && os.w == 22 && os.h == 28);
    CHECK(od.x == 0 && od.y == 0 && od.w == 22 && od.h == 28);
    // Partially off bottom-right edge (2x scaled)
    CHECK(clip_overlay_rects({0, 0, 32, 32}, {1900, 1060, 64, 64}, 1920u, 1080u, os, od));
    CHECK(os.x == 0 && os.y == 0 && os.w == 10 && os.h == 10);
    CHECK(od.x == 1900 && od.y == 1060 && od.w == 20 && od.h == 20);
    // Completely off-screen rejected
    CHECK(!clip_overlay_rects({0, 0, 32, 32}, {1920, 0, 32, 32}, 1920u, 1080u, os, od));
    CHECK(!clip_overlay_rects({0, 0, 32, 32}, {-32, 10, 32, 32}, 1920u, 1080u, os, od));
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_hdmi.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_hdmi_{tag}"
                subprocess.run(
                    [
                        "clang++",
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{ROOT / 'malum-kext'}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_rk3588_thermal_fan_proto_host_unit(self) -> None:
        """Compile and run Debug+Release host unit tests for RK3588 TSADC & PWM1 fan helpers."""
        import shutil

        if shutil.which("clang++") is None:
            self.skipTest("clang++ not installed")

        cpp_src = r"""
#include <stdio.h>
#include "rk3588_thermal_proto.hpp"

#define CHECK(cond)                                                                                   \
    do {                                                                                              \
        if (!(cond)) {                                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                           \
            return 1;                                                                                 \
        }                                                                                             \
    } while (0)

int main() {
    using namespace ravyn::rk3588_thermal;

    // 1. TSADC 9-bit code -> milli-C interpolation (exact Linux v6.14 rk3588_code_table)
    int32_t mc = 0;
    CHECK(!tsadc_code_to_millic(0u, mc));
    CHECK(!tsadc_code_to_millic(214u, mc));
    CHECK(!tsadc_code_to_millic(511u, mc));
    CHECK(tsadc_code_to_millic(215u, mc) && mc == -40000);
    CHECK(tsadc_code_to_millic(285u, mc) && mc == 25000);
    CHECK(tsadc_code_to_millic(317u, mc) && mc > 54000 && mc < 55000);
    CHECK(tsadc_code_to_millic(350u, mc) && mc == 85000);
    CHECK(tsadc_code_to_millic(395u, mc) && mc == 125000);
    // Upper bits masked to 9-bit data field
    CHECK(tsadc_code_to_millic(0xFFFFFE00u | 285u, mc) && mc == 25000);

    // 2. milli-C -> TSADC hardware TSHUT code (120 C -> 389)
    CHECK(tsadc_millic_to_code(-50000) == 215u);
    CHECK(tsadc_millic_to_code(25000) == 285u);
    CHECK(tsadc_millic_to_code(85000) == 350u);
    CHECK(tsadc_millic_to_code(120000) == 389u);
    CHECK(tsadc_millic_to_code(130000) == 395u);

    // 3. PWM1 20 kHz duty ticks & GPIO0_C0 PMU2_IOC hiword update
    CHECK(pwm_duty_ticks(0u) == 0u);
    CHECK(pwm_duty_ticks(255u) == kPwmPeriodTicks);
    CHECK(pwm_duty_ticks(300u) == kPwmPeriodTicks);
    CHECK(pwm_duty_ticks(128u) == 602u);
    CHECK(hiword_update(kGpio0c0Pwm1M0Val, kGpio0c0MuxMask) == 0x000F0003u);
    CHECK(tsadc_data_reg(0u) == 0x2Cu && tsadc_data_reg(6u) == 0x44u);
    CHECK(tsadc_comp_shut_reg(0u) == 0x10Cu && tsadc_comp_shut_reg(6u) == 0x124u);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_thermal.cpp"
            src.write_text(cpp_src)
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"test_thermal_{tag}"
                subprocess.run(
                    [
                        "clang++",
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{ROOT / 'malum-kext'}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)


if __name__ == "__main__":
    unittest.main()
