#pragma once
/* Internal helpers shared between mfws_mali.c and mfws_mali_effects.c. */

#include <stddef.h>
#include <stdint.h>

#include "mali_comp_abi.h"
#include "mfws.h"
#include "mfws_mali.h"

enum {
    MALI_PROG_CLEAR_BGRA8 = 0,
    MALI_PROG_CLEAR_RGBA16F = 1,
    MALI_PROG_BLIT_16F_TO_BGRA8 = 2,
    MALI_PROG_QUAD_BGRA8 = 3,
    MALI_PROG_QUAD_RGBA16F = 4,
    MALI_PROG_QUAD_EXT_BGRA8 = 5,
    MALI_PROG_QUAD_EXT_RGBA16F = 6,
    MALI_PROG_QUAD2_BGRA8 = 7,
    MALI_PROG_QUAD2_RGBA16F = 8,
    MALI_PROG_GLASS_BGRA8 = 9,
    MALI_PROG_GLASS_RGBA16F = 10,
    MALI_PROG_VCM_BGRA8 = 11,
    MALI_PROG_VCM_RGBA16F = 12,
    MALI_PROG_BLUR_BGRA8 = 13,
    MALI_PROG_BLUR_RGBA16F = 14,
    MALI_PROG_COUNT = 15,

    MALI_MAX_BATCH_DRAWS = 32,
    MALI_MAX_MULTI_QUADS = 32,
    MALI_FAU_STRIDE = 256u, /* 256 B per draw FAU slot (32 x 64-bit Valhall FAU slots) */
    MALI_STAGE_BYTES = 8u * 1024u * 1024u,
};

/* h0 = written dst BO (0 if scanout FB); h1, h2 = read-only src BOs; clean_mask bits [2:0] = gpu_clean. */
int mali_queue_dispatch(int prog_idx, const void *args, size_t args_bytes, uint32_t w, uint32_t h,
                        uint32_t h0, uint32_t h1, uint32_t h2, uint8_t clean_mask);
int mali_reserve_batch(uint32_t nquads, uint32_t need_bos);
int mali_stage_surface(const struct mfws_surface *s, uint64_t *out_va, uint32_t *out_handle, uint32_t *out_pitch_px);
int mali_tex_flags_basic(const struct mfws_surface *t, uint32_t *flags_io);
int mali_map_quad2_input(int in_kind, uint32_t *flags_out, int *need_tex_out);
int mali_extract_draw_quads(const struct mfws_draw *d, int need_uv0, uint32_t tex0_w, uint32_t tex0_h, int norm0,
                            int need_uv1, uint32_t tex1_w, uint32_t tex1_h, int norm1, MaliRectQuad *quads,
                            uint32_t *out_nquads);
void mali_record_draw(void);
void mali_record_op_decline(int op, uint32_t sig);
void mali_record_quad_decline(uint32_t qcnt);
int mali_map_swizzle(int in_kind, uint32_t *out_swiz);

/* Effect dispatchers implemented in mfws_mali_effects.c (caller holds g_mali_lock).
 * Return: 1 = queued on Mali GPU (or fully clipped no-op), 0 = declined (caller flushes & falls back). */
int mfws_mali_draw_glass(const struct mfws_draw *d, int dst_16f, int dst_rgba8, uint32_t blend_cfg);
int mfws_mali_draw_blur(const struct mfws_draw *d, int dst_16f, int dst_rgba8, uint32_t blend_cfg);
int mfws_mali_draw_vcm(const struct mfws_draw *d, int dst_16f, int dst_rgba8, uint32_t blend_cfg,
                       int is_blend_vcm);
