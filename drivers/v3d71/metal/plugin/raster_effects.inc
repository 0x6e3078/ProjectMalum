/* CPU rasteriser: QuartzCore's distance fields and blurs.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* ---- Signed distance fields (float path) -------------------------------------------------------
 * QuartzCore draws Liquid Glass shapes as SDFs: a pass writes (distance, normal.x, normal.y, 1) as
 * raw floats into an RGBA16Float texture ("Xhfcu" = unclamped float output), several shapes merged
 * with the smooth union blend ("Bdfu"); a later pass turns the SDF into rim highlights ("Tdkf").
 * Distances are in texcoord units (QuartzCore passes pixel-sized texcoords), negative inside. */

/* Rectangle half extents and normal roundness in A0, normal transform in A1.
 * Output (distance, transformed normal.xy, 1). */
static void rv_sdf_image(float u, float v, const float *A, float o[4]) {
    float ax = u < 0.0f ? -u : u, ay = v < 0.0f ? -v : v;
    float sx = u >= 0.0f ? 1.0f : -1.0f, sy = v >= 0.0f ? 1.0f : -1.0f;
    float r[3];
    float qx = ax - A[0], qy = ay - A[1];
    r[0] = qx > qy ? qx : qy;
    r[1] = qx > qy ? 1.0f : 0.0f;
    r[2] = qx > qy ? 0.0f : 1.0f;
    float n1x = r[1] * sx, n1y = r[2] * sy;
    float n2x = u, n2y = A[1] != 0.0f ? A[0] * v / A[1] : v;
    float l2 = n2x * n2x + n2y * n2y;
    if (l2 > 0.0f) {
        l2 = 1.0f / __builtin_sqrtf(l2);
        n2x *= l2;
        n2y *= l2;
    }
    float nx = n1x + (n2x - n1x) * A[3], ny = n1y + (n2y - n1y) * A[3];
    float ln = nx * nx + ny * ny;
    if (ln > 0.0f) {
        ln = 1.0f / __builtin_sqrtf(ln);
        nx *= ln;
        ny *= ln;
    }
    o[0] = r[0];
    o[1] = A[4] * nx + A[5] * ny;
    o[2] = A[6] * nx + A[7] * ny;
    o[3] = 1.0f;
}

static float rv_rect_field(float u, float v) {
    return __builtin_fmaxf(__builtin_fabsf(u), __builtin_fabsf(v)) - 1.0f;
}

/* UberShader::sdf_rim(field d, colour, w = union.x, soft = union.y != 0): coverage of the band 0 <= d <= w,
 * anti-aliased with fw = fwidth(d); soft rims fade across the band with the erf polynomial of
 * rv_rr_gaussian. Returns the coverage that multiplies the (premultiplied) colour. */
static float rv_sdf_rim(float d, float fw, float w, int soft) {
    if (fw < 1e-4f) fw = 1e-4f;
    float a = rv_satf((w - d) / fw + 0.5f) * rv_satf(d / fw + 0.5f);
    if (soft) {
        float t = w != 0.0f ? rv_satf((d - fw * 0.25f) / w) : 0.0f;
        float e = rv_satf(t * 0.5f + 0.5f) * 4.0f - 2.0f, e2 = e * e;
        float q = ((0.0029545f * e2 - 0.0344543f) * e2 + 0.1682129f) * e2 - 0.5605469f;
        a = a * 2.0f * (q * e + 0.5f);
    }
    return a < 0.0f ? 0.0f : (a > 1.0f ? 1.0f : a);
}

/* ShaderUtils::sdf_union(src, dst, k): smooth minimum of two SDF samples (an empty dst, a == 0, counts
 * as "far away"); the blend used by "Bdfu" when several shapes share one SDF texture. */
