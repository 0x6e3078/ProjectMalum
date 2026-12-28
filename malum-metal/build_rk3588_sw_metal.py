#!/usr/bin/env python3
"""Build a signed universal RK3588 Metal plug-in (RavynRk3588Metal.bundle) backed by Mali-G610 MP4.

Compiles MalumV3DMetal.m with -DMALUM_RK3588_MALI_METAL=1 and links malum-metal/mali/mfws_mali.c
(Mesa 26.3.2 Valhall Gen 10 compositor shaders over MALUM_MALI_* CSF submission) so macOS 27.2.1
WindowServer runs 1080p compositing & scanout presentation natively on RK3588 Mali-G610 MP4.
Leaves Raspberry Pi 5's build_malum_metal.py and MalumV3DMetal.bundle untouched.
"""
from __future__ import annotations

import hashlib
import os
import platform
import subprocess
import sys
from pathlib import Path

import build_malum_metal as base
from notices import RESOURCE, runtime_notices

NAME = "RavynRk3588Metal"
PRINCIPAL = "MalumV3DMTLDevice"
IDENTIFIER = "com.ravynos.RavynRk3588Metal"
SCRATCH = Path(os.environ.get("MALUM_RK3588_METAL_OUT", base.PROJECT / "build/malum-metal-rk3588")).resolve()
WORK = base.PROJECT / "build/graphics" / NAME
BUNDLE = SCRATCH / f"{NAME}.bundle"

INFO_PLIST = f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleExecutable</key>
    <string>{NAME}</string>
    <key>CFBundleIdentifier</key>
    <string>{IDENTIFIER}</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>{NAME}</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>2.0</string>
    <key>CFBundleVersion</key>
    <string>27</string>
    <key>NSPrincipalClass</key>
    <string>{PRINCIPAL}</string>
