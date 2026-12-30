/* SPDX-License-Identifier: MIT */
/* Metal's compute passes on Mesa's real Panfrost driver, over a model of the kernel. Groups, fences and
 * syncobjs are the driver's own (malum_drm_sync.c). No GPU runs, so this looks at the work that is sent.
 *
 * Usage: rk3588_mali_compute_test <cs_levels.air> <cs_block.air>
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "compiler/glsl_types.h"
#include "mali_gallium_queue.h"
#include "mfcs.h"
#include "rk3588_mali_uapi.h"
#include "util/u_inlines.h"

#include "rk3588_mali_mock_drm.h"

#include "mfcs_copy_bytes_air.h"
#include "mfcs_fill_buffer_air.h"
#include "mfcs_mip_air.h"
#include "mfcs_ycbcr_load_air.h"

int main(int argc, char **argv) {
    CHECK(argc == 3);
    size_t cs_levels_sz = 0u, cs_block_sz = 0u;
    uint8_t *cs_levels_air = read_file_all(argv[1], &cs_levels_sz);
    uint8_t *cs_block_air = read_file_all(argv[2], &cs_block_sz);
    CHECK(cs_levels_air != NULL && cs_block_air != NULL);

    /* 1. Format & inline constexpr sampler contract checks. */
    CHECK(mali_mtl_to_pipe_format(40u) == PIPE_FORMAT_B5G6R5_UNORM);
    CHECK(mali_mtl_to_pipe_format(41u) == PIPE_FORMAT_A1B5G5R5_UNORM);
    CHECK(mali_mtl_to_pipe_format(42u) == PIPE_FORMAT_A4B4G4R4_UNORM);
    CHECK(mali_mtl_to_pipe_format(43u) == PIPE_FORMAT_B5G5R5A1_UNORM);
    CHECK(mali_mtl_to_pipe_format(80u) == PIPE_FORMAT_B8G8R8A8_UNORM);
    CHECK(mali_mtl_to_pipe_format(115u) == PIPE_FORMAT_R16G16B16A16_FLOAT);
    CHECK(mali_mtl_to_pipe_format(260u) == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT);
    CHECK(mali_mtl_to_pipe_format(9999u) == PIPE_FORMAT_NONE);
    CHECK(mali_mtl_vertex_format(31u) == PIPE_FORMAT_R32G32B32A32_FLOAT);
    CHECK(mali_mtl_vertex_format(255u) == PIPE_FORMAT_NONE);
    CHECK(mfrp_zs_pitch(1u, 2u) / 2u >= mfrp_s8_pitch(1u, 2u));
    struct mfcs_texture stencil = {.pixel_format = 253u, .width = 64u, .pitch = 64u};
    CHECK(mfcs_bind_stencil_plane(&stencil) && stencil.pixel_format == 253u);

    CHECK(mali_mtl_blend_factor(5u) == PIPE_BLENDFACTOR_INV_SRC_ALPHA);
    CHECK(mali_mtl_blend_op(2u) == PIPE_BLEND_REVERSE_SUBTRACT);
    CHECK(mali_mtl_compare(1u) == PIPE_FUNC_LESS);
    CHECK(mali_mtl_stencil_op(6u) == PIPE_STENCIL_OP_INCR_WRAP);
    CHECK(mali_mtl_primitive(4u) == MESA_PRIM_TRIANGLE_STRIP);

    struct mfcs_sampler dec;
    mali_decode_inline_sampler((1ULL << 0) | (2ULL << 3) | (1ULL << 9) | (1ULL << 11) | (2ULL << 13), &dec);
    CHECK(dec.valid && dec.addr_s == MFCS_ADDR_CLAMP_EDGE && dec.addr_t == MFCS_ADDR_REPEAT);
    CHECK(dec.mag_linear && dec.min_linear && dec.mip == 2u && dec.normalized);

    /* 2. Initialize unified Gallium Panfrost backend via mock Panthor DRM fd. */
    /* A buffer written before the first GPU work must not cost the process its GPU. */
    const pid_t early = fork();
    if (early == 0) {
        mfcs_clean(1u, MALUM_MALI_BO_HANDLE_BASE + 1u, 0u, 0u, 1);
        _exit(g_drm_open && g_st.bo_syncs == 1u && mfcs_init(1u) == 1 ? 0 : 1);
    }
    int early_status = -1;
    CHECK(early > 0 && waitpid(early, &early_status, 0) == early && early_status == 0);

    CHECK(mfcs_init(0u) == 1);

    struct mali_ctx *mc = mali_ctx_get();
    const char *renderer = mc->screen->get_name(mc->screen);
    CHECK(renderer && strstr(renderer, "G610"));
    struct mfrp_attachment bad_zs = {
        .handle = 5003u, .width = 32u, .height = 32u, .pixel_format = 260u, .pitch = 256u};
    CHECK(!mali_wrap_attachment(mc, &bad_zs, 1u, 1u, NULL));
    /* RenderBox makes its pipelines before anything else needs an array type. */
    CHECK(glsl_get_length(glsl_array_type(glsl_float_type(), 3u, 0u)) == 3);
    CHECK(!mali_wrap_buffer(mc, 5001u, UINT64_MAX, true));
    struct mfcs_texture malformed = {
        .handle = 5002u, .width = 64u, .height = 8u, .pitch = 255u, .pixel_format = 80u};
    CHECK(!mali_wrap_texture_2d(mc, &malformed, NULL));
    malformed.pitch = 256u;
    malformed.levels = MFCS_MAX_LEVELS + 1;
    CHECK(!mali_wrap_texture_2d(mc, &malformed, NULL));
    malformed.levels = 1u;
    malformed.layers = 65537u;
    CHECK(!mali_wrap_texture_2d(mc, &malformed, NULL));

    bad_zs.pixel_format = 253u;
    bad_zs.pitch = 31u;
    CHECK(!mali_wrap_attachment(mc, &bad_zs, 1u, 1u, NULL));
    struct mali_sync_set sync = {0};
    malformed.layers = 2u;
    malformed.kind = MFCS_TEX_2D_ARRAY;
    malformed.pitch = UINT32_MAX;
    mali_sync_add_texture(&sync, &malformed, false);
    CHECK(sync.overflow && !sync.staged_bytes);

    /* 3. Compute pipelines (mfcs_*): fill, copy, mip (inline sampler + texture), ycbcr. */
    char err[256] = {0};
    struct mfcs_pipeline *p_fill =
        mfcs_pipeline_create(kMfcsFillAir, sizeof(kMfcsFillAir), MFCS_FILL_KERNEL, NULL, err, sizeof(err));
    CHECK(p_fill != NULL);
    CHECK(mfcs_pipeline_max_threads(p_fill) == mc->screen->compute_caps.max_threads_per_block);
    CHECK(mfcs_pipeline_most_threads(p_fill) == 256u);

    struct mfcs_bindings cb;
    memset(&cb, 0, sizeof(cb));
    uint32_t fill_params[4] = {0x12345678u, 64u, 0u, 0u};
    cb.buffers[0].handle = 1001u;
    cb.buffers[0].size = 4096u;
    cb.buffers[1].bytes = fill_params;
    cb.buffers[1].bytes_len = sizeof(fill_params);
    uint32_t tgs[3] = {1u, 1u, 1u}, tpg[3] = {64u, 1u, 1u}, grid[3] = {64u, 1u, 1u};
    CHECK(mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute >= 1u && g_st.external_wraps >= 1u);

    last_clean_len = UINT64_MAX;
    mfcs_clean(0u, MALUM_MALI_BO_HANDLE_BASE + 7u, 0x100080u, 64u, 1);
    CHECK(last_clean_len == 0u); /* no BO-relative offset available, clean entire BO */
    cb.buffers[0].handle = MALUM_MALI_BO_HANDLE_BASE + 7u;
    cb.buffers[0].alias = 9u; /* non-WindowServer encoders only fill alias */
    unsigned launched = g_st.run_compute;
    reject_wait = true;
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)));
    reject_wait = false;
    reject_clean = true;
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)));
    CHECK(g_st.run_compute == launched && g_st.surf_write_begins == g_st.surf_write_ends);
    reject_clean = false;
    reject_end = true;
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)));
    reject_end = false;

    /* Panfrost caps on Valhall are 256 threads and 65535 groups per dimension. */
    uint32_t bad_tpg[3] = {257u, 1u, 1u};
    uint32_t bad_grid[3] = {1u, 65536u, 1u};
    CHECK(!mfcs_dispatch(p_fill, &cb, bad_grid, tpg, NULL, err, sizeof(err)));
    err[0] = 0;
    CHECK(mfcs_dispatch(p_fill, &cb, tgs, bad_tpg, NULL, err, sizeof(err)) == 0 && err[0] != 0);
    /* More than 256 threads only for a kernel with registers to spare (this one), and never above 1024. */
    uint32_t big_tpg[3] = {32u, 32u, 1u}, over_tpg[3] = {64u, 32u, 1u};
    CHECK(mfcs_dispatch(p_fill, &cb, tgs, big_tpg, NULL, err, sizeof(err)) == 1);
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, over_tpg, NULL, err, sizeof(err)));
    uint32_t wrap_tpg[3] = {1u << 31, 1u << 31, 4u};
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, wrap_tpg, NULL, err, sizeof(err)));
    mfcs_pipeline_destroy(p_fill);

    struct mfcs_pipeline *copy =
        mfcs_pipeline_create(kMfcsCopyAir, sizeof(kMfcsCopyAir), MFCS_COPY_KERNEL, NULL, err, sizeof(err));
    CHECK(copy);
    memset(&cb, 0, sizeof(cb));
    uint32_t rows[8] = {0, 0, 256, 1, 256, 256, 64, 0};
    cb.buffers[0] = (struct mfcs_buffer){.handle = 1001u, .size = 4096u};
    cb.buffers[1] = (struct mfcs_buffer){.handle = 1005u, .size = 4096u};
    cb.buffers[2] = (struct mfcs_buffer){.bytes = rows, .bytes_len = sizeof(rows)};
    launched = g_st.run_compute;
    CHECK(mfcs_dispatch(copy, &cb, tgs, tpg, grid, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute > launched);
    mfcs_pipeline_destroy(copy);

    struct mfcs_pipeline *ycc = mfcs_pipeline_create(kMfcsYccLoadAir, sizeof(kMfcsYccLoadAir),
                                                     MFCS_YCC_LOAD_KERNEL, NULL, err, sizeof(err));
    CHECK(ycc);
    /* One 8x8 group, 4:2:0, load every pixel. The mock checks commands only. */
    uint32_t planes[32] = {8, 8, 16, 2, 2, 2, 2, 2};
    uint32_t tile[3] = {8, 8, 1};
    cb.buffers[2] = (struct mfcs_buffer){.handle = 1006u, .size = 4096u};
    cb.buffers[3] = (struct mfcs_buffer){.bytes = planes, .bytes_len = sizeof(planes)};
    launched = g_st.run_compute;
    CHECK(mfcs_dispatch(ycc, &cb, tgs, tile, NULL, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute > launched);
    mfcs_pipeline_destroy(ycc);

    /* Mip compute (2D texture + inline constexpr sampler + storage image write). */
    struct mfcs_pipeline *p_mip =
        mfcs_pipeline_create(kMfcsMipAir, sizeof(kMfcsMipAir), MFCS_MIP_KERNEL, NULL, err, sizeof(err));
    CHECK(p_mip != NULL);
    memset(&cb, 0, sizeof(cb));
    cb.textures[0] = (struct mfcs_texture){.handle = 1002u,
                                           .width = 64u,
                                           .height = 64u,
                                           .pitch = 256u,
                                           .pixel_format = 80u,
                                           .kind = MFCS_TEX_2D,
                                           .layers = 1u,
                                           .levels = 1u};
    cb.textures[1] = (struct mfcs_texture){.handle = 1003u,
                                           .width = 32u,
                                           .height = 32u,
                                           .pitch = 128u,
                                           .pixel_format = 80u,
                                           .kind = MFCS_TEX_2D,
                                           .layers = 1u,
                                           .levels = 1u};
    uint32_t mip_tgs[3] = {4u, 4u, 1u}, mip_tpg[3] = {8u, 8u, 1u};
    launched = g_st.run_compute;
    CHECK(mfcs_dispatch(p_mip, &cb, mip_tgs, mip_tpg, NULL, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute > launched);
    /* Also test unaligned-pitch fallback upload/readback path. */
    cb.textures[0].handle = 1004u;
    cb.textures[0].pitch = 260u; /* non-64B aligned -> forces fallback texture */
    CHECK(mfcs_dispatch(p_mip, &cb, mip_tgs, mip_tpg, NULL, err, sizeof(err)) == 1);
    mfcs_pipeline_destroy(p_mip);
    CHECK(g_st.req_streams[REQ_COMPUTE] == g_st.run_compute && g_st.bad_requests == 0u);

    /* The whole way through the driver, with a level that the texture doesn't have among them. */
    struct mfcs_pipeline *p_level =
        mfcs_pipeline_create(cs_levels_air, cs_levels_sz, "cs_levels", NULL, err, sizeof(err));
    struct mfcs_pipeline *p_block =
        mfcs_pipeline_create(cs_block_air, cs_block_sz, "cs_block", NULL, err, sizeof(err));
    CHECK(p_level != NULL && p_block != NULL);
    static const uint32_t one_level = 1u;
    memset(&cb, 0, sizeof(cb));
    cb.buffers[0].bytes = &one_level;
    cb.buffers[0].bytes_len = sizeof(one_level);
    cb.textures[2] = (struct mfcs_texture){.handle = 1003u,
                                           .width = 32u,
                                           .height = 32u,
                                           .pitch = 256u,
                                           .pixel_format = 115u,
                                           .kind = MFCS_TEX_2D,
                                           .layers = 1u,
                                           .levels = 2u,
                                           .level_offset = {0u, 8192u},
                                           .level_pitch = {256u, 128u}};
    cb.textures[3] = cb.textures[2];
    const uint32_t one_group[3] = {1u, 1u, 1u}, group8[3] = {8u, 8u, 1u}, group16[3] = {16u, 16u, 1u};
    CHECK(mfcs_dispatch(p_level, &cb, one_group, group8, NULL, err, sizeof(err)) == 1);
    CHECK(mfcs_dispatch(p_block, &cb, one_group, group16, NULL, err, sizeof(err)) == 1);
    mfcs_pipeline_destroy(p_level);
    mfcs_pipeline_destroy(p_block);
    free(cs_levels_air);
    free(cs_block_air);
    printf("ALL PASS: Metal's compute passes through Gallium\n");
    return 0;
}
