#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Link the experimental Mali-G610 bundle from the shared Metal plug-in."""
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[3]
GRAPHICS = PROJECT / "build/graphics"
OUT = GRAPHICS / "out-mali"
METAL = PROJECT / "drivers/v3d71/metal"
NAME = "MalumMaliMetal"
PRINCIPAL = "MalumMaliMTLDevice"
IDENTIFIER = "com.malum.MalumMaliMetal"
SECTIONS = (
    ("pectin", "licenses/pectin.txt"),
    ("Project Malum", "LICENSE"),
    ("LLVM and compiler-rt", "licenses/llvm.txt"),
    ("Mesa", "licenses/mesa.txt"),
    ("Mesa build dependencies", "licenses/mesa-runtime.txt"),
    ("Mesa Panfrost", "licenses/experimental/mesa-panfrost.txt"),
    ("libdrm", "drivers/experimental/mali-g610/metal/drm/bsd-2-clause-patent.txt"),
)

sys.path.insert(0, str(METAL))
import build_malum_metal as bundle
from notices import runtime_notices


def llvm(*args):
    return subprocess.check_output([bundle.LLVM_CONFIG, *args], text=True).strip()


def backend(work):
    runtime = Path("drivers/v3d71/air2v3d/runtime")
    copy = work / runtime
    shutil.copytree(PROJECT / runtime, copy)
    subprocess.run(["git", "apply", "--directory", work.relative_to(PROJECT), HERE / "air.patch"],
                   cwd=PROJECT, check=True)
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    common = ["-arch", "arm64", "-mcpu=cortex-a76", "-isysroot", sdk, "-mmacosx-version-min=15.0",
              "-O2", "-DNDEBUG"]
    flags = ["-D_GNU_SOURCE", *(OUT / "panfrost.defs").read_text().split(), f"-I{HERE}",
             f"-I{HERE / 'drm/include'}", f"-I{HERE.parent}", f"-I{copy}", f"-I{METAL / 'compositor'}",
             f"-I{METAL / 'v3d'}", "-isystem", OUT / "mesa-src/src/panfrost/shared"]
    # panfrost.flags contains absolute paths. Resolve a relocated Mesa build against this checkout.
    for flag in (OUT / "panfrost.flags").read_text().split():
        path = Path(flag.removeprefix("-I"))
        if "out-mali" in path.parts:
            flags.extend(["-isystem", OUT.joinpath(*path.parts[path.parts.index("out-mali") + 1:])])

    inc = "-I" + llvm("--includedir")
    objects = []
    sources = [copy / name for name in ("air2nir.c", "air_stitch.c", "air_reflect.c", "mfcs_zstd_stubs.c")]
    for source in [*sources, HERE / "mali_show.m", *sorted(HERE.glob("mali_*.c")), *sorted((HERE / "drm").glob("*.c"))]:
        obj = work / (source.stem + ".o")
        extra = [inc] if source in sources else ["-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter"]
        if source.suffix == ".m":
            extra.append("-fno-objc-arc")
        subprocess.run(["xcrun", "clang", *common, "-std=c11", *extra, *flags, "-c", source, "-o", obj],
                       check=True)
        objects.append(obj)
    passes = work / "air2nir_passes.o"
    subprocess.run(["xcrun", "clang++", *common, "-std=c++17", "-fno-rtti", "-fno-exceptions", inc,
                    "-c", copy / "air2nir_passes.cpp", "-o", passes], check=True)
    libs = llvm("--link-static", "--libs", "core", "bitreader", "ipo", "instcombine", "scalaropts",
                "transformutils", "analysis", "target").split()
    return [*objects, passes, OUT / "lib/libmalum_panfrost.a", "-L" + llvm("--libdir"), *libs]


def main():
    if (sys.platform, platform.machine()) != ("darwin", "arm64"):
        raise SystemExit("Requires an Apple silicon Mac with Xcode")
    if os.environ.get("MALUM_GRAPHICS_DIAGNOSTICS", "0") not in {"0", "1"}:
        raise SystemExit("MALUM_GRAPHICS_DIAGNOSTICS must be 0 or 1")
    if not (OUT / "lib/libmalum_panfrost.a").is_file():
        raise SystemExit("Run metal/build_mesa_panfrost.sh first")
    pi = Path(os.environ.get("MALUM_V3D_GRAPHICS", GRAPHICS)).resolve()
    if not (pi / "out/generated/malum_programs.h").is_file():
        raise SystemExit("Set MALUM_V3D_GRAPHICS to the Pi build/graphics directory")
    bundle.SCRATCH = Path(os.environ.get("MALUM_OUT_DIR", PROJECT / "build/mali-metal")).resolve()
    work = GRAPHICS / NAME
    obj = bundle.compile_plugin(work, [
        "-iquote", HERE / "include", "-iquote", HERE, "-DMalumV3DMTLDevice=" + PRINCIPAL,
        "-I", pi / "out/generated", "-I", pi / "out/mesa-build/src/broadcom/cle", "-I", pi / "mesa/src",
    ])
    with tempfile.TemporaryDirectory(dir=work) as tmp:
        libs = backend(Path(tmp)) + bundle.system_libs(work)
        bundle.link_bundle(work, obj, libs, NAME, PRINCIPAL, IDENTIFIER, runtime_notices(sections=SECTIONS))


if __name__ == "__main__":
    main()
