#pragma once
/* Mali-G610 WindowServer compositor helpers (shared by mfws_mali.c, MalumV3DMetal.m, and host tests).
 * Kept free of system headers beyond <stdint.h> so MalumV3DMetal.m (-nostdinc) can include it directly.
 */

#include <stdint.h>
#include "mfws.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t x0, y0, w, h;
    float u0, v0, du_dx, dv_dy;
    float u1, v1, du1_dx, dv1_dy;
    float r, g, b, a;
} MaliRectQuad;

/* Extract an axis-aligned, uniform-color, non-rotated quad (with optional stage-0 & stage-1 UVs)
 * from mfws_draw vertices and intersect with [clip_x0..clip_x1) x [clip_y0..clip_y1) and [0..dst_w) x [0..dst_h).
 * Returns:  1 = valid non-empty rect written to *out
 *           2 = valid quad but fully clipped away (no-op draw)
 *           0 = not an axis-aligned uniform-color quad (caller must fall back to CPU). */
static inline int mfws_mali_extract_quad2(const struct mfws_vertex *verts, const uint8_t *vok, uint32_t count,
                                          int strip, int need_uv0, uint32_t tex0_w, uint32_t tex0_h, int norm0,
                                          int need_uv1, uint32_t tex1_w, uint32_t tex1_h, int norm1,
                                          uint32_t dst_w, uint32_t dst_h, int clip_x0, int clip_y0, int clip_x1,
                                          int clip_y1, MaliRectQuad *out) {
    if (!verts || !out) return 0;
    if (!((strip && count == 4u) || (!strip && count == 6u))) return 0;
    if (vok) {
        for (uint32_t i = 0; i < count; ++i)
            if (!vok[i]) return 0;
    }

    float min_x = verts[0].x, max_x = verts[0].x;
    float min_y = verts[0].y, max_y = verts[0].y;
    const float r0 = verts[0].r, g0 = verts[0].g, b0 = verts[0].b, a0 = verts[0].a;
    for (uint32_t i = 1u; i < count; ++i) {
        const float x = verts[i].x, y = verts[i].y;
        if (x < min_x) min_x = x;
        if (x > max_x) max_x = x;
        if (y < min_y) min_y = y;
        if (y > max_y) max_y = y;
        float dr = verts[i].r - r0; if (dr < 0.0f) dr = -dr;
        float dg = verts[i].g - g0; if (dg < 0.0f) dg = -dg;
        float db = verts[i].b - b0; if (db < 0.0f) db = -db;
        float da = verts[i].a - a0; if (da < 0.0f) da = -da;
        if (dr > 1e-4f || dg > 1e-4f || db > 1e-4f || da > 1e-4f) return 0;
    }

    const float dx = max_x - min_x;
    const float dy = max_y - min_y;
    if (dx <= 1e-3f || dy <= 1e-3f) return 2;

    uint32_t corner_mask = 0u;
    float u0_left = 0.0f, u0_right = 0.0f, v0_top = 0.0f, v0_bot = 0.0f;
    float u1_left = 0.0f, u1_right = 0.0f, v1_top = 0.0f, v1_bot = 0.0f;
    int has_ul0 = 0, has_ur0 = 0, has_vt0 = 0, has_vb0 = 0;
    int has_ul1 = 0, has_ur1 = 0, has_vt1 = 0, has_vb1 = 0;
    for (uint32_t i = 0u; i < count; ++i) {
        const float x = verts[i].x, y = verts[i].y;
        float ex0 = x - min_x; if (ex0 < 0.0f) ex0 = -ex0;
        float ex1 = x - max_x; if (ex1 < 0.0f) ex1 = -ex1;
        float ey0 = y - min_y; if (ey0 < 0.0f) ey0 = -ey0;
        float ey1 = y - max_y; if (ey1 < 0.0f) ey1 = -ey1;
        const int is_left = ex0 <= 1e-3f;
        const int is_right = ex1 <= 1e-3f;
        const int is_top = ey0 <= 1e-3f;
        const int is_bot = ey1 <= 1e-3f;
        if ((!is_left && !is_right) || (!is_top && !is_bot)) return 0;
        corner_mask |= 1u << ((is_right ? 1u : 0u) | (is_bot ? 2u : 0u));

        if (need_uv0) {
            const float u = verts[i].u0 * (norm0 ? (float)tex0_w : 1.0f);
            const float v = verts[i].v0 * (norm0 ? (float)tex0_h : 1.0f);
            if (is_left) {
                if (!has_ul0) { u0_left = u; has_ul0 = 1; }
                else { float d = u - u0_left; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            } else {
                if (!has_ur0) { u0_right = u; has_ur0 = 1; }
                else { float d = u - u0_right; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            }
            if (is_top) {
                if (!has_vt0) { v0_top = v; has_vt0 = 1; }
                else { float d = v - v0_top; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            } else {
                if (!has_vb0) { v0_bot = v; has_vb0 = 1; }
                else { float d = v - v0_bot; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            }
        }
        if (need_uv1) {
            const float u = verts[i].u1 * (norm1 ? (float)tex1_w : 1.0f);
            const float v = verts[i].v1 * (norm1 ? (float)tex1_h : 1.0f);
            if (is_left) {
                if (!has_ul1) { u1_left = u; has_ul1 = 1; }
                else { float d = u - u1_left; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            } else {
                if (!has_ur1) { u1_right = u; has_ur1 = 1; }
                else { float d = u - u1_right; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            }
            if (is_top) {
                if (!has_vt1) { v1_top = v; has_vt1 = 1; }
                else { float d = v - v1_top; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            } else {
                if (!has_vb1) { v1_bot = v; has_vb1 = 1; }
                else { float d = v - v1_bot; if (d < 0.0f) d = -d; if (d > 1e-2f) return 0; }
            }
        }
    }
    if (corner_mask != 0xFu) return 0;

    /* Pixel-center coverage: pixel p is covered iff min <= p + 0.5 < max. */
    int ix0 = (int)min_x;
    if ((float)ix0 + 0.5f < min_x) ++ix0;
    while ((float)ix0 - 0.5f >= min_x) --ix0;
    int ix1 = (int)max_x;
    if ((float)ix1 + 0.5f < max_x) ++ix1;
    while ((float)ix1 - 0.5f >= max_x) --ix1;

    int iy0 = (int)min_y;
    if ((float)iy0 + 0.5f < min_y) ++iy0;
    while ((float)iy0 - 0.5f >= min_y) --iy0;
    int iy1 = (int)max_y;
    if ((float)iy1 + 0.5f < max_y) ++iy1;
    while ((float)iy1 - 0.5f >= max_y) --iy1;

    if (clip_x0 < 0) clip_x0 = 0;
    if (clip_y0 < 0) clip_y0 = 0;
    if (clip_x1 > (int)dst_w) clip_x1 = (int)dst_w;
    if (clip_y1 > (int)dst_h) clip_y1 = (int)dst_h;
    if (ix0 < clip_x0) ix0 = clip_x0;
    if (iy0 < clip_y0) iy0 = clip_y0;
    if (ix1 > clip_x1) ix1 = clip_x1;
    if (iy1 > clip_y1) iy1 = clip_y1;
    if (ix0 >= ix1 || iy0 >= iy1) return 2;

    out->x0 = (uint32_t)ix0;
    out->y0 = (uint32_t)iy0;
    out->w = (uint32_t)(ix1 - ix0);
    out->h = (uint32_t)(iy1 - iy0);
    out->r = r0;
    out->g = g0;
    out->b = b0;
    out->a = a0;
    if (need_uv0) {
        out->du_dx = (u0_right - u0_left) / dx;
        out->dv_dy = (v0_bot - v0_top) / dy;
        out->u0 = u0_left + ((float)ix0 + 0.5f - min_x) * out->du_dx;
        out->v0 = v0_top + ((float)iy0 + 0.5f - min_y) * out->dv_dy;
    } else {
        out->u0 = out->v0 = out->du_dx = out->dv_dy = 0.0f;
    }
    if (need_uv1) {
        out->du1_dx = (u1_right - u1_left) / dx;
        out->dv1_dy = (v1_bot - v1_top) / dy;
        out->u1 = u1_left + ((float)ix0 + 0.5f - min_x) * out->du1_dx;
        out->v1 = v1_top + ((float)iy0 + 0.5f - min_y) * out->dv1_dy;
    } else {
        out->u1 = out->v1 = out->du1_dx = out->dv1_dy = 0.0f;
    }
    return 1;
}

static inline int mfws_mali_extract_quad(const struct mfws_vertex *verts, const uint8_t *vok, uint32_t count,
                                         int strip, int need_uv, uint32_t tex_w, uint32_t tex_h, int normalized,
                                         uint32_t dst_w, uint32_t dst_h, int clip_x0, int clip_y0, int clip_x1,
                                         int clip_y1, MaliRectQuad *out) {
    return mfws_mali_extract_quad2(verts, vok, count, strip, need_uv, tex_w, tex_h, normalized, 0, 1u, 1u, 0,
                                   dst_w, dst_h, clip_x0, clip_y0, clip_x1, clip_y1, out);
}

/* Direct Mali-G610 1080p scanout presentation onto VOP2 framebuffer GPU-VA (0x20000000).
 * Returns 1 if presented on GPU, 0 if caller should fall back to CPU presentation. */
int mfws_mali_present(uint32_t conn, uint32_t src_handle, uint64_t src_va, uint32_t src_w, uint32_t src_h,
                      uint32_t src_pitch_bytes, uint32_t src_pf, uint64_t fb_va, uint32_t fb_w, uint32_t fb_h,
                      uint32_t fb_pitch_bytes, uint32_t fit_x, uint32_t fit_y, uint32_t fit_w, uint32_t fit_h);

#ifdef __cplusplus
}
#endif