static void rv_sdf_union(const float *s, const float *d0, float k, float o[4]) {
    float d[4] = {d0[0], d0[1], d0[2], d0[3]};
    if (d[3] == 0.0f) {
        d[0] = 10000.0f;
        d[1] = 0.0f;
        d[2] = 0.0f;
    }
    float kk = rv_satf(0.5f - 0.5f * (s[1] * d[1] + s[2] * d[2])) * k;
    float h = kk > 0.0f ? rv_satf((d[0] - s[0]) * 0.5f / kk + 0.5f) : (s[0] < d[0] ? 1.0f : 0.0f);
    o[0] = d[0] + (s[0] - d[0]) * h - kk * h * (1.0f - h);
    o[1] = d[1] + (s[1] - d[1]) * h;
    o[2] = d[2] + (s[2] - d[2]) * h;
    o[3] = 1.0f;
}

/* One band of sdf_diffuse_kf_highlight: a rim of width W at depth L (inside distance, anti-aliased with
 * fw), lit where the surface normal faces the light: sat((lit - T) / (1 - T)). soft selects a linear
 * fall-off across the band (1) or a hard band (0). */
static inline float rv_dkf_band(float L, float fw, float W, float lit, float T, float soft) {
    float t = W != 0.0f ? rv_satf(L / W) : 1.0f;
    float f = (t < 1.0f ? 1.0f : 0.0f);
    f = f + ((1.0f - t) - f) * soft;
    float aa = rv_satf(L / fw + 0.5f) * f * rv_satf((W - L) / fw + 0.5f);
    float den = 1.0f - T;
    if (den < 1e-4f) den = 1e-4f;
    return aa * rv_satf((lit - T) / den);
}

/* UberShader::sdf_diffuse_kf_highlight (texture function 68, "dkf"): key-light + fill-light rim
 * highlights of a glass shape. sdf = (distance, normal.xy); U = Uniform union @208 as half4[7]:
 *   U0 = (W0, T0, k0, light.x)  U1 = (light.y, W1, T1, k1)  U2 = (-, -, soft, offset)
 *   U3 = (W2, T2, k2, W3)       U4 = (T3, k3, normalScale, -) U5 = key colour  U6 = fill colour
 * L = (-distance - offset) * (U4.z ? 1/|n| : 1); lit = dot(light, n/|n|).
 * Bands 0/2 face the light, 1/3 face away; each band value h is shaped h / (1 + k - k h).
 * Returns 0 (discard) when no band contributes or L < -5. Output premultiplied colour:
 *   (g0 + g2) * U5 + (g1 + g3) * U6. */
static int rv_dkf(const float *U, const float *sdf, float fwScale, float o[4]) {
    float nx = sdf[1], ny = sdf[2];
    float nl = __builtin_sqrtf(nx * nx + ny * ny);
    float inv = nl > 1e-6f ? 1.0f / nl : 0.0f;
    float L = (-sdf[0] - U[11]) * (U[18] != 0.0f ? inv : 1.0f);
    float lit = U[3] * nx * inv + U[4] * ny * inv;
    float fw = fwScale * (U[18] != 0.0f ? inv : 1.0f);
    if (fw < 1e-4f) fw = 1e-4f;
    float h0 = rv_dkf_band(L, fw, U[0], lit, U[1], U[10]);
    float h1 = rv_dkf_band(L, fw, U[5], -lit, U[6], U[10]);
    float h2 = rv_dkf_band(L, fw, U[12], lit, U[13], 1.0f);
    float h3 = rv_dkf_band(L, fw, U[15], -lit, U[16], 1.0f);
    if (h0 + h1 + h2 + h3 < 1e-4f || L < -5.0f) return 0;
#define RV_DKF_G(h, k)                                                                                       \
    ({                                                                                                       \
        float _d = 1.0f + (k) - (k) * (h);                                                                   \
        (h) / (_d > 1e-4f ? _d : 1e-4f);                                                                     \
    })
    float gk = RV_DKF_G(h0, U[2]) + RV_DKF_G(h2, U[14]);
    float gf = RV_DKF_G(h1, U[7]) + RV_DKF_G(h3, U[17]);
#undef RV_DKF_G
    for (int c = 0; c < 4; ++c)
        o[c] = gk * U[20 + c] + gf * U[24 + c];
    return 1;
}

