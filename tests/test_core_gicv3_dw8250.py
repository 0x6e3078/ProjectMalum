# SPDX-License-Identifier: MIT
"""Host & QEMU tests for opt-in core/kernel DW8250 UART, 16-bit MPIDR, and Non-Secure GICv3 hooks."""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "core" / "kernel"))
import inject_el1_shim as inj  # noqa: E402

TESTS = Path(__file__).resolve().parent
XLATE = ROOT / "core" / "kernel"
CC = "aarch64-linux-gnu-gcc"
QEMU = "qemu-system-aarch64"
QEMU_CFLAGS = [
    "-ffreestanding", "-nostdlib", "-static", "-no-pie", "-O2", "-Wall", "-Wextra", "-Werror",
    "-mcpu=cortex-a55", "-mgeneral-regs-only", "-mstrict-align", "-fno-pic", "-fno-stack-protector",
    "-Wno-unused-function", "-Wl,--build-id=none", "-Wl,--no-warn-rwx-segments", "-Wl,-Ttext=0x40080000",
]


def _host_cc() -> str:
    if sys.platform == "darwin" and Path("/usr/bin/clang").is_file():
        return "/usr/bin/clang"
    return shutil.which("clang") or shutil.which("gcc") or "cc"


def _make_synthetic_kc() -> bytearray:
    """Minimal synthetic vma2 26B131 kernelcache covering all shim, UART, and MPIDR sites."""
    max_va = max(
        inj.SHIM_VA + inj.SHIM_REGION,
        inj.PE_VA + 4,
        inj.IAR_VA + 4,
        inj.EOIR_VA + 4,
        inj.IRQ_VA + 4,
        inj.INIT_DIST_VA + 4,
        inj.INIT_CPU_VA + 4,
        inj.HOOK_VA + inj.HOOK_SLOTS * 4,
        inj.SLEH_FIQ_RTCPOP_VA + len(inj.SLEH_FIQ_RTCPOP_ORIG) * 4,
        inj.LOW_RESET_MPIDR_VA + len(inj.LOW_RESET_MPIDR_ORIG) * 4,
        *(va + len(orig) * 4 for va, orig, _ in inj.PL011_UART_HOOKS),
    )
    kc = bytearray(inj.off(max_va) + 64)
    for va, word in (
        (inj.PE_VA, inj.PE_ORIG),
        (inj.IAR_VA, inj.IAR_ORIG),
        (inj.EOIR_VA, inj.EOIR_ORIG),
        (inj.IRQ_VA, inj.IRQ_ORIG),
    ):
        inj.wr32(kc, va, word)
    for i, w in enumerate(inj.SLEH_FIQ_RTCPOP_ORIG):
        inj.wr32(kc, inj.SLEH_FIQ_RTCPOP_VA + i * 4, w)
    for va, orig, _ in inj.PL011_UART_HOOKS:
        for i, w in enumerate(orig):
            inj.wr32(kc, va + i * 4, w)
    for i, w in enumerate(inj.LOW_RESET_MPIDR_ORIG):
        inj.wr32(kc, inj.LOW_RESET_MPIDR_VA + i * 4, w)
    return kc


