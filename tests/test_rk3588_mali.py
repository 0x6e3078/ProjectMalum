# SPDX-License-Identifier: MIT
"""Host models for the experimental Mali-G610 kernel driver, and what programs use it through."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "drivers/experimental/rk3588"
MALI = DRIVER.parent / "mali-g610"
METAL = MALI / "metal"
GRAPHICS = ROOT / "build/graphics"


def clean_env():
    return {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}


class TestMali(unittest.TestCase):
    def test_models(self):
        with tempfile.TemporaryDirectory() as td:
            for name in ("mali_power_test", "mali_mcu_test", "mali_mmu_test", "mali_stream_test",
                         "mali_queue_driver", "mali_client_test", "mali_sync_test"):
                source = ROOT / f"tests/rk3588_{name}.cpp"
                exe = Path(td) / name
                for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"]):
                    with self.subTest(name=name, flags=flags):
                        subprocess.run(["clang++", "-std=c++20", "-pthread", "-Wall", "-Wextra", "-Werror",
                                        *flags, f"-I{DRIVER}", f"-I{MALI}", f"-I{ROOT / 'core/kext'}", str(source), "-o", str(exe)],
                                       env=clean_env(), check=True)
                        subprocess.run([str(exe)], env=clean_env(), check=True, timeout=60)

    def test_vm(self):
        source = ROOT / "tests/rk3588_mali_vm_test.cpp"
        fakes = ROOT / "tests/rk3588_mali_vm"
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "mali_vm_test"
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"]):
                with self.subTest(flags=flags):
                    subprocess.run(["clang++", "-std=c++20", "-pthread", "-Wall", "-Wextra", "-Werror", *flags,
                                    "-fno-sanitize-recover=all", f"-I{fakes}", f"-I{DRIVER}", f"-I{MALI}", f"-I{ROOT / 'core/kext'}",
                                    str(source), "-o", str(exe)], env=clean_env(), check=True)
                    subprocess.run([str(exe)], env=clean_env(), check=True, timeout=5)

    def test_drm_layer(self):
        # The Pi's build unpacks the same release, and its patches leave these headers alone.
        headers = [GRAPHICS / "out-mali/mesa-src/include", GRAPHICS / "mesa/include"]
        mesa = next((path for path in headers if (path / "drm-uapi/panthor_drm.h").is_file()), None)
        if sys.platform != "darwin" or not mesa:
            self.skipTest("needs macOS and Mesa's headers under build/graphics")
        sources = [ROOT / "tests/rk3588_mali_drm_shim_test.c", *sorted((METAL / "drm").glob("*.c"))]
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "drm_shim"
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"], ["-O1", "-fsanitize=address,undefined"],
                          ["-O1", "-fsanitize=thread"]):
                with self.subTest(flags=flags):
                    subprocess.run(["xcrun", "clang", "-arch", "arm64", "-mmacosx-version-min=15.0", "-std=c11",
                                    "-Wall", "-Wextra", "-Werror", *flags, f"-I{MALI}", f"-I{METAL / 'drm'}",
                                    f"-I{METAL / 'drm/include'}", "-isystem", str(mesa), *map(str, sources),
                                    "-o", str(exe)], env=clean_env(), check=True)
                    # The second time as in Safari's GPU process, whose sandbox refuses this call.
                    sandbox = ["sandbox-exec", "-p", "(version 1)(allow default)"
                               "(deny system-fcntl (fcntl-command F_DUPFD_CLOEXEC))"]
                    for prefix in ([], sandbox):
                        result = subprocess.run([*prefix, str(exe)], env=clean_env(), capture_output=True, text=True,
                                                timeout=60)
                        self.assertEqual(result.returncode, 0, result.stderr)


class TestMaliMetal(unittest.TestCase):
    """The Metal code for this GPU. Mesa itself is built without the sanitizers."""
    BUILDS = {
        "debug": ["-O0", "-g"],
        "release": ["-O2", "-DNDEBUG"],
        "asan": ["-O1", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer"],
        "tsan": ["-O1", "-g", "-fsanitize=thread", "-fno-omit-frame-pointer"],
    }
    LONG = ("_the_shaders_of_cxx_templates_have_mangled_names_that_are_longer_than_any_fixed_buffer_would_be"
            "_so_the_whole_name_is_needed_to_find_the_function")
    SHADERS = ("vs_main", "fs_tex", "fs_fbfetch", "fs_builtins", "vs_ids", "cs_levels", "cs_block",
               "cs_tile", "fs_two_sources", "vs" + LONG, "fs" + LONG)

    @classmethod
    def setUpClass(cls):
        out = GRAPHICS / "out-mali"
        cls.mesa = out / "lib/libmalum_panfrost.a"
        if not cls.mesa.is_file() or not (out / "panfrost.flags").is_file():
            raise unittest.SkipTest("needs metal/build_mesa_panfrost.sh")
        config = os.environ.get("LLVM_CONFIG") or shutil.which("llvm-config")
        if not config:
            raise unittest.SkipTest("needs llvm-config")

        def llvm(*args):
            return subprocess.check_output([config, *args], text=True).split()

        cls.sdk = ["-arch", "arm64", "-isysroot",
                   subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()]
        headers = [out / flag.split("/out-mali/", 1)[1] for flag in (out / "panfrost.flags").read_text().split()
                   if "/out-mali/" in flag]
        cls.flags = ["-D_GNU_SOURCE", *(out / "panfrost.defs").read_text().split()]
        for path in [out / "mesa-src/src/panfrost/shared", *headers]:
            cls.flags += ["-isystem", str(path)]
        cls.libs = [str(cls.mesa), f"-L{llvm('--libdir')[0]}",
                    *llvm("--link-static", "--libs", "core", "bitreader", "ipo", "instcombine", "scalaropts",
                          "transformutils", "analysis", "target"),
                    *(out / "panfrost.libs").read_text().split()]

        td = tempfile.TemporaryDirectory()
        cls.addClassCleanup(td.cleanup)
        cls.tmp = Path(td.name)
        cls.air = {name: cls.tmp / f"{name}.air" for name in cls.SHADERS}
        cls.run_tool("xcrun", "clang", *cls.sdk, "-framework", "Foundation", "-framework", "Metal",
                     ROOT / "tests/rk3588_mali_extract_air.m", "-o", cls.tmp / "extract_air")
        cls.run_tool(cls.tmp / "extract_air", ROOT / "tests/rk3588_mali_shaders.metal",
                     *(arg for pair in cls.air.items() for arg in pair))

        # The Pi's translator stays as it is: the patch goes on a copy.
        cls.runtime = cls.tmp / "drivers/v3d71/air2v3d/runtime"
        shutil.copytree(ROOT / "drivers/v3d71/air2v3d/runtime", cls.runtime)
        cls.run_tool("git", "apply", METAL / "air.patch", cwd=cls.tmp)
        cls.translator = []
        for name in ("air2nir.c", "air_stitch.c", "air_reflect.c", "mfcs_zstd_stubs.c"):
            cls.translator.append(cls.tmp / f"{name}.o")
            cls.run_tool("xcrun", "clang", *cls.sdk, "-O2", "-std=c11", f"-I{cls.runtime}",
                         f"-I{ROOT / 'drivers/v3d71/metal/v3d'}", f"-I{llvm('--includedir')[0]}", *cls.flags,
                         "-c", cls.runtime / name, "-o", cls.translator[-1])
        cls.translator.append(cls.tmp / "air2nir_passes.o")
        cls.run_tool("xcrun", "clang++", *cls.sdk, "-O2", "-std=c++17", "-fno-rtti", "-fno-exceptions", "-DNDEBUG",
                     f"-I{llvm('--includedir')[0]}", "-c", cls.runtime / "air2nir_passes.cpp",
                     "-o", cls.translator[-1])

    @staticmethod
    def run_tool(*args, **kwargs):
        subprocess.run([str(arg) for arg in args], env=clean_env(), check=True, **kwargs)

    def run_tests(self, sources, tests):
        """Each of `tests` (its name, and its shaders) is one program with all of `sources`."""
        for build, flags in self.BUILDS.items():
            def compiled(source):
                obj = self.tmp / f"{source.stem}_{build}.o"
                self.run_tool("xcrun", "clang", *self.sdk, "-mmacosx-version-min=15.0", "-std=c11", "-Wall", "-Wextra",
                              "-Werror", "-Wno-unused-parameter", *flags, f"-I{METAL}", f"-I{METAL / 'drm/include'}",
                              f"-I{MALI}", f"-I{self.runtime}", f"-I{ROOT / 'drivers/v3d71/metal/compositor'}",
                              f"-I{ROOT / 'drivers/v3d71/metal/v3d'}", *self.flags, "-c", source, "-o", obj)
                return obj

            shared = [compiled(source) for source in sources]
            for name, shaders in tests.items():
                with self.subTest(name=name, build=build):
                    exe = self.tmp / f"{name}_{build}"
                    # -w: Homebrew builds LLVM for a newer macOS, and ld says so for each object.
                    self.run_tool("xcrun", "clang++", *self.sdk, "-mmacosx-version-min=15.0", "-Wl,-w", *flags,
                                  compiled(ROOT / f"tests/rk3588_mali_{name}_test.c"), *shared, *self.translator,
                                  *self.libs, "-framework", "CoreFoundation", "-framework", "IOKit", "-o", exe)
                    env = {**clean_env(), "ASAN_OPTIONS": "detect_leaks=0", "MallocScribble": "1"}
                    result = subprocess.run([str(exe), *(str(self.air[shader]) for shader in shaders)], env=env,
                                            capture_output=True, text=True, timeout=300)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("ALL PASS:", result.stdout)

    def test_shader_lowering(self):
        self.run_tests([*sorted((METAL / "drm").glob("*.c")),
                        *(METAL / name for name in ("mali_air_nir.c", "mali_imageblock.c", "mali_shader_cache.c"))],
                       {"air": ("fs_builtins", "vs_ids", "cs_levels", "cs_block", "fs_fbfetch", "cs_tile",
                                "fs_two_sources"),
                        "shader_cache": ("vs_main", "fs_tex")})

    def test_scanout(self):
        for build in self.BUILDS:
            for source in ("show_test.m", "present_test.c"):
                with self.subTest(build=build, source=source):
                    exe = self.tmp / "scanout"
                    self.run_tool("xcrun", "clang", *self.sdk, "-Wall", "-Werror", *self.BUILDS[build],
                                  f"-I{METAL}", f"-I{METAL / 'drm/include'}", f"-I{MALI}", f"-I{self.runtime}",
                                  f"-I{ROOT / 'drivers/v3d71/metal/v3d'}", *self.flags,
                                  ROOT / f"tests/rk3588_mali_{source}", self.mesa, "-Wl,-dead_strip",
                                  "-lobjc", "-o", exe)
                    self.run_tool(exe, timeout=30)

    def test_backend(self):
        # Without metal/drm: the tests put a model of the kernel under its queues.
        self.run_tests(sorted(set(METAL.glob("mali_*.c")) - {METAL / "mali_gallium_present.c"}),
                       {"compute": ("cs_levels", "cs_block"),
                        "gallium_backend": ("vs_main", "fs_tex", "fs_fbfetch", "fs_builtins", "vs" + self.LONG,
                                            "fs" + self.LONG),
                        "async": ("vs_main", "fs_tex")})
