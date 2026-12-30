#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Minimal mesa_clc replacement for native macOS builds using Homebrew LLVM's SPIR-V backend.

Compiles Mesa's internal OpenCL-C precomp helper shaders (src/panfrost/libpan/*.cl) into a
linked SPIR-V binary consumable by Mesa's vtn_bindgen2 and panfrost_compile, without requiring
libLLVMSPIRVLib, SPIRV-Tools, or libclc on macOS. The compiler options and the list of OpenCL extensions are
those of Mesa 26.3.2 src/compiler/clc/clc_helpers.cpp (MIT, THIRD_PARTY_NOTICES.md).
"""
from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def find_llvm_tool(name: str) -> str:
    env_bin = os.environ.get("MALUM_LLVM_BIN")
    candidates = []
    if env_bin:
        candidates.append(Path(env_bin) / name)
    found = shutil.which(name)
    if found:
        candidates.append(Path(found))
    for p in candidates:
        if p.is_file():
            return str(p)
    raise SystemExit(f"mesa_clc_llvm.py: missing required LLVM tool '{name}'")


def parse_args(argv: list[str]) -> tuple[str, str | None, int, list[str], list[str]]:
    out_file = ""
    depfile: str | None = None
    address_bits = 64
    inputs: list[str] = []
    clang_args: list[str] = []

    after_dash = False
    i = 0
    while i < len(argv):
        arg = argv[i]
        if after_dash:
            clang_args.append(arg)
            i += 1
            continue
        if arg == "--":
            after_dash = True
            i += 1
            continue
        if arg in ("-o", "--out"):
            i += 1
            out_file = argv[i]
        elif arg.startswith("--out="):
            out_file = arg.split("=", 1)[1]
        elif arg in ("-d", "--depfile"):
            i += 1
            depfile = argv[i]
        elif arg.startswith("--depfile="):
            depfile = arg.split("=", 1)[1]
        elif arg == "--32bit":
            address_bits = 32
        elif arg in ("-v", "--verbose"):
            pass
        elif arg.startswith("-"):
            clang_args.append(arg)
        else:
            inputs.append(arg)
        i += 1

    if not out_file or not inputs:
        raise SystemExit("usage: mesa_clc_llvm.py -o <out.spv> [--depfile <d>] <in.cl...> -- <clang-args...>")
    return out_file, depfile, address_bits, inputs, clang_args


def main() -> None:
    out_file, depfile, address_bits, inputs, clang_args = parse_args(sys.argv[1:])
    clang = find_llvm_tool("clang")
    llvm_link = find_llvm_tool("llvm-link")
    llc = find_llvm_tool("llc")

    triple = "spirv32-unknown-unknown" if address_bits == 32 else "spirv64-unknown-unknown"
    cl_exts = ",".join([
        "-all",
        "+cl_khr_byte_addressable_store",
        "+cl_khr_global_int32_base_atomics",
        "+cl_khr_global_int32_extended_atomics",
        "+cl_khr_local_int32_base_atomics",
        "+cl_khr_local_int32_extended_atomics",
        "+__cl_clang_bitfields",
        "+__opencl_c_atomic_order_seq_cst",
        "+__opencl_c_atomic_scope_device",
        "+cl_khr_fp16",
        "+cl_khr_fp64",
        "+__opencl_c_fp64",
        "+__opencl_c_generic_address_space",
        "+cles_khr_int64",
        "+__opencl_c_int64",
        "+__opencl_c_images",
        "+__opencl_c_read_write_images",
        "+cl_khr_3d_image_writes",
        "+__opencl_c_3d_image_writes",
        "+cl_khr_depth_images",
        "+cl_khr_mipmap_image",
        "+cl_khr_mipmap_image_writes",
        "+cl_khr_gl_msaa_sharing",
        "+cl_khr_subgroups",
        "+__opencl_c_subgroups",
        "+cl_khr_subgroup_ballot",
        "+cl_khr_subgroup_shuffle",
        "+cl_khr_subgroup_shuffle_relative",
        "+cl_khr_subgroup_extended_types",
        "+cl_khr_subgroup_non_uniform_vote",
        "+cl_khr_subgroup_non_uniform_arithmetic",
        "+cl_khr_int64_base_atomics",
        "+cl_khr_int64_extended_atomics",
    ])

    all_deps: set[str] = set()
    with tempfile.TemporaryDirectory(prefix="mesa_clc_llvm_") as tmpdir:
        tmp = Path(tmpdir)
        bc_files: list[str] = []
        for idx, src in enumerate(inputs):
            bc = str(tmp / f"tu_{idx}.bc")
            df = tmp / f"tu_{idx}.d"
            cmd = [
                clang,
                "-x", "cl",
                f"--target={triple}",
                "-cl-std=cl2.0",
                "-Xclang", "-fdeclare-opencl-builtins",
                "-Xclang", "-finclude-default-header",
                "-Xclang", f"-cl-ext={cl_exts}",
                "-fgnu89-inline",
                "-fno-builtin-memset",
                "-fno-discard-value-names",
                "-O0",
                "-U__SPIR__",
                "-U__SPIRV__",
                "-Dcl_khr_expect_assume=1",
                "-Dcl_khr_extended_bit_ops=1",
                "-Dcl_khr_gl_depth_images=1",
                "-Dcl_ext_float_atomics=1",
                "-D__opencl_c_ext_fp32_global_atomic_add=1",
                "-D__opencl_c_ext_fp32_local_atomic_add=1",
                "-D__opencl_c_ext_fp32_global_atomic_min_max=1",
                "-D__opencl_c_ext_fp32_local_atomic_min_max=1",
                *clang_args,
                "-MD", "-MF", str(df),
                "-emit-llvm", "-c", src, "-o", bc,
            ]
            subprocess.run(cmd, check=True)
            bc_files.append(bc)
            if df.is_file():
                text = df.read_text().replace("\\\n", " ")
                if ":" in text:
                    for tok in text.split(":", 1)[1].split():
                        all_deps.add(tok)

        linked_bc = bc_files[0]
        if len(bc_files) > 1:
            linked_bc = str(tmp / "linked.bc")
            subprocess.run([llvm_link, *bc_files, "-o", linked_bc], check=True)

        # Lower LLVM bitcode to a SPIR-V binary using LLVM's native SPIR-V target.
        # Avoid --spirv-ext=all because LLVM 23 emits newer KHR capabilities (e.g.
        # SpvCapabilityPoisonFreezeKHR) that Mesa 26.3.2's spirv_to_nir does not accept.
        subprocess.run(
            [
                llc,
                f"-mtriple={triple}",
                "--spirv-ext=+SPV_KHR_expect_assume,+SPV_KHR_bit_instructions,+SPV_KHR_float_controls,+SPV_KHR_non_semantic_info",
                "-filetype=obj",
                linked_bc,
                "-o", out_file,
            ],
            check=True,
        )

    if depfile:
        deps_str = " ".join(sorted(all_deps))
        Path(depfile).write_text(f"{out_file}: {deps_str}\n")


if __name__ == "__main__":
    main()