static void rv_sample_h4(const RvTex *T, float u, float v, float o[4]);
static inline uint32_t rv_sample(const RvTex *t, float u, float v);
/* Stage-0 SDF sample for the float path: analytic rectangle SDF, a raw RGBA16Float SDF texture,
 * or a texture-encoded SDF decoded with Uniform.image_arg[0] (dfr: from rgb, dfa: distance from alpha). */
static void rv_sdf_sample(const RvRaster *R, float u, float v, float sd[4]) {
    if (R->qcIn0 == RV_IN_RSD) {
        rv_sdf_image(u, v, R->stArg[0], sd);
        return;
    }
    float t[4];
    if (R->t0.pf == 115u || R->t0.pf == 113u || R->t0.pf == 114u)
        rv_sample_h4(&R->t0, u, v, t);
    else {
        uint32_t p = rv_sample(&R->t0, u, v);
        t[0] = (float)((p >> 16) & 255u) * (1.0f / 255.0f);
        t[1] = (float)((p >> 8) & 255u) * (1.0f / 255.0f);
        t[2] = (float)(p & 255u) * (1.0f / 255.0f);
        t[3] = (float)(p >> 24) * (1.0f / 255.0f);
    }
    const float *A = R->stArg[0];
    if (R->qcIn0 == RV_IN_DFR) {
        sd[0] = A[0] * t[0] + A[1];
        sd[1] = A[2] * t[1] + A[3];
        sd[2] = A[2] * t[2] + A[3];
        sd[3] = 1.0f;
    } else if (R->qcIn0 == RV_IN_DFA) {
        sd[0] = A[0] * t[3] + A[1];
        sd[1] = t[1];
        sd[2] = t[2];
        sd[3] = 1.0f;
    } else {
        sd[0] = t[0];
        sd[1] = t[1];
        sd[2] = t[2];
        sd[3] = t[3];
    }
}

/* Bilinear fetch of an RGBA16Float texel quad as raw floats (SDF textures). */
static void rv_sample_h4(const RvTex *T, float u, float v, float o[4]) {
    o[0] = o[1] = o[2] = o[3] = 0.0f;
    if (!T->base || (T->pf != 115u && T->pf != 113u && T->pf != 114u) || T->w <= 0 || T->h <= 0) return;
    float s = (T->normalized ? u * (float)T->w : u) - 0.5f, t = (T->normalized ? v * (float)T->h : v) - 0.5f;
    int x0 = (int)rv_floorf(s), y0 = (int)rv_floorf(t);
    float fx = s - (float)x0, fy = t - (float)y0;
    if (!T->linear) {
        fx = fy = 0.0f;
        x0 = (int)rv_floorf(s + 0.5f);
        y0 = (int)rv_floorf(t + 0.5f);
    }
    for (int j = 0; j < 2; ++j)
        for (int i = 0; i < 2; ++i) {
            float w = (i ? fx : 1.0f - fx) * (j ? fy : 1.0f - fy);
            if (w == 0.0f) continue;
            int x = x0 + i, y = y0 + j;
            x = x < 0 ? 0 : (x >= T->w ? T->w - 1 : x);
            y = y < 0 ? 0 : (y >= T->h ? T->h - 1 : y);
            size_t off = (size_t)y * T->pitch + (size_t)x * 8u;
            if (off + 8u > T->len) continue;
            const uint16_t *p = (const uint16_t *)(T->base + off);
            for (int c = 0; c < 4; ++c)
                o[c] += w * rv_half_to_float(p[c]);
        }
}

