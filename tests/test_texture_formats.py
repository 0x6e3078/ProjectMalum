"""Host unit tests for texture formats: BC6/7, PVRTC, compressed pixel formats, 8 RTs, OpenGL."""
import pathlib
import subprocess
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parent.parent


def _compile_and_run(src: pathlib.Path, extra_flags=()):
    with tempfile.TemporaryDirectory() as td:
        exe = pathlib.Path(td) / src.stem
        cmd = [
            "clang", "-O2", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            str(src), *extra_flags, "-o", str(exe),
        ]
        subprocess.run(cmd, check=True)
        res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
        return res.stdout


class TextureFormatsTest(unittest.TestCase):
    def test_bc67_decoder(self):
        _compile_and_run(REPO / "tests/graphics/test_bc67.c")

    def test_pvrtc_decoder(self):
        _compile_and_run(REPO / "tests/graphics/test_pvrtc.c")

    def test_pixels_compressed_formats_and_rt_limits(self):
        code = r"""
#include <assert.h>
#include <stdio.h>
#include "drivers/v3d71/metal/pixels.h"

int main(void) {
    size_t bw = 0, bh = 0;
    /* BC1 (8B 4x4) and BC3/BC7 (16B 4x4) */
    malum_block_dims(130, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(130) == 8);
    malum_block_dims(134, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(134) == 16);
    malum_block_dims(152, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(152) == 16);
    /* PVRTC 2bpp (8x4, 8B) and 4bpp (4x4, 8B) */
    malum_block_dims(160, &bw, &bh);
    assert(bw == 8 && bh == 4 && malum_bpp(160) == 8);
    malum_block_dims(161, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(161) == 8);
    /* ETC2 / EAC */
    malum_block_dims(170, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(170) == 8);
    malum_block_dims(174, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(174) == 16);
    malum_block_dims(180, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(180) == 8);
    malum_block_dims(178, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(178) == 16);
    /* ASTC sRGB (186..190, gap 191, 192..200) and LDR (204..208, gap 209, 210..218) */
    malum_block_dims(186, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(186) == 16);
    malum_block_dims(190, &bw, &bh);
    assert(bw == 6 && bh == 6 && malum_bpp(190) == 16);
    malum_block_dims(191, &bw, &bh);
    assert(bw == 1 && bh == 1);
    malum_block_dims(192, &bw, &bh);
    assert(bw == 8 && bh == 5 && malum_bpp(192) == 16);
    malum_block_dims(193, &bw, &bh);
    assert(bw == 8 && bh == 6 && malum_bpp(193) == 16);
    malum_block_dims(194, &bw, &bh);
    assert(bw == 8 && bh == 8 && malum_block_side(194) == 8 && malum_bpp(194) == 16);
    malum_block_dims(200, &bw, &bh);
    assert(bw == 12 && bh == 12 && malum_bpp(200) == 16);
    malum_block_dims(209, &bw, &bh);
    assert(bw == 1 && bh == 1);
    malum_block_dims(212, &bw, &bh);
    assert(bw == 8 && bh == 8 && malum_block_side(212) == 8 && malum_bpp(212) == 16);
    malum_block_dims(218, &bw, &bh);
    assert(bw == 12 && bh == 12 && malum_bpp(218) == 16);
    /* Truthful compressed format support: only end-to-end wired ASTC 8x8 (194, 212) */
    assert(malum_compressed_supported(194) && malum_compressed_supported(212));
    assert(!malum_compressed_supported(130) && !malum_compressed_supported(134));
    assert(!malum_compressed_supported(152) && !malum_compressed_supported(160));
    assert(!malum_compressed_supported(170) && !malum_compressed_supported(180));
    assert(!malum_compressed_supported(186) && !malum_compressed_supported(192));
    printf("pixels_ok\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "test_pixels.c"
            src.write_text(code, encoding="utf-8")
            out = _compile_and_run(src, extra_flags=[f"-I{REPO}"])
            assert "pixels_ok" in out

    def test_eight_color_targets_and_opengl_bundle_gate(self):
        mfv3d = (REPO / "drivers/v3d71/metal/v3d/mfv3d.h").read_text(encoding="utf-8")
        mfcs = (REPO / "drivers/v3d71/air2v3d/runtime/mfcs.h").read_text(encoding="utf-8")
        v3d_svc = (REPO / "drivers/v3d71/malum_v3d_service.cpp").read_text(encoding="utf-8")
        dev_inc = (REPO / "drivers/v3d71/metal/plugin/device.inc").read_text(encoding="utf-8")
        assert "#define MF_MAX_RTS 8" in mfv3d
        assert "#define MFRP_MAX_RTS 8" in mfcs
        assert '"MetalPluginName", "MalumV3DMetal"' in v3d_svc
        assert '"MetalPluginClassName", "MalumV3DMTLDevice"' in v3d_svc
        # Safety gate: never publish IOGLBundleName="AppleMetalOpenGLRenderer" unless
        # MalumV3DMTLDevice also implements supportsFamily: Apple7 for AppleMetalOpenGLRenderer
        # and wires up rv_function_air; otherwise CGLQueryRendererInfo aborts in
        # GLDDeviceRec::initWithDisplayMask (MTLReleaseAssertionFailure "Unknown GPU!!").
        publishes_gl = 'setPropStr(svc, "IOGLBundleName", "AppleMetalOpenGLRenderer")' in v3d_svc
        metal_supports_gl = '"AppleMetalOpenGLRenderer"' in dev_inc and 'rv_function_air(' in dev_inc
        assert not publishes_gl or metal_supports_gl, (
            "IOGLBundleName=AppleMetalOpenGLRenderer requires paired MalumV3DMetal support"
        )


if __name__ == "__main__":
    unittest.main()
