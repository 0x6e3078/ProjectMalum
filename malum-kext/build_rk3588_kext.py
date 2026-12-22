#!/usr/bin/env python3
"""Build and inject the freestanding C++20 Radxa ROCK 5B (RK3588) kext into macOS 27.2.1 vma2.

Links into the same verified FairPlayIOKit RO/RX/RW regions as build_malum_kext.py, leaves the
Raspberry Pi 5 builder untouched, and applies apple_usb_patches.py so AppleUSBXHCIPCI drives
RK3588's two host DWC3 USB 3.0 controllers (0xfc400000 / 0xfcd00000).
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import struct
import subprocess
from pathlib import Path

from build_malum_kext import (
    HOOK_BL_VA,
    HOOK_EXPECTED_INSN,
    KEXT_RO_MAX,
    KEXT_RO_VA,
    KEXT_RW_MAX,
    KEXT_RW_VA,
    KEXT_RX_MAX,
    KEXT_RX_VA,
    VIRT_BASE,
    enc_bl,
    generate_linker_script,
    inject_kext_regions,
    validate_region_sizes,
)

SOURCES = (
    ("rk3588_entry.cpp", "-Oz"),
    ("rk3588_apple_usb.cpp", "-O2"),
)

# RK3588's Synopsys DWC3 controllers synthesize MaxIntrs=1 in HCSPARAMS1.
# AppleUSBXHCI::start requires MaxIntrs>=3 by default and routes normal/sparse transfers to
# interrupter 1 and isochronous transfers to interrupter 2, while primaryInterrupt() already
# dispatches Transfer Events (0x20) on interrupter 0 and every _interrupters[] loop skips NULL.
# Allow MaxIntrs>=1 (still rejecting 0) and route all TRB Interrupter Target fields to 0.
SINGLE_INTERRUPTER_PATCHES: tuple[tuple[str, int, int, int, str], ...] = (
    ("__ZN12AppleUSBXHCI5startEP9IOService", 0x2B64, 0x71000A9F, 0x7100029F, "MaxIntrs > 2 -> > 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0xF5C, 0x72A00808, 0xD503201F, "setup TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x14F4, 0x320A0108, 0xD503201F, "normal TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x14FC, 0x52A00809, 0x52800009, "normal tail intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x17C4, 0x52A00808, 0x52800008, "zlp TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x18E0, 0x52A00808, 0x52800008, "status TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest7prepareEv", 0x199C, 0x52A0080A, 0x5280000A, "event-data TRB intr 1 -> 0"),
    ("__ZN19AppleUSBXHCIRequest5addTDEP14AppleUSBXHCITDjjj", 0x84, 0x530A26C8, 0x52800008, "addTD intr -> 0"),
    ("__ZN25AppleUSBXHCISparseRequest7prepareEv", 0x204, 0x52A0080B, 0x5280000B, "sparse TRB intr 1 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x1208, 0x52A0100B, 0x5280000B, "isoch1 TRB intr 2 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x16B4, 0x32090129, 0xD503201F, "isoch2 TRB intr 2 -> 0"),
    ("__ZN30AppleUSBXHCIIsochronousRequest7prepareEv", 0x2408, 0x52A01009, 0x52800009, "isoch3 TRB intr 2 -> 0"),
)


def apply_single_interrupter_patches(kc: bytearray, syms: dict[str, int], virt_base: int = VIRT_BASE) -> list[str]:
    """Validate and apply RK3588 single-interrupter patches atomically (all-or-nothing)."""
    resolved: list[tuple[int, int, int, str]] = []
    for sym, rel_off, expected, replacement, desc in SINGLE_INTERRUPTER_PATCHES:
        if sym not in syms:
            raise RuntimeError(f"missing symbol for single-interrupter patch: {sym}")
        va = syms[sym] + rel_off
        file_off = va - virt_base
        if file_off < 0 or file_off + 4 > len(kc):
            raise RuntimeError(f"{sym}+{rel_off:#x} ({va:#x}) outside kernelcache bounds")
        cur = struct.unpack_from("<I", kc, file_off)[0]
        if cur not in (expected, replacement):
            raise RuntimeError(
                f"unexpected insn at {sym}+{rel_off:#x} ({va:#x}): got {cur:#010x}, "
                f"expected {expected:#010x} or {replacement:#010x}"
            )
        resolved.append((va, file_off, replacement, desc))

    log: list[str] = []
    for va, file_off, replacement, desc in resolved:
        struct.pack_into("<I", kc, file_off, replacement)
        log.append(f"1-intr {va:#x} ({desc})")
    return log


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument(
        "--kc-ref",
        type=Path,
        default=Path(os.environ.get("MALUM_KC_REF", "build/work/vma2_arm64.img")),
        help="Reference vma2 kernelcache used for KPI symbol extraction",
    )
    ap.add_argument(
        "--kc-in",
        type=Path,
        default=Path("build/work/vma2_arm64_e_rk3588.img"),
        help="Input translated/shimmed RK3588 kernelcache",
    )
    ap.add_argument(
        "--kc-out",
        type=Path,
        default=Path("build/work/vma2_arm64_e_rk3588_usb.img"),
        help="Output kernelcache with RK3588 kext and AppleUSBXHCIPCI patches",
    )
    ap.add_argument(
        "--build-dir",
        type=Path,
        default=Path("build/rk3588-kext"),
        help="Intermediate build directory (also receives rk3588_apple_usb.json)",
    )
    ap.add_argument("--compile-only", action="store_true", help="Compile and link ELF without patching kernelcache")
    ap.add_argument(
        "--synthetic-kpi",
        action="store_true",
        help="Use synthetic KPI stubs for CI/host -Werror compile checks (requires --compile-only)",
    )
    return ap


def main(argv: list[str] | None = None) -> None:
    here = Path(__file__).resolve().parent
    args = build_parser().parse_args(argv)

    if args.synthetic_kpi and not args.compile_only:
        raise SystemExit("ERROR: --synthetic-kpi requires --compile-only")

    missing = [t for t in ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm") if shutil.which(t) is None]
    if missing:
        raise SystemExit(f"ERROR: missing required toolchain binaries in PATH: {', '.join(missing)}")

    build = args.build_dir
    build.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)

    kpi_cmd = ["python3", str(here / "gen_vma2_kpi.py"), "--out-dir", str(build)]
    kpi_cmd += ["--synthetic"] if args.synthetic_kpi else ["--kc", str(args.kc_ref)]
    subprocess.run(kpi_cmd, env=env, check=True)

    cflags = [
        "clang++",
        "--target=aarch64-none-elf",
        "-std=c++20",
        "-ffreestanding",
        "-nostdinc++",
        "-ffixed-x18",
        "-fno-unroll-loops",
        "-nostdlib",
        "-ffunction-sections",
        "-fdata-sections",
        "-mcpu=cortex-a76",
        "-mgeneral-regs-only",
        "-fno-omit-frame-pointer",
        "-mstrict-align",
        "-fno-pic",
        "-fno-pie",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-stack-protector",
        "-fno-threadsafe-statics",
        "-fno-use-cxa-atexit",
        "-fno-builtin",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{here}",
        f"-I{build}",
    ]

    objs: list[Path] = []
    for src_name, opt in SOURCES:
        obj = build / (Path(src_name).stem + ".o")
        subprocess.run([*cflags, opt, "-c", str(here / src_name), "-o", str(obj)], env=env, check=True)
        objs.append(obj)

    ld_path = build / "rk3588_kext.ld"
    ld_text = generate_linker_script(build / "vma2_kpi_addrs.ld", brk_test_ro=False).replace(
        "ENTRY(ravyn_pi5_before_find_bsd_root)", "ENTRY(ravyn_rk3588_before_find_bsd_root)"
    )
    ld_path.write_text(ld_text)

    elf_name = "rk3588_kext_SYNTHETIC.elf" if args.synthetic_kpi else "rk3588_kext.elf"
    elf_path = build / elf_name
    subprocess.run(
        [
            "ld.lld",
            "-T",
            str(ld_path),
            "--gc-sections",
            "-z",
            "max-page-size=16384",
            "-u",
            "ravyn_rk3588_before_find_bsd_root",
            "-u",
            "ravyn_trap_census_abi",
            "-u",
            "ravyn_apple_usb_msi_frame",
            *[str(o) for o in objs],
            "-o",
            str(elf_path),
        ],
        env=env,
        check=True,
    )

    ro_bin = build / "rk3588_kext_ro.bin"
    rx_bin = build / "rk3588_kext_rx.bin"
    rw_bin = build / "rk3588_kext_rw.bin"
    subprocess.run(["llvm-objcopy", "-O", "binary", "-j", ".rodata", str(elf_path), str(ro_bin)], env=env, check=True)
    subprocess.run(["llvm-objcopy", "-O", "binary", "-j", ".text", str(elf_path), str(rx_bin)], env=env, check=True)
    subprocess.run(["llvm-objcopy", "-O", "binary", "-j", ".data", str(elf_path), str(rw_bin)], env=env, check=True)

    nm_out = subprocess.check_output(["llvm-nm", str(elf_path)], env=env, text=True)
    syms: dict[str, int] = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            try:
                syms[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass

    ro_bytes = ro_bin.read_bytes()
    rx_bytes = rx_bin.read_bytes()
    rw_bytes = rw_bin.read_bytes()
    if args.synthetic_kpi:
        ro_bin.unlink(missing_ok=True)
        rx_bin.unlink(missing_ok=True)
        rw_bin.unlink(missing_ok=True)

    ro_span = syms["_ro_end"] - KEXT_RO_VA
    rx_span = syms["_rx_end"] - KEXT_RX_VA
    rw_span = syms["_rw_end"] - KEXT_RW_VA
    entry_va = syms["ravyn_rk3588_before_find_bsd_root"]
    if syms["ravyn_trap_census_abi"] != KEXT_RW_VA:
        raise SystemExit(
            f"ERROR: ravyn_trap_census_abi at {syms['ravyn_trap_census_abi']:#x}, expected {KEXT_RW_VA:#x}"
        )
    validate_region_sizes(len(ro_bytes), ro_span, len(rx_bytes), rx_span, rw_span)
    print(
        f"[RK3588-KEXT] Built C++20 kext: RX={rx_span}B/{KEXT_RX_MAX}B | "
        f"RO={ro_span}B/{KEXT_RO_MAX}B | RW={rw_span}B/{KEXT_RW_MAX}B | entry={entry_va:#x}"
    )
    if args.compile_only:
        return

    kc = bytearray(args.kc_in.read_bytes())
    inject_kext_regions(kc, ro_bytes, rx_bytes, rw_bytes, rw_span, brk_test_ro=False)

    hook_off = HOOK_BL_VA - VIRT_BASE
    cur_insn = struct.unpack_from("<I", kc, hook_off)[0]
    new_insn = enc_bl(HOOK_BL_VA, entry_va)
    cur_is_kext_bl = False
    if (cur_insn & 0xFC000000) == 0x94000000:
        imm26 = cur_insn & 0x3FFFFFF
        if imm26 & (1 << 25):
            imm26 -= 1 << 26
        cur_target = HOOK_BL_VA + (imm26 << 2)
        cur_is_kext_bl = KEXT_RX_VA <= cur_target < KEXT_RX_VA + KEXT_RX_MAX
    if cur_insn not in (HOOK_EXPECTED_INSN, new_insn) and not cur_is_kext_bl:
        raise RuntimeError(f"Unexpected instruction at {HOOK_BL_VA:#x}: {cur_insn:#010x}")
    struct.pack_into("<I", kc, hook_off, new_insn)

    import apple_usb_patches
    import gen_vma2_kpi

    ref = args.kc_ref.read_bytes()
    kc_syms, _ = gen_vma2_kpi.load_symbols(args.kc_ref)
    set_spec = gen_vma2_kpi.find_iodmacommand_set_specification(ref, kc_syms)
    for line in apple_usb_patches.apply(kc, ref, kc_syms, set_spec, syms, KEXT_RX_VA, KEXT_RX_VA + KEXT_RX_MAX):
        print(f"[RK3588-KEXT] apple-usb {line}")
    for line in apply_single_interrupter_patches(kc, kc_syms):
        print(f"[RK3588-KEXT] apple-usb {line}")

    layout = {"msi_frame_va": hex(syms["ravyn_apple_usb_msi_frame"])}
    layout_path = build / "rk3588_apple_usb.json"
    layout_path.write_text(json.dumps(layout, indent=2) + "\n")

    args.kc_out.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = args.kc_out.with_name(args.kc_out.name + ".tmp")
    tmp_out.write_bytes(kc)
    os.replace(tmp_out, args.kc_out)
    print(f"[RK3588-KEXT] Injected -> {args.kc_out} | MSI frame {layout['msi_frame_va']} -> {layout_path}")


if __name__ == "__main__":
    main()
