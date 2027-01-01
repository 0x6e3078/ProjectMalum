# SPDX-License-Identifier: MIT
"""Host tests for RK3588 DWC3 USB 3.0 xHCI driver and single-interrupter patcher."""
from __future__ import annotations

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RK3588_DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"
RK3588_BOOT = RK3588_DRIVERS / "boot"
sys.path.insert(0, str(RK3588_BOOT))
sys.path.insert(0, str(ROOT / "core" / "kernel"))

import elflink  # noqa: E402
import rk3588_usb3_patches as usb3_patches  # noqa: E402


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


def _host_cxx() -> str | None:
    if sys.platform == "darwin" and Path("/usr/bin/clang++").is_file():
        return "/usr/bin/clang++"
    return shutil.which("clang++") or shutil.which("c++") or shutil.which("g++")


class Rk3588Usb3Tests(unittest.TestCase):
    def test_usb3_proto_host_cpp_debug_and_release(self) -> None:
        cxx = _host_cxx()
        if cxx is None:
            self.skipTest("host C++ compiler not installed")
        src = ROOT / "tests" / "rk3588_usb3_host_test.cpp"
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"rk3588_usb3_{tag}"
                subprocess.run(
                    [
                        cxx,
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{RK3588_DRIVERS}",
                        str(src),
                        "-o",
                        str(exe),
                    ],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_single_interrupter_patches_atomic_apply_idempotent_and_reject(self) -> None:
        base_va = usb3_patches.VIRT_BASE
        syms = {
            "__ZN12AppleUSBXHCI5startEP9IOService": base_va + 0x1000,
            "__ZN19AppleUSBXHCIRequest7prepareEv": base_va + 0x5000,
            "__ZN19AppleUSBXHCIRequest5addTDEP14AppleUSBXHCITDjjj": base_va + 0x8000,
            "__ZN25AppleUSBXHCISparseRequest7prepareEv": base_va + 0x9000,
            "__ZN30AppleUSBXHCIIsochronousRequest7prepareEv": base_va + 0xA000,
        }
        kc = bytearray(0x10000)
        for sym, rel, exp, _, _ in usb3_patches.SINGLE_INTERRUPTER_PATCHES:
            struct.pack_into("<I", kc, syms[sym] + rel - base_va, exp)

        # Reject malformed site atomically without touching any earlier site.
        bad_kc = bytearray(kc)
        last_sym, last_rel, _, _, _ = usb3_patches.SINGLE_INTERRUPTER_PATCHES[-1]
        struct.pack_into("<I", bad_kc, syms[last_sym] + last_rel - base_va, 0xDEADBEEF)
        with self.assertRaises(RuntimeError):
            usb3_patches.apply_single_interrupter_patches(bad_kc, syms, virt_base=base_va)
        first_sym, first_rel, first_exp, _, _ = usb3_patches.SINGLE_INTERRUPTER_PATCHES[0]
        self.assertEqual(struct.unpack_from("<I", bad_kc, syms[first_sym] + first_rel - base_va)[0], first_exp)

        # Apply succeeds for all 12 sites and is idempotent on re-run.
        applied = usb3_patches.apply_single_interrupter_patches(kc, syms, virt_base=base_va)
        self.assertEqual(len(applied), len(usb3_patches.SINGLE_INTERRUPTER_PATCHES))
        for sym, rel, _, repl, _ in usb3_patches.SINGLE_INTERRUPTER_PATCHES:
            self.assertEqual(struct.unpack_from("<I", kc, syms[sym] + rel - base_va)[0], repl)
        self.assertEqual(
            len(usb3_patches.apply_single_interrupter_patches(kc, syms, virt_base=base_va)),
            len(usb3_patches.SINGLE_INTERRUPTER_PATCHES),
        )

    def test_rock5b_kext_builds_with_usb3_hooks_and_all_patch_symbols_survive_gc(self) -> None:
        for tool in ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm"):
            if shutil.which(tool) is None:
                self.skipTest(f"{tool} not installed")
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "rock5b-usb3-kext"
            res = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "core" / "kext" / "build_malum_kext.py"),
                    "--board",
                    "rock-5b",
                    "--experimental",
                    "--compile-only",
                    "--synthetic-kpi",
                    "--build-dir",
                    str(out_dir),
                ],
                env=_clean_env(),
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("Built clean C++20 suite", res.stdout)
            self.assertTrue((out_dir / "rk3588_apple_usb.o").is_file())
            self.assertTrue((out_dir / "rk3588_apple_usb_dma.o").is_file())

            # Verify every malum_apple_usb_* symbol required by core/kext/apple_usb_patches.py
            # plus the 4 KiB-aligned malum_apple_usb_msi_frame survive elflink GC.
            patches_src = (ROOT / "core" / "kext" / "apple_usb_patches.py").read_text()
            needed = sorted(set(re.findall(r"malum_apple_usb_[a-z0-9_]+", patches_src)))
            needed.append("malum_apple_usb_msi_frame")
            objs = [(str(o), o.read_bytes()) for o in sorted(out_dir.glob("*.o"))]
            ld = (out_dir / "pi5_kext.ld").read_text()
            linked = elflink.link(
                objs, ld, keep=("malum_hv_vmm_present_hook", "malum_halt_hook"), gc=True
            )
            missing = [s for s in needed if s not in linked.symbols]
            self.assertEqual(missing, [])
            self.assertEqual(linked.symbols["malum_apple_usb_msi_frame"] % 4096, 0)


if __name__ == "__main__":
    unittest.main()