class CoreGicv3Dw8250Tests(unittest.TestCase):
    def test_gicv3_ns_dispatch_host_c_debug_and_release(self) -> None:
        cc = _host_cc()
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"gicv3_ns_{tag}"
                subprocess.run(
                    [
                        cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *flags,
                        f"-I{XLATE}",
                        str(TESTS / "gicv3_ns_host_test.c"),
                        "-o", str(exe),
                    ],
                    check=True,
                )
                subprocess.run([str(exe)], check=True)

    def test_default_shim_omits_opt_in_code_and_opt_in_compiles_cleanly(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            shim_def, syms_def = inj.compile_shim(Path(td) / "default")
            shim_opt, syms_opt = inj.compile_shim(Path(td) / "opt_in", gicv3_ns=True, dw8250_uart=True)

        # Default (Pi) build must NOT compile opt-in GICv3 NS or DW8250 symbols.
        self.assertIn("malum_gicv2_pe_fiq_init", syms_def)
        self.assertIn("malum_gicv2_sleh_irq_hook", syms_def)
        for sym in (
            "malum_gicv3_ns_pe_fiq_init",
            "malum_gicv3_ns_sleh_irq_hook",
            "malum_dw8250_init",
            "malum_dw8250_tr0",
            "malum_dw8250_td0",
            "malum_dw8250_rr0",
            "malum_dw8250_rd0",
        ):
            self.assertNotIn(sym, syms_def)
            self.assertIn(sym, syms_opt)
            self.assertGreaterEqual(syms_opt[sym], inj.SHIM_VA)
            self.assertLess(syms_opt[sym], inj.SHIM_VA + inj.SHIM_REGION)

        # Default install routes pe_fiq_init and sleh_irq to GICv2 and leaves irq_t+28 zeroed.
        kc_v2 = _make_synthetic_kc()
        inj.check_fresh(kc_v2)
        inj.install(kc_v2, shim_def, syms_def, gicv3_ns=False)
        tramp_v2 = (inj.SHIM_VA + len(shim_def) + 63) & ~63
        self.assertEqual(inj.branch_target(tramp_v2, inj.rd32(kc_v2, tramp_v2)), syms_def["malum_gicv2_pe_fiq_init"])
        irq_t_v2 = tramp_v2 + 3 * inj.TRAMP_STRIDE
        self.assertEqual(inj.branch_target(irq_t_v2, inj.rd32(kc_v2, irq_t_v2)), syms_def["malum_gicv2_sleh_irq_hook"])
        self.assertEqual(inj.rd32(kc_v2, irq_t_v2 + 28), 0)

        # Opt-in --gicv3-ns routes pe_fiq_init and sleh_irq to GICv3 NS and tags irq_t+28.
        kc_v3 = _make_synthetic_kc()
        inj.install(kc_v3, shim_opt, syms_opt, gicv3_ns=True)
        tramp_v3 = (inj.SHIM_VA + len(shim_opt) + 63) & ~63
        self.assertEqual(inj.branch_target(tramp_v3, inj.rd32(kc_v3, tramp_v3)), syms_opt["malum_gicv3_ns_pe_fiq_init"])
        irq_t_v3 = tramp_v3 + 3 * inj.TRAMP_STRIDE
        self.assertEqual(inj.branch_target(irq_t_v3, inj.rd32(kc_v3, irq_t_v3)), syms_opt["malum_gicv3_ns_sleh_irq_hook"])
        self.assertEqual(inj.rd32(kc_v3, irq_t_v3 + 28), inj.GICV3_NS_TRAMP_TAG)

    def test_reinject_refuses_to_silently_strip_opt_in_flags(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            shim_opt, syms_opt = inj.compile_shim(Path(td), gicv3_ns=True, dw8250_uart=True)

        kc = _make_synthetic_kc()
        inj.check_fresh(kc)
        inj.install(kc, shim_opt, syms_opt, gicv3_ns=True)
        inj.ensure_uart_hooks(kc, syms_opt, uart_mode="dw8250")
        inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True)
        old_end = inj.check_injected(kc)

        # Matching flags succeed.
        inj.check_reinject_opt_in_flags(kc, old_end=old_end, gicv3_ns=True, uart_mode="dw8250", mpidr_16bit=True)

        # Omitting all opt-in flags (plain --reinject) must fail loudly and list all three.
        with self.assertRaises(RuntimeError) as ctx:
            inj.check_reinject_opt_in_flags(kc, old_end=old_end, gicv3_ns=False, uart_mode="pl011", mpidr_16bit=False)
        msg = str(ctx.exception)
        self.assertIn("--gicv3-ns", msg)
        self.assertIn("--uart dw8250", msg)
        self.assertIn("--mpidr-16bit", msg)

        # Omitting any individual flag must also be rejected.
        for kwargs, expected in (
            ({"gicv3_ns": False, "uart_mode": "dw8250", "mpidr_16bit": True}, "--gicv3-ns"),
            ({"gicv3_ns": True, "uart_mode": "pl011", "mpidr_16bit": True}, "--uart dw8250"),
            ({"gicv3_ns": True, "uart_mode": "dw8250", "mpidr_16bit": False}, "--mpidr-16bit"),
        ):
            with self.assertRaises(RuntimeError) as one:
                inj.check_reinject_opt_in_flags(kc, old_end=old_end, **kwargs)
            self.assertIn(expected, str(one.exception))

    def test_dw8250_uart_hooks_apply_reinject_restore_and_reject(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            _, syms = inj.compile_shim(Path(td), dw8250_uart=True)
        kc = _make_synthetic_kc()

        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="pl011"), 0)
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250"), 5)
        for va, _, sym in inj.PL011_UART_HOOKS:
            self.assertEqual(inj.branch_target(va, inj.rd32(kc, va)), syms[sym])

        # Idempotent reinject succeeds; fresh inject on already-patched sites is rejected.
        self.assertEqual(inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250", allow_already_patched=True), 5)
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(kc, syms, uart_mode="dw8250", allow_already_patched=False)

        # Corrupted site fails loudly without modifying other sites.
        kc_bad = _make_synthetic_kc()
        inj.wr32(kc_bad, inj.PL011_UART_HOOKS[2][0] + 4, 0xD503201F)
        with self.assertRaises(RuntimeError):
            inj.ensure_uart_hooks(kc_bad, syms, uart_mode="dw8250")
        self.assertEqual(inj.rd32(kc_bad, inj.PL011_UART_HOOKS[0][0]), inj.PL011_UART_HOOKS[0][1][0])

    def test_low_reset_mpidr_mask_apply_restore_and_reject(self) -> None:
        kc = _make_synthetic_kc()
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False))
        self.assertTrue(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True))
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 4), inj.LOW_RESET_MPIDR_16BIT_INSN)
        self.assertFalse(inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=False, allow_already_patched=True))
        self.assertEqual(inj.rd32(kc, inj.LOW_RESET_MPIDR_VA + 4), inj.LOW_RESET_MPIDR_ORIG[1])

        inj.wr32(kc, inj.LOW_RESET_MPIDR_VA, 0xD503201F)
        with self.assertRaises(RuntimeError):
            inj.ensure_low_reset_mpidr_mask(kc, mpidr_16bit=True)

    @unittest.skipUnless(shutil.which(CC) and shutil.which(QEMU), f"needs {CC} and {QEMU}")
    def test_gicv3_ns_real_qemu_cortex_a55_secure_on(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            elf = Path(td) / "gicv3_ns_qemu.elf"
            subprocess.run(
                [
                    CC, *QEMU_CFLAGS, f"-I{XLATE}",
                    str(TESTS / "gicv3_ns_qemu.c"),
                    str(XLATE / "fcma_fp.S"),
                    "-DMALUM_LSE2_TEST", str(XLATE / "lse2_ops.S"),
                    "-o", str(elf),
                ],
                check=True,
            )
            res = subprocess.run(
                [
                    QEMU,
                    "-M", "virt,gic-version=3,secure=on,virtualization=on",
                    "-cpu", "cortex-a55",
                    "-m", "256",
                    "-display", "none",
                    "-serial", "stdio",
                    "-monitor", "none",
                    "-no-reboot",
                    "-semihosting-config", "enable=on,target=native",
                    "-kernel", str(elf),
                ],
                stdin=subprocess.DEVNULL,
                capture_output=True,
                text=True,
                timeout=60,
            )
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertIn("gicv3_ns_qemu: PASS", res.stdout, res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