</dict>
</plist>
"""


def bundle_cdhash(bundle: Path, arch: str) -> str:
    report = subprocess.run(
        ["/usr/bin/codesign", "-d", "--arch", arch, "-vvv", str(bundle)],
        stderr=subprocess.PIPE,
        text=True,
        check=True,
    ).stderr
    hashes = [line[7:] for line in report.splitlines() if line.startswith("CDHash=")]
    if len(hashes) != 1 or len(hashes[0]) != 40 or len(bytes.fromhex(hashes[0])) != 20:
        raise ValueError(f"Invalid final {arch} CDHash")
    return hashes[0]


def main() -> None:
    if (sys.platform, platform.machine()) != ("darwin", "arm64"):
        raise SystemExit("RavynRk3588Metal requires an Apple silicon Mac with Xcode.")
    if any(c.isspace() for c in str(base.PROJECT)):
        raise SystemExit("Repository path must not contain whitespace.")

    # Reuse existing build/graphics/out libs when already built; otherwise build them once.
    needed = [base.MFCS_LIB, base.MFCS_ZSTD, base.MFCS_LLVM_LIST, *base.MFWS_LIBS]
    if not all(p.is_file() for p in needed):
        inputs = Path(os.environ.get("MALUM_GRAPHICS_INPUTS", base.PROJECT / "build/downloads")).resolve()
        if not (inputs / "mesa-26.3.2.tar.xz").is_file():
            raise SystemExit(f"Missing {inputs}/mesa-26.3.2.tar.xz.")
        env = dict(os.environ, MALUM_GRAPHICS_INPUTS=str(inputs))
        for script in ("mesa/build.sh", "build_graphics.sh"):
            subprocess.run(["bash", base.GRAPHICS / script], cwd=base.PROJECT, env=env, check=True)

    inc = WORK / "inc"
    tbd = WORK / "tbd"
    SCRATCH.mkdir(parents=True, exist_ok=True)
    inc.mkdir(parents=True, exist_ok=True)
    tbd.mkdir(parents=True, exist_ok=True)

    (inc / "math.h").write_text(base.MATH_H)
    (inc / "string.h").write_text(
        "#pragma once\n#include <stddef.h>\n"
        "void *memcpy(void *dst, const void *src, size_t n);\n"
        "void *memset(void *dst, int c, size_t n);\n"
        "int strcmp(const char *a, const char *b);\n"
        "size_t strlen(const char *s);\n"
    )
    (inc / "stdio.h").write_text("#pragma once\n")
    for name, body in base.TBDS.items():
        (tbd / name).write_text(body)

    res_dir = subprocess.check_output([base.CLANG, "-print-resource-dir"], text=True).strip()
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    mali_out = base.PROJECT / "build/graphics/out-mali"
    mali_gen = mali_out / "generated"
    pan_only_lib = mali_out / "lib/libpanfrost_only.a"
    if not (mali_gen / "malum_mali_programs.h").is_file() or not pan_only_lib.is_file():
        raise SystemExit(
            f"Missing {mali_gen / 'malum_mali_programs.h'} or {pan_only_lib} "
            "(run malum-metal/mali/build_mesa_panfrost.sh and compile-mali-shaders first)."
        )

    pan_sys_flags: list[str] = []
    for tok in (mali_out / "panfrost.flags").read_text().split():
        if tok.startswith("-I"):
            pan_sys_flags.extend(["-isystem", tok[2:]])
        else:
            pan_sys_flags.append(tok)
    mesa_flags = (base.OUT / "mesa.flags").read_text().split()
    mesa_common_defs = [
        "-D__STDC_CONSTANT_MACROS",
        "-D__STDC_FORMAT_MACROS",
        "-D__STDC_LIMIT_MACROS",
        "-DMESA_DEBUG=0",
        "-DNDEBUG",
        "-DHAVE_GFX_COMPUTE",
        "-DHAVE___BUILTIN_BSWAP32",
        "-DHAVE___BUILTIN_BSWAP64",
        "-DHAVE___BUILTIN_CLZ",
        "-DHAVE___BUILTIN_CLZLL",
        "-DHAVE___BUILTIN_CTZ",
        "-DHAVE___BUILTIN_EXPECT",
        "-DHAVE___BUILTIN_FFS",
        "-DHAVE___BUILTIN_FFSLL",
        "-DHAVE___BUILTIN_POPCOUNT",
        "-DHAVE___BUILTIN_POPCOUNTLL",
        "-DHAVE___BUILTIN_UNREACHABLE",
        "-DHAVE___BUILTIN_TYPES_COMPATIBLE_P",
        "-DHAVE_FUNC_ATTRIBUTE_CONST",
        "-DHAVE_FUNC_ATTRIBUTE_PURE",
        "-DHAVE_FUNC_ATTRIBUTE_UNUSED",
        "-DHAVE_FUNC_ATTRIBUTE_WARN_UNUSED_RESULT",
        "-DHAVE_FUNC_ATTRIBUTE_FORMAT",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED",
        "-DHAVE_FUNC_ATTRIBUTE_RETURNS_NONNULL",
        "-DHAVE_FUNC_ATTRIBUTE_NORETURN",
        "-DHAVE_UINT128",
        "-DUSE_GCC_ATOMIC_BUILTINS",
        "-DHAVE_STRUCT_TIMESPEC",
        "-DHAVE_TIMESPEC_GET",
        "-DHAVE_POSIX_MEMALIGN",
        "-DHAVE_PTHREAD",
    ]

    obj = WORK / "device.arm64.o"
    mfws_mali_obj = WORK / "mfws_mali.arm64.o"
    mfws_mali_fx_obj = WORK / "mfws_mali_effects.arm64.o"
    mfcs_mali_obj = WORK / "mfcs_mali.arm64.o"
    mfcs_rt_obj = WORK / "mfcs_mali_rt.arm64.o"
    arm64_bin = WORK / "device.arm64"

    for c_src, c_obj in (
        (base.GRAPHICS / "mali" / "mfws_mali.c", mfws_mali_obj),
        (base.GRAPHICS / "mali" / "mfws_mali_effects.c", mfws_mali_fx_obj),
    ):
        subprocess.run(
            [
                base.CLANG,
                "-arch",
                "arm64",
                "-mmacosx-version-min=15.0",
                "-mcpu=cortex-a76",
                "-isysroot",
                sdk,
                "-O2",
                "-std=c11",
                "-fno-stack-protector",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(base.GRAPHICS / "compositor"),
                "-I",
                str(base.GRAPHICS / "mali"),
                "-I",
                str(mali_gen),
                "-c",
                str(c_src),
                "-o",
                str(c_obj),
            ],
            check=True,
        )

    cxx = subprocess.check_output(["xcrun", "-f", "clang++"], text=True).strip()
    mfrp_fmt_obj = WORK / "mfrp_mali_formats.arm64.o"
    mfrp_compile_obj = WORK / "mfrp_mali_compile.arm64.o"
    mfrp_rt_obj = WORK / "mfrp_mali.arm64.o"
    for cpp_src, cpp_obj in [
        (base.GRAPHICS / "mali" / "mfcs_mali.cpp", mfcs_mali_obj),
        (base.GRAPHICS / "mali" / "mfrp_mali_formats.cpp", mfrp_fmt_obj),
        (base.GRAPHICS / "mali" / "mfrp_mali_compile.cpp", mfrp_compile_obj),
        (base.GRAPHICS / "mali" / "mfrp_mali.cpp", mfrp_rt_obj),
    ]:
        subprocess.run(
            [
                cxx,
                "-arch",
                "arm64",
                "-mmacosx-version-min=15.0",
                "-mcpu=cortex-a76",
                "-isysroot",
                sdk,
                "-O2",
                "-std=c++20",
                "-fno-stack-protector",
                "-fno-rtti",
                "-fno-exceptions",
                "-Wall",
                "-Wextra",
                "-Wno-c99-designator",
                "-Wno-missing-field-initializers",
                "-Wno-missing-designated-field-initializers",
                "-Wno-unused-parameter",
                "-D_GNU_SOURCE",
                *mesa_common_defs,
                "-I",
                str(base.GRAPHICS / "mali"),
                "-I",
                str(base.GRAPHICS / "v3d"),
                "-I",
                str(base.PROJECT / "malum-air2v3d/runtime"),
                *pan_sys_flags,
                "-c",
                str(cpp_src),
                "-o",
                str(cpp_obj),
            ],
            check=True,
        )

    subprocess.run(
        [
            base.CLANG,
            "-arch",
            "arm64",
            "-mmacosx-version-min=15.0",
            "-mcpu=cortex-a76",
            "-isysroot",
            sdk,
            "-O2",
            "-std=c11",
            "-fno-stack-protector",
            "-fno-math-errno",
            "-fno-trapping-math",
            "-fno-common",
            "-D_DARWIN_C_SOURCE",
            "-DV3D_VERSION=71",
            "-DMALUM_GRAPHICS_DIAGNOSTICS=0",
            "-DMALUM_MALI_COMPUTE=1",
            "-Wall",
            "-Wno-unused-function",
            "-Wno-missing-field-initializers",
            "-Wno-gnu-variable-sized-type-not-at-end",
            *mesa_common_defs,
            "-I",
            str(base.PROJECT / "malum-air2v3d/runtime"),
            "-I",
            str(base.GRAPHICS / "v3d"),
            "-I",
            str(base.GRAPHICS / "compositor"),
            "-I",
            str(base.GRAPHICS / "mali"),
            *mesa_flags,
            "-c",
            str(base.PROJECT / "malum-air2v3d/runtime/mfcs.c"),
            "-o",
            str(mfcs_rt_obj),
        ],
        check=True,
    )

    subprocess.run(
        [
            base.CLANG,
            "-target",
            "arm64-apple-macos15.0",
            "-mcpu=cortex-a76",
            "-x",
            "objective-c",
            "-nostdinc",
            "-I",
            str(inc),
            "-I",
            str(base.SRC_M.parent),
            "-isystem",
            f"{res_dir}/include",
            "-I",
            str(base.SRC_M.parent / "freestanding"),
            "-I",
            str(base.OUT / "generated"),
            "-I",
            str(base.OUT / "mesa-build/src/broadcom/cle"),
            "-I",
            str(base.OUT.parent / "mesa/src"),
            "-O2",
            "-fno-stack-protector",
            "-fno-builtin",
            "-DMALUM_GRAPHICS_DIAGNOSTICS=0",
            "-DMALUM_RK3588_MALI_METAL=1",
            "-fobjc-runtime=macosx-15.0",
            "-fno-objc-arc",
            "-fobjc-weak",
            "-fno-objc-msgsend-selector-stubs",
            "-fno-objc-msgsend-class-selector-stubs",
            "-I",
            str(base.GRAPHICS / "compositor"),
            "-I",
            str(base.GRAPHICS / "mali"),
            "-I",
            str(base.PROJECT / "malum-air2v3d/runtime"),
            "-c",
            str(base.SRC_M),
            "-o",
            str(obj),
        ],
        check=True,
    )

    rt = Path(subprocess.check_output(["xcrun", "clang", "-print-resource-dir"], text=True).strip())
    llvm_libdir = subprocess.check_output([base.LLVM_CONFIG, "--libdir"], text=True).strip()
    air_objs = [
        str(base.OUT / "obj/air2nir.o"),
        str(base.OUT / "obj/air2nir_passes.o"),
        str(base.OUT / "obj/air_stitch.o"),
        str(base.OUT / "obj/air_reflect.o"),
        str(base.MFCS_ZSTD),
    ]
    mfcs_libs = air_objs + ["-L" + llvm_libdir] + base.MFCS_LLVM_LIST.read_text().split()
    link_libs = (
        [
            str(mfws_mali_obj),
            str(mfws_mali_fx_obj),
            str(mfcs_mali_obj),
            str(mfrp_fmt_obj),
            str(mfrp_compile_obj),
            str(mfrp_rt_obj),
            str(mfcs_rt_obj),
            str(pan_only_lib),
        ]
        + mfcs_libs
        + [str(p) for p in base.MFWS_LIBS]
        + [str(tbd / name) for name in base.TBDS]
        + [
            "-syslibroot",
            sdk,
            "-framework",
            "IOKit",
            "-lexpat",
            "-lz",
            "-lc++",
            "-lSystem",
            str(rt / "lib" / "darwin" / "libclang_rt.osx.a"),
        ]
    )
    subprocess.run(
        [
            base.LD64_LLD,
            "-arch",
            "arm64",
            "-platform_version",
            "macos",
            "15.0",
            "15.0",
            "-fixup_chains",
            "-bundle",
            "-adhoc_codesign",
            "-S",
            "-exported_symbol",
            "_OBJC_CLASS_$_MalumV3DMTLDevice",
            "-map",
            str(WORK / "link.map"),
            str(obj),
            *link_libs,
            "-framework",
            "CoreFoundation",
            "-o",
            str(arm64_bin),
        ],
        check=True,
    )

    macos_dir = BUNDLE / "Contents" / "MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    (BUNDLE / "Contents" / "Info.plist").write_text(INFO_PLIST)
    notices = BUNDLE / RESOURCE
    notices.parent.mkdir(exist_ok=True)
    notices.write_bytes(runtime_notices())
    exe = macos_dir / NAME
    base.WORK = WORK
    base.build_slices(arm64_bin, exe)
    exe.chmod(0o755)

    subprocess.run(["/usr/bin/codesign", "--force", "--sign", "-", "--timestamp=none", str(BUNDLE)], check=True)
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", "--all-architectures", str(BUNDLE)], check=True)
    cd_arm64 = bundle_cdhash(BUNDLE, "arm64")
    cd_arm64e = bundle_cdhash(BUNDLE, "arm64e")
    raw = exe.read_bytes()
    sha = hashlib.sha256(raw).hexdigest()
    (SCRATCH / "CDHASHES.txt").write_text(f"arm64  {cd_arm64}\narm64e {cd_arm64e}\n")
    print(f"BUNDLE={BUNDLE}")
    print(f"OUT_SIZE={len(raw)}")
    print(f"OUT_SHA256={sha}")
    print(f"CDHASH_ARM64={cd_arm64}")
    print(f"CDHASH_ARM64E={cd_arm64e}")


if __name__ == "__main__":
    main()
