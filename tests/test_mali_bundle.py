# SPDX-License-Identifier: MIT
"""Build and inspect both slices of the experimental Mali Metal bundle."""
import os
import plistlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
METAL = ROOT / "drivers/experimental/mali-g610/metal"
GRAPHICS = ROOT / "build/graphics"


class TestMaliBundle(unittest.TestCase):
    @unittest.skipUnless(sys.platform == "darwin", "needs IOKit")
    def test_unmapped_storage(self):
        with tempfile.TemporaryDirectory() as out:
            exe = Path(out) / "probe"
            subprocess.run(["xcrun", "clang", "-Wall", "-Werror", "-O2", "-I", METAL / "include",
                            "-I", METAL, "-I", ROOT / "drivers/v3d71/metal",
                            ROOT / "tests/rk3588_mali_plugin_test.c", "-o", exe], check=True)
            subprocess.run([exe], check=True)

    def test_signed_bundle(self):
        pi = Path(os.environ.get("MALUM_V3D_GRAPHICS", GRAPHICS))
        if not (GRAPHICS / "out-mali/lib/libmalum_panfrost.a").is_file():
            self.skipTest("needs build_mesa_panfrost.sh")
        if not (pi / "out/generated/malum_programs.h").is_file():
            self.skipTest("needs generated Pi renderer headers")
        with tempfile.TemporaryDirectory() as out:
            build = subprocess.run([sys.executable, METAL / "build_mali_metal.py"],
                                   env=dict(os.environ, MALUM_OUT_DIR=out), capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            bundle = Path(out) / "MalumMaliMetal.bundle"
            contents = bundle / "Contents"
            info = plistlib.loads((contents / "Info.plist").read_bytes())
            self.assertEqual(info["CFBundleIdentifier"], "com.malum.MalumMaliMetal")
            self.assertEqual(info["NSPrincipalClass"], "MalumMaliMTLDevice")
            self.assertEqual(info["CFBundleExecutable"], "MalumMaliMetal")
            exe = contents / "MacOS/MalumMaliMetal"
            subprocess.run(["codesign", "--verify", "--strict", "--all-architectures", bundle], check=True)
            loader = Path(out) / "load"
            subprocess.run(["xcrun", "clang", "-arch", "arm64", "-Wall", "-Werror", "-framework", "Foundation",
                            "-framework", "IOKit", "-framework", "Metal", ROOT / "tests/rk3588_mali_load_test.m",
                            "-o", loader], check=True)
            subprocess.run([loader, exe], check=True, timeout=15)
            # WAIT_SWAP and SURFACE_WAIT live in the show thread and DRM respectively.
            obj = GRAPHICS / "MalumMaliMetal/device.arm64.o"
            imports = subprocess.check_output(["nm", "-u", obj], text=True)
            self.assertNotIn("_IOConnect", imports)
            self.assertIn("_malum_drm_call_struct", imports)
            self.assertIn("_mali_picture_commit", imports)
            for arch in ("arm64", "arm64e"):
                symbols = subprocess.check_output(["nm", "-arch", arch, "-gjU", exe], text=True)
                self.assertEqual(symbols.split(), ["_OBJC_CLASS_$_MalumMaliMTLDevice"])
                imports = subprocess.check_output(["nm", "-arch", arch, "-um", exe], text=True)
                self.assertIn("_IOServiceOpen", imports)
                for line in imports.splitlines():
                    self.assertRegex(line, r"\(from (CoreFoundation|Foundation|IOKit|IOSurface|Metal|"
                                           r"libSystem|libc\+\+|libexpat|libobjc|libz)\)$")
            notices = (contents / "Resources/THIRD_PARTY_NOTICES.txt").read_bytes()
            for path in ("LICENSE", "licenses/pectin.txt", "licenses/llvm.txt", "licenses/mesa.txt",
                         "licenses/mesa-runtime.txt", "licenses/experimental/mesa-panfrost.txt"):
                self.assertIn((ROOT / path).read_bytes(), notices)
            self.assertIn((METAL / "drm/bsd-2-clause-patent.txt").read_bytes(), notices)
            self.assertIn(b"src/gallium/drivers/panfrost/pan_context.c", notices)
            self.assertIn(b"src/panfrost/lib/pan_props.c", notices)
            self.assertIn(b"BSD-2-Clause-Patent", notices)
