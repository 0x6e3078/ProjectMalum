#!/usr/bin/env python3
"""Build a signed universal RK3588 Metal plug-in (RavynRk3588Metal.bundle) backed by Mali-G610 MP4.

Compiles MalumV3DMetal.m with -DMALUM_RK3588_MALI_METAL=1 and links malum-metal/mali/mfws_mali.c
(Mesa 26.3.2 Valhall Gen 10 compositor shaders over MALUM_MALI_* CSF submission) so macOS 27.2.1
WindowServer runs 1080p compositing & scanout presentation natively on RK3588 Mali-G610 MP4.
Leaves Raspberry Pi 5's build_malum_metal.py and RavynV3DMetal.bundle untouched.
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
PRINCIPAL = "RavynV3DMTLDevice"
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
    mali_gen = base.PROJECT / "build/graphics/out-mali/generated"
    if not (mali_gen / "malum_mali_programs.h").is_file():
        raise SystemExit(
            f"Missing {mali_gen / 'malum_mali_programs.h'} "
            "(run malum-metal/mali/build_mesa_panfrost.sh and compile-mali-shaders first)."
        )

    obj = WORK / "device.arm64.o"
    mfws_mali_obj = WORK / "mfws_mali.arm64.o"
    arm64_bin = WORK / "device.arm64"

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
            str(base.GRAPHICS / "mali" / "mfws_mali.c"),
            "-o",
            str(mfws_mali_obj),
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
    mfcs_libs = [str(base.MFCS_LIB), str(base.MFCS_ZSTD), "-L" + llvm_libdir] + base.MFCS_LLVM_LIST.read_text().split()
    link_libs = (
        [str(mfws_mali_obj)]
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
