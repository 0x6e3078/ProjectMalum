"""Host unit tests for texture formats: BC6/7, PVRTC, compressed pixel formats, 8 RTs, OpenGL."""
import pathlib
import subprocess
import tempfile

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


def test_bc67_decoder():
    _compile_and_run(REPO / "tests/graphics/test_bc67.c")


def test_pvrtc_decoder():
    _compile_and_run(REPO / "tests/graphics/test_pvrtc.c")


def test_pixels_compressed_formats_and_rt_limits():
    code = r"""
#include <assert.h>
#include <stdio.h>
#include "malum-metal/pixels.h"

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
    /* ASTC 4x4, 8x8, 12x12 */
    malum_block_dims(186, &bw, &bh);
    assert(bw == 4 && bh == 4 && malum_bpp(186) == 16);
    malum_block_dims(193, &bw, &bh);
    assert(bw == 8 && bh == 8 && malum_bpp(193) == 16);
    malum_block_dims(199, &bw, &bh);
    assert(bw == 12 && bh == 12 && malum_bpp(199) == 16);
    malum_block_dims(217, &bw, &bh);
    assert(bw == 12 && bh == 12 && malum_bpp(217) == 16);
    printf("pixels_ok\n");
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as td:
        src = pathlib.Path(td) / "test_pixels.c"
        src.write_text(code, encoding="utf-8")
        out = _compile_and_run(src, extra_flags=[f"-I{REPO}"])
        assert "pixels_ok" in out


def test_eight_color_targets_and_opengl_bundle_gate():
    mfv3d = (REPO / "malum-metal/v3d/mfv3d.h").read_text(encoding="utf-8")
    mfcs = (REPO / "malum-air2v3d/runtime/mfcs.h").read_text(encoding="utf-8")
    v3d_svc = (REPO / "malum-kext/malum_v3d_service.cpp").read_text(encoding="utf-8")
    dev_inc = (REPO / "malum-metal/plugin/device.inc").read_text(encoding="utf-8")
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
