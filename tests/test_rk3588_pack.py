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


if __name__ == "__main__":
    unittest.main()