static inline uint16_t rv_float_to_half(float f) {
    union {
        float f;
        uint32_t u;
    } x = {f};
    uint32_t sign = (x.u >> 16) & 0x8000u;
    int32_t e = (int32_t)((x.u >> 23) & 0xffu) - 112;
    uint32_t m = x.u & 0x7fffffu;
    if (((x.u >> 23) & 0xffu) == 0xffu) return (uint16_t)(sign | 0x7c00u | (m ? 0x200u : 0u));
    if (e <= 0) {
        if (e < -10) return (uint16_t)sign;
        m |= 0x800000u;
        uint32_t sh = (uint32_t)(14 - e);
        uint32_t hm = (m + (1u << (sh - 1))) >> sh;
        return (uint16_t)(sign | hm);
    }
    if (e >= 31) return (uint16_t)(sign | 0x7bffu); /* clamp to max finite */
    uint32_t h = sign | ((uint32_t)e << 10) | (m >> 13);
    if (m & 0x1000u) h += 1u; /* round */
    return (uint16_t)h;
}

static inline uint32_t rv_pack_premul(const float *c) {
    uint32_t a = (uint32_t)(rv_satf(c[3]) * 255.0f + 0.5f);
    uint32_t r = (uint32_t)(rv_satf(c[0]) * 255.0f + 0.5f), g = (uint32_t)(rv_satf(c[1]) * 255.0f + 0.5f);
    uint32_t b = (uint32_t)(rv_satf(c[2]) * 255.0f + 0.5f);
    if (r > a) r = a;
    if (g > a) g = a;
    if (b > a) b = a;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

/* ---- variable_blur_frag (material blur) -----------------------------------------------------------
 * QuartzCore keeps the captured backdrop in a mipmapped texture and samples it with a bicubic B-spline
 * at LOD log2(r') (r' = r < 2 ? r / 2 + 1 : r), r = max_blur * mask. Our textures have one level, so the
 * mip sample is modelled as a box average of half-width 1.5 r' texels (about the same variance), read
 * from a summed-area table of level 0. Per pixel (IR of variable_blur_frag_lph):
 *   m = sat(fill ? mask.rg : mask.aa);  r = max_blur * m.x;  c = B(tc0, r)
 *   divide == 2: c /= max(B(tc0 + (0, offset), r).a, 0.001);  divide == 1: c = (c.rgb / max(c.a, .001), 1)
 *   fill: f = B(tc0, fill_radius); u = c.rgb / c.a; lo = min(u, f), hi = max(u, f);
 *         x = lo * darken * m.y + hi * lighten * m.y + (1 - (darken + lighten) * m.y) * u;
 *         c.rgb = mix(x, f, normal * m.y) * c.a
 *   c *= sat(fade_mul * r + fade_add);  c.rgb *= edr_scale       (the dither noise is not reproduced) */

/* The table's storage outlives the draw: a full-screen source needs (1921 x 1081) RGBA floats, 33 MB, and a
 * fresh allocation per draw cost a page fault and a zero fill per 16 KB. One buffer is kept and only grows.
 * A draw takes it with an atomic exchange, so a draw on another thread at the same time finds the slot
 * empty and allocates its own; of the two, the larger is kept when they come back. Cells a draw does not
 * fill keep earlier contents (zero when first allocated) and are never read (malum_vblur_sat_window). */
typedef struct RvSatBuf {
    size_t cap; /* bytes of data */
    size_t pad; /* keeps data 16-byte aligned */
    float data[];
} RvSatBuf;
static RvSatBuf *gRvSatCache;

static RvSatBuf *rv_sat_take(size_t bytes) {
    RvSatBuf *b = __atomic_exchange_n(&gRvSatCache, NULL, __ATOMIC_ACQUIRE);
    if (b && b->cap >= bytes) return b;
    free(b);
    b = (RvSatBuf *)calloc(1, sizeof(RvSatBuf) + bytes);
    if (b) b->cap = bytes;
    return b;
}

static void rv_sat_release(RvRaster *R) {
    RvSatBuf *b = R->satBuf;
    R->satBuf = NULL;
    R->sat = NULL;
    if (!b) return;
    RvSatBuf *old = __atomic_exchange_n(&gRvSatCache, b, __ATOMIC_ACQ_REL);
    /* this thread owns old now; put it back instead if it is the larger one */
    if (old && old->cap > b->cap) old = __atomic_exchange_n(&gRvSatCache, old, __ATOMIC_ACQ_REL);
    free(old);
}

static uint32_t gRvSatMisses; /* rv_vblur_box reads outside the filled window (must stay 0) */
static void rv_vblur_box(const RvRaster *R, float u, float v, float r, float o[4]) {
    o[0] = o[1] = o[2] = o[3] = 0.0f;
    if (!R->sat) return;
    int W = R->satW, H = R->satH;
    float x = R->t0.normalized ? u * (float)W : u, y = R->t0.normalized ? v * (float)H : v;
    float hw = malum_vblur_half_width(r);
    int x0 = (int)__builtin_floorf(x - hw + 0.5f), x1 = (int)__builtin_floorf(x + hw - 0.5f);
    int y0 = (int)__builtin_floorf(y - hw + 0.5f), y1 = (int)__builtin_floorf(y + hw - 0.5f);
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    x0 = x0 < 0 ? 0 : (x0 >= W ? W - 1 : x0);
    x1 = x1 < 0 ? 0 : (x1 >= W ? W - 1 : x1);
    y0 = y0 < 0 ? 0 : (y0 >= H ? H - 1 : y0);
    y1 = y1 < 0 ? 0 : (y1 >= H ? H - 1 : y1);
    if (x0 < R->satX0 || x1 + 1 > R->satX1 || y0 < R->satY0 || y1 + 1 > R->satY1)
        __atomic_fetch_add(&gRvSatMisses, 1u, __ATOMIC_RELAXED);
    size_t pw = (size_t)W + 1;
    const float *a = R->sat + ((size_t)y0 * pw + (size_t)x0) * 4,
                *b = R->sat + ((size_t)y0 * pw + (size_t)x1 + 1) * 4;
    const float *c = R->sat + ((size_t)(y1 + 1) * pw + (size_t)x0) * 4,
                *d = R->sat + ((size_t)(y1 + 1) * pw + (size_t)x1 + 1) * 4;
    float inv = 1.0f / (float)((x1 - x0 + 1) * (y1 - y0 + 1));
    for (int k = 0; k < 4; ++k)
        o[k] = (d[k] - b[k] - c[k] + a[k]) * inv;
}
static uint32_t rv_vblur_pixel(const RvRaster *R, float u0, float v0, float u1, float v1) {
    const float *U = R->vb;
    int fill = U[9] > 0.0f || U[10] > 0.0f || U[11] > 0.0f;
    float mx = 1.0f, my = 1.0f;
    if (R->hasT1) {
        uint32_t m = rv_sample(&R->t1, u1, v1);
        float mr = (float)((m >> 16) & 255u) * (1.0f / 255.0f),
              mg = (float)((m >> 8) & 255u) * (1.0f / 255.0f);
        float ma = (float)(m >> 24) * (1.0f / 255.0f);
        mx = fill ? mr : ma;
        my = fill ? mg : ma;
    }
    float r = U[0] * rv_satf(mx), wy = rv_satf(my);
    float c[4];
    rv_vblur_box(R, u0, v0, r, c);
    if (U[2] == 2.0f) {
        float n[4];
        rv_vblur_box(R, u0, v0 + U[3], r, n);
        float k = 1.0f / (n[3] > 0.001f ? n[3] : 0.001f);
        for (int i = 0; i < 4; ++i)
            c[i] *= k;
    } else if (U[2] == 1.0f) {
        float k = 1.0f / (c[3] > 0.001f ? c[3] : 0.001f);
        c[0] *= k;
        c[1] *= k;
        c[2] *= k;
        c[3] = 1.0f;
    }
    if (fill) {
        float f[4];
        rv_vblur_box(R, u0, v0, U[8], f);
        // The wider fill window has its own coverage. Compare straight
        // colors, then restore only the main window's opacity.
        const float coverage = f[3] > 1e-4f ? f[3] : 1e-4f;
        for (int i = 0; i < 3; ++i)
            f[i] /= coverage;
        float ia = 1.0f / (c[3] > 1e-4f ? c[3] : 1e-4f);
        float dk = U[9] * wy, lt = U[10] * wy, nm = U[11] * wy;
        for (int i = 0; i < 3; ++i) {
            float un = c[i] * ia, lo = un < f[i] ? un : f[i], hi = un < f[i] ? f[i] : un;
            float x = lo * dk + hi * lt + (1.0f - (dk + lt)) * un;
            x = x + (f[i] - x) * rv_satf(nm);
            c[i] = x * c[3];
        }
    }
    float fade = rv_satf(U[6] * r + U[7]);
    float e = R->vbEdr;
    return rv_pack_f4(c[2] * fade * e, c[1] * fade * e, c[0] * fade * e, c[3] * fade);
}

/* downsample_{4,6,8}_frag_lph / single_pass_blur_3_lph: multi-tap bilinear weighted average
 * (normalized tc0 + off[k]), optional divide-by-alpha (single_pass_blur_3), then rgb *= edr_scale. */
static uint32_t rv_blur_pixel(const RvRaster *R, float u0, float v0) {
    float c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int taps = R->blurTaps;
    if (taps > 8) taps = 8;
    int isH4 = (R->t0.pf == 115u || R->t0.pf == 113u || R->t0.pf == 114u);
    const int nsg = R->blurSym == 2 ? 4 : R->blurSym == 1 ? 2 : 1;
    for (int k = 0; k < taps * nsg; ++k) {
        const int tk = k / nsg, sg = k % nsg;
        float w = R->blurUniformW ? R->blurW[0] : R->blurW[tk];
        if (w == 0.0f) continue;
        /* sign pattern of the mirrored taps: sym 1 -> (+,+), (-,-); sym 2 -> (+,+), (+,-), (-,+), (-,-) */
        float sx = (R->blurSym == 1 ? sg == 1 : sg >= 2) ? -1.0f : 1.0f;
        float sy = (R->blurSym == 1 ? sg == 1 : (sg & 1)) ? -1.0f : 1.0f;
        float su = u0 + sx * R->blurOff[2 * tk], sv = v0 + sy * R->blurOff[2 * tk + 1];
        if (isH4) {
            float t[4];
            rv_sample_h4(&R->t0, su, sv, t);
            for (int ch = 0; ch < 4; ++ch)
                c[ch] += w * t[ch];
        } else {
            uint32_t p = rv_sample(&R->t0, su, sv);
            c[0] += w * ((float)((p >> 16) & 255u) * (1.0f / 255.0f));
            c[1] += w * ((float)((p >> 8) & 255u) * (1.0f / 255.0f));
            c[2] += w * ((float)(p & 255u) * (1.0f / 255.0f));
            c[3] += w * ((float)(p >> 24) * (1.0f / 255.0f));
        }
    }
    if (R->blurDivA) {
        float inv = 1.0f / (c[3] > 0.001f ? c[3] : 0.001f);
        for (int ch = 0; ch < 4; ++ch)
            c[ch] *= inv;
    }
    float e = R->blurEdr;
    return rv_pack_f4(c[2] * e, c[1] * e, c[0] * e, c[3]);
}

/* UberShader::rr_gaussian_image (image function 14, "rrg"): coverage of a Gaussian-blurred rounded
 * rect, evaluated analytically. p = texcoord (shape space, 1 = edge), K = 7 coefficients from
 * Uniform.image_arg[3*stage], [3*stage+1].xyz:
 *   r = |p|, t = sat(min(p)/max(p)), poly = (((K0 t + K1) t + K2) t + K3) t + K4
 *   d = (r - 1 - r t^2 poly) * (K5 + K6 * smoothstep(t))      (signed distance in blur units)
 *   e = 4 * sat(d/4 + 1/2) - 2;  cov = 1/2 + e * P(e^2)        (odd polynomial ~ -erf/2) */
static float rv_rr_gaussian(float x, float y, const float *K) {
    x = x < 0.0f ? -x : x;
    y = y < 0.0f ? -y : y;
    float r = __builtin_sqrtf(x * x + y * y);
    float mn = x < y ? x : y, mx = x < y ? y : x;
    float t = mx > 1e-12f ? mn / mx : 0.0f;
    t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
    float t2 = t * t;
    float poly = (((K[0] * t + K[1]) * t + K[2]) * t + K[3]) * t + K[4];
    float d = (r - 1.0f - r * t2 * poly) * ((3.0f - 2.0f * t) * t2 * K[6] + K[5]);
    float h = d * 0.25f + 0.5f;
    h = h < 0.0f ? 0.0f : (h > 1.0f ? 1.0f : h);
    float e = h * 4.0f - 2.0f, e2 = e * e;
    float q = ((0.0029545f * e2 - 0.0344543f) * e2 + 0.1682129f) * e2 - 0.5605469f;
    float c = q * e + 0.5f;
    return c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
}

/* The green channel of BGRA sample c; rv_texel puts the second channel of RG8 (30, 31) in alpha. */
static inline uint32_t rv_second(const RvTex *t, uint32_t c) {
    return (t->pf == 30u || t->pf == 31u ? c >> 24 : c >> 8) & 0xffu;
}
static inline uint32_t rv_qc_input(const RvRaster *R, int in, const RvTex *t, int hasT, float u, float v,
                                   float pu, float pv, int stage, uint32_t dpx) {
    switch (in) {
    case RV_IN_DST:
        return dpx;
    case RV_IN_ZERO:
        return 0u;
    case RV_IN_RRG:
        return rv_cov_bgra(rv_rr_gaussian(u, v, R->stArg[stage & 1]));
    case RV_IN_REF:
        return rv_cov_bgra(rv_satf(
            0.5f - rv_rect_field(u, v) / (pu > pv ? (pu > 1e-4f ? pu : 1e-4f) : (pv > 1e-4f ? pv : 1e-4f))));
    case RV_IN_DFR:
    case RV_IN_DFA:
        return t && hasT ? rv_sample(t, u, v) : 0u;
    case RV_IN_RSD: {
        float o[4];
        rv_sdf_image(u, v, R->stArg[stage & 1], o);
        return rv_cov_bgra(rv_satf(0.5f - o[0]));
    }
    case RV_IN_RRRG: {
        /* two-channel (luminance, alpha) texture: .rrrg */
        uint32_t c = hasT ? rv_sample(t, u, v) : 0xffffffffu;
        uint32_t r = (c >> 16) & 0xffu, g = hasT ? rv_second(t, c) : 255u;
        return (g << 24) | (r << 16) | (r << 8) | r;
    }
    case RV_IN_SRC:
        return hasT ? rv_sample(t, u, v) : 0xffffffffu;
    case RV_IN_XRG: {
        uint32_t c = hasT ? rv_sample(t, u, v) : 0xffffffffu;
        return c | 0xff000000u;
    }
    case RV_IN_SAR: {
        uint32_t c = hasT ? rv_sample(t, u, v) : 0xffffffffu;
        return (c << 24) | ((hasT ? rv_second(t, c) : 255u) << 16) | ((c >> 8) & 0xff00u) | (c >> 24);
    }
    case RV_IN_ARA:
    case RV_IN_ARX: {
        uint32_t c = hasT ? rv_sample(t, u, v) : 0xffffffffu;
        uint32_t a = in == RV_IN_ARX ? 0xff000000u : (c << 8) & 0xff000000u;
        return a | ((c >> 8) & 0xff0000u) | ((c & 0xffu) << 8) | (hasT ? rv_second(t, c) : 255u);
    }
    case RV_IN_SXR: {
        uint32_t c = hasT ? rv_sample(t, u, v) : 0xffffffffu;
        return 0xff000000u | ((hasT ? rv_second(t, c) : 255u) << 16) | ((c >> 8) & 0xff00u) | (c >> 24);
    }
    case RV_IN_ALP: {
        uint32_t a = hasT ? (rv_sample(t, u, v) >> 24) : 255u;
        return (a << 24) | (a << 16) | (a << 8) | a;
    }
    case RV_IN_RED: {
        uint32_t r = hasT ? ((rv_sample(t, u, v) >> 16) & 0xffu) : 255u;
        return (r << 24) | (r << 16) | (r << 8) | r;
    }
    case RV_IN_GRN: {
        uint32_t g = hasT ? rv_second(t, rv_sample(t, u, v)) : 255u;
        return (g << 24) | (g << 16) | (g << 8) | g;
    }
    case RV_IN_BLU: {
        uint32_t b = hasT ? (rv_sample(t, u, v) & 0xffu) : 255u;
        return (b << 24) | (b << 16) | (b << 8) | b;
    }
    case RV_IN_INV: {
        uint32_t c = hasT ? rv_sample(t, u, v) : 0xffffffffu;
        return ~c;
    }
    case RV_IN_AAA1: {
        uint32_t a = hasT ? (rv_sample(t, u, v) >> 24) : 255u;
        return 0xff000000u | (a << 16) | (a << 8) | a;
    }
    case RV_IN_RRR1: {
        uint32_t r = hasT ? ((rv_sample(t, u, v) >> 16) & 0xffu) : 255u;
        return 0xff000000u | (r << 16) | (r << 8) | r;
    }
    case RV_IN_CIR: {
        float r = __builtin_sqrtf(u * u + v * v);
        float p = 0.5f * (pu + pv);
        return rv_cov_bgra(rv_edge_cov(1.0f - r, p));
    }
    case RV_IN_SQR: {
        float au = u < 0.0f ? -u : u, av = v < 0.0f ? -v : v;
        return rv_cov_bgra(rv_edge_cov(1.0f - au, pu) * rv_edge_cov(1.0f - av, pv));
    }
    case RV_IN_BLK:
        return 0xff000000u;
    default:
        return 0xffffffffu;
    }
}

/* Keep half-float masks and extended colours out of the byte raster path. */
static void fragment_input(const RvRaster *r, int slot, float u, float v, float pu, float pv,
                           const __fp16 dst[4], float out[4]) {
    const RvTex *t = slot ? &r->t1 : &r->t0;
    int present = slot ? r->hasT1 : r->hasT0;
    int input = slot ? r->qcIn1 : r->qcIn0;
    if (input == RV_IN_DST) {
        for (int i = 0; i < 4; ++i)
            out[i] = dst[i];
    } else if (present && t->pf == 115u && (input == RV_IN_SRC || input == RV_IN_ALP)) {
        rv_sample_h4(t, u, v, out);
        if (input != RV_IN_SRC) out[0] = out[1] = out[2] = out[3];
    } else {
        uint32_t c = rv_qc_input(r, input, t, present, u, v, pu, pv, slot, 0);
        out[0] = ((c >> 16) & 255) / 255.0f;
        out[1] = ((c >> 8) & 255) / 255.0f;
        out[2] = (c & 255) / 255.0f;
        out[3] = (c >> 24) / 255.0f;
    }
}
