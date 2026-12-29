"""Build and run tests/graphics/test_air_values.c against a Linux Mesa build.

Needs llvm-config, clang and a Mesa tree with its NIR libraries built: MESA_SRC_DIR and MESA_BUILD_DIR as for
malum-air2v3d, or drivers/v3d71/air2v3d/mesa-v3d. Skipped without them.
"""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARCHIVES = (
    "src/compiler/nir/libnir.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/util/libmesa_util_simd.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/blake3/libblake3.a",
)
DEFINES = (
    "__STDC_CONSTANT_MACROS __STDC_FORMAT_MACROS __STDC_LIMIT_MACROS _GNU_SOURCE HAVE_PTHREAD "
    "HAVE_STRUCT_TIMESPEC USE_GCC_ATOMIC_BUILTINS HAVE___BUILTIN_CLZ HAVE___BUILTIN_CLZLL "
    "HAVE___BUILTIN_CTZ HAVE___BUILTIN_FFS HAVE___BUILTIN_FFSLL HAVE___BUILTIN_POPCOUNT "
    "HAVE___BUILTIN_POPCOUNTLL HAVE___BUILTIN_UNREACHABLE HAVE___BUILTIN_EXPECT HAVE_FUNC_ATTRIBUTE_PACKED "
    "HAVE_FUNC_ATTRIBUTE_UNUSED HAVE_FUNC_ATTRIBUTE_NORETURN MESA_DEBUG=0 NDEBUG UTIL_ARCH_LITTLE_ENDIAN=1 "
    "UTIL_ARCH_BIG_ENDIAN=0"
).split()


def mesa():
    src = Path(os.environ.get("MESA_SRC_DIR") or ROOT / "drivers/v3d71/air2v3d/mesa-v3d")
    build = Path(os.environ.get("MESA_BUILD_DIR") or src / "build")
    if all((build / a).is_file() for a in ARCHIVES):
        return src, build
    return None


class AirValuesTest(unittest.TestCase):
    def test_values(self):
        tools = [shutil.which(t) for t in ("llvm-config", "clang", "clang++")]
        trees = mesa()
        if not all(tools) or not trees:
            self.skipTest("needs LLVM and a built Mesa (MESA_SRC_DIR, MESA_BUILD_DIR)")
        config, cc, cxx = tools
        src, build = trees

        def llvm(*args):
            return subprocess.check_output([config, *args], text=True).split()

        runtime = ROOT / "drivers/v3d71/air2v3d/runtime"
        flags = ["-O1", *("-D" + d for d in DEFINES), "-I", str(runtime), "-I", str(ROOT / "drivers/v3d71/metal")]
        flags += ["-I", str(ROOT / "drivers/v3d71/metal/v3d")]
        for tree in (src, build):
            for sub in ("include", "src", "src/compiler", "src/compiler/nir", "src/util", "src/broadcom"):
                flags += ["-isystem", str(tree / sub)]
        include = llvm("--includedir")[0]
        if include != "/usr/include":
            flags += ["-isystem", include]
        units = (
            (cc, "-std=gnu11", runtime / "air2nir.c"),
            (cxx, "-std=c++20", runtime / "air2nir_passes.cpp"),
            (cc, "-std=gnu11", ROOT / "tests" / "graphics" / "test_air_values.c"),
        )
        with tempfile.TemporaryDirectory() as tmp:
            objects = []
            for compiler, std, source in units:
                objects.append(f"{tmp}/{source.name}.o")
                subprocess.run([compiler, std, *flags, "-c", str(source), "-o", objects[-1]], check=True)
            link = [cxx, *objects, "-o", f"{tmp}/values", "-Wl,--start-group"]
            link += [str(build / a) for a in ARCHIVES] + ["-Wl,--end-group"]
            link += llvm("--ldflags", "--libs", "--system-libs") + ["-lz", "-lzstd", "-lm", "-lpthread"]
            subprocess.run(link, check=True)
            llvm_as = Path(llvm("--bindir")[0]) / "llvm-as"
            for name in ("values", "odd_vectors", "varyings", "fc_float", "safe_math", "short_layout", "draw_ids"):
                ll = ROOT / "tests" / "graphics" / "air-unit" / f"{name}.ll"
                subprocess.run([str(llvm_as), str(ll), "-o", f"{tmp}/{name}.bc"], check=True)
            run = subprocess.run([f"{tmp}/values", tmp], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr[-6000:])


if __name__ == "__main__":
    unittest.main()
