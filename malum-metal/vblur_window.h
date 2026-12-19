#pragma once
#include <float.h>
#include <stddef.h>
#include <stdint.h>

// The cells of a source's summed-area table (integral.h: (w + 1) x (h + 1)
// RGBA cells) that variable_blur_frag can read in one draw, on the CPU
// (rv_vblur_box) or the V3D (mfws vblur_box). Inclusive; x0 > x1 means none.
typedef struct {
    int x0, y0, x1, y1;
} MalumSatWindow;

// rv_vblur_box's box half-width (texels) for blur radius r, with the same
// float operations. It never decreases as r grows.
static inline float malum_vblur_half_width(float r) {
    const float rp = r < 2.0f ? r * 0.5f + 1.0f : r;
    return rp <= 1.0f ? 0.5f : 1.5f * rp;
}

static inline double malum_vblur_min3(double a, double b, double c) {
    return a < b ? (a < c ? a : c) : (b < c ? b : c);
}

static inline double malum_vblur_max3(double a, double b, double c) {
    return a > b ? (a > c ? a : c) : (b > c ? b : c);
}

static inline int malum_vblur_cell(double t, int last) {
    return t <= 0.0 ? 0 : t >= (double)last ? last : (int)t;
}

// The range of one texcoord over the pixels a triangle can shade.
//
// Both rasterisers interpolate texcoords affinely in window space (W = 1).
// A shaded pixel's centre lies in the triangle, inside its bounding box and
// the clip, so the exact value lies in the vertices' range and between the
// values at the corners of that box. The pixel may also lie up to a pixel
// outside the triangle (V3D's vertex snapping): one pixel's change widens the
// vertex range and the box. Last, the float rounding of each rasteriser's
// interpolation (gradients, the start value and per-pixel steps) is bounded
// with a wide margin, scaled by the gradients' condition.
static inline void malum_vblur_texcoord_range(const float *p[3], int k, double bx0, double by0, double bx1,
                                              double by1, double area, double *lo, double *hi) {
    const double ax = p[0][0], ay = p[0][1], ex = p[1][0] - ax, ey = p[1][1] - ay, fx = p[2][0] - ax,
                 fy = p[2][1] - ay;
    const double qa = p[0][k], qb = p[1][k] - qa, qc = p[2][k] - qa;
    const double gx = (qb * fy - qc * ey) / area, gy = (qc * ex - qb * fx) / area;
    const double c00 = qa + gx * (bx0 - ax) + gy * (by0 - ay), c10 = qa + gx * (bx1 - ax) + gy * (by0 - ay);
    const double c01 = qa + gx * (bx0 - ax) + gy * (by1 - ay), c11 = qa + gx * (bx1 - ax) + gy * (by1 - ay);
    const double step = __builtin_fabs(gx) + __builtin_fabs(gy);
    const double vlo = malum_vblur_min3(p[0][k], p[1][k], p[2][k]) - step;
    const double vhi = malum_vblur_max3(p[0][k], p[1][k], p[2][k]) + step;
    const double clo = malum_vblur_min3(c00, c10, malum_vblur_min3(c01, c11, c11));
    const double chi = malum_vblur_max3(c00, c10, malum_vblur_max3(c01, c11, c11));
    double l = clo > vlo ? clo : vlo, h = chi < vhi ? chi : vhi;
    if (l > h) {
        l = vlo;
        h = vhi;
    }
    // cond bounds |gx| + |gy| and the rounding of the gradients' numerators;
    // shape bounds the relative rounding of the area they are divided by.
    const double shape = (__builtin_fabs(ex * fy) + __builtin_fabs(fx * ey)) / __builtin_fabs(area);
    const double cond = (__builtin_fabs(qb) * (__builtin_fabs(fx) + __builtin_fabs(fy)) +
                         __builtin_fabs(qc) * (__builtin_fabs(ex) + __builtin_fabs(ey))) /
                        __builtin_fabs(area) * (1.0 + shape);
    const double reach = (__builtin_fabs(bx0 - ax) > __builtin_fabs(bx1 - ax) ? __builtin_fabs(bx0 - ax)
                                                                              : __builtin_fabs(bx1 - ax)) +
                         (__builtin_fabs(by0 - ay) > __builtin_fabs(by1 - ay) ? __builtin_fabs(by0 - ay)
                                                                              : __builtin_fabs(by1 - ay)) +
                         1.0;
    double mag = __builtin_fabs(l) > __builtin_fabs(h) ? __builtin_fabs(l) : __builtin_fabs(h);
    if (__builtin_fabs(qa) > mag) mag = __builtin_fabs(qa);
    const double steps = bx1 - bx0 + 4.0;
    const double err =
        (double)FLT_EPSILON * (16.0 * (__builtin_fabs(qa) + cond * reach) + steps * (mag + cond));
    *lo = l - err;
    *hi = h + err;
}

// vertices: x, y, u0, v0 as the first four floats of each, `stride` floats
// apart (RvVert). ok: per-vertex validity (triangles with an invalid vertex
// are skipped by both rasterisers) or NULL. list: triangle list, else every
// three consecutive vertices (a superset of a strip's and a list's
// triangles). Clip: the draw's pixel rectangle [x0, x1) x [y0, y1).
// vb: VariableBlurUniforms (max_blur, noise, divide, offset, ..., fill_radius,
// fill darken / lighten / normal). Falls back to the whole table for anything
// it cannot bound (non-finite input, triangles under one pixel in area).
static inline MalumSatWindow malum_vblur_sat_window(const float *vertices, size_t stride, const uint8_t *ok,
                                                    size_t count, int list, int clip_x0, int clip_y0,
                                                    int clip_x1, int clip_y1, int w, int h, int normalized,
                                                    const float vb[13]) {
    const MalumSatWindow full = {0, 0, w, h}, none = {0, 0, -1, -1};
    if (w <= 0 || h <= 0) return full;
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return none;
    for (int k = 0; k < 13; ++k)
        if (!__builtin_isfinite(vb[k])) return full;
    // The widest box any lookup uses: radius max_blur * sat(mask) <= max(max_blur, 0), and fill_radius when
    // the fill terms are on.
    double half = malum_vblur_half_width(vb[0] > 0.0f ? vb[0] : 0.0f);
    if (vb[9] > 0.0f || vb[10] > 0.0f || vb[11] > 0.0f) {
        const double fill = malum_vblur_half_width(vb[8]);
        if (fill > half) half = fill;
    }
    // divide == 2 also reads B(tc0 + (0, offset)).
    const double shift = vb[2] == 2.0f ? (double)vb[3] : 0.0;
    double ulo = 1e300, uhi = -1e300, vlo = 1e300, vhi = -1e300;
    const size_t tris = list ? count / 3 : (count >= 3 ? count - 2 : 0);
    for (size_t t = 0; t < tris; ++t) {
        const size_t i0 = list ? 3 * t : t;
        if (ok && (!ok[i0] || !ok[i0 + 1] || !ok[i0 + 2])) continue;
        const float *p[3] = {vertices + i0 * stride, vertices + (i0 + 1) * stride,
                             vertices + (i0 + 2) * stride};
        for (int i = 0; i < 3; ++i)
            for (int c = 0; c < 4; ++c)
                if (!__builtin_isfinite(p[i][c])) return full;
        // Two vertices in one place: no area for either rasteriser, nothing drawn.
        if ((p[0][0] == p[1][0] && p[0][1] == p[1][1]) || (p[1][0] == p[2][0] && p[1][1] == p[2][1]) ||
            (p[0][0] == p[2][0] && p[0][1] == p[2][1]))
            continue;
        const double ax = p[0][0], ay = p[0][1];
        const double area =
            ((double)p[1][0] - ax) * ((double)p[2][1] - ay) - ((double)p[2][0] - ax) * ((double)p[1][1] - ay);
        if (!(__builtin_fabs(area) >= 1.0)) return full;
        double bx0 = malum_vblur_min3(p[0][0], p[1][0], p[2][0]) - 1.0;
        double by0 = malum_vblur_min3(p[0][1], p[1][1], p[2][1]) - 1.0;
        double bx1 = malum_vblur_max3(p[0][0], p[1][0], p[2][0]) + 1.0;
        double by1 = malum_vblur_max3(p[0][1], p[1][1], p[2][1]) + 1.0;
        if (bx0 < clip_x0) bx0 = clip_x0;
        if (by0 < clip_y0) by0 = clip_y0;
        if (bx1 > clip_x1) bx1 = clip_x1;
        if (by1 > clip_y1) by1 = clip_y1;
        if (bx0 > bx1 || by0 > by1) continue;
        double lo, hi;
        malum_vblur_texcoord_range(p, 2, bx0, by0, bx1, by1, area, &lo, &hi);
        if (lo < ulo) ulo = lo;
        if (hi > uhi) uhi = hi;
        malum_vblur_texcoord_range(p, 3, bx0, by0, bx1, by1, area, &lo, &hi);
        const double slo = lo + shift, shi = hi + shift;
        if (lo < vlo) vlo = lo;
        if (hi > vhi) vhi = hi;
        if (slo < vlo) vlo = slo;
        if (shi > vhi) vhi = shi;
    }
    if (ulo > uhi || vlo > vhi) return none;
    if (vlo != vhi && shift != 0.0) {
        // the float add of the offset
        const double m =
            (__builtin_fabs(vlo) > __builtin_fabs(vhi) ? __builtin_fabs(vlo) : __builtin_fabs(vhi)) +
            __builtin_fabs(shift);
        vlo -= (double)FLT_EPSILON * m;
        vhi += (double)FLT_EPSILON * m;
    }
    // Texel space. A box at x reads columns floor(x - hw + 0.5) and floor(x + hw - 0.5) + 1 (at least the
    // first plus one), clamped to [0, w - 1] before the + 1. One more texel covers the float scaling and
    // the V3D's own rounding.
    const double sx = normalized ? (double)w : 1.0, sy = normalized ? (double)h : 1.0;
    const double slack = half + 1.0;
    const double xl = ulo * sx, xh = uhi * sx, yl = vlo * sy, yh = vhi * sy;
    const double xe = (double)FLT_EPSILON *
                      (__builtin_fabs(xl) > __builtin_fabs(xh) ? __builtin_fabs(xl) : __builtin_fabs(xh));
    const double ye = (double)FLT_EPSILON *
                      (__builtin_fabs(yl) > __builtin_fabs(yh) ? __builtin_fabs(yl) : __builtin_fabs(yh));
    MalumSatWindow r;
    r.x0 = malum_vblur_cell(__builtin_floor(xl - slack - xe), w - 1);
    r.x1 = malum_vblur_cell(__builtin_ceil(xh + slack + xe), w - 1) + 1;
    r.y0 = malum_vblur_cell(__builtin_floor(yl - slack - ye), h - 1);
    r.y1 = malum_vblur_cell(__builtin_ceil(yh + slack + ye), h - 1) + 1;
    return r;
}
