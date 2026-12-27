/* CPU rasteriser: pipeline kinds, vertex and texel fetch, blending.
 * Part of MalumV3DMetal.m, which is compiled as a whole. */
/* =========================================================================
 * Exact CPU execution of WindowServer composition draws (QuartzCore CA::OGL + SkyLight)
 *
 * WindowServer composites every frame with ordinary Metal draws: QuartzCore's
 * fixed_vert_* vertex shaders (float4 position in pixels, float2 texcoord0/1, half4
 * premultiplied colour; float4x4 MVP at vertex buffer 2, optional texture matrix at
 * buffer 3; image at fragment texture 3, mask at texture 4) and SkyLight's Simple*
 * shaders (float2 pos/tex, MVP at vertex buffer 1, image at fragment texture 0).
 * Instead of guessing a destination rectangle per draw, each draw is executed: the
 * vertices are fetched through the pipeline's MTLVertexDescriptor, transformed by the
 * bound MVP and the viewport, and every triangle is rasterised (top-left fill rule,
 * scissor) with the bound texture sampled at the interpolated texcoords, modulated by
 * the vertex colour and blended with the pipeline's real blend state, in draw order.
 * ========================================================================= */

enum {
    RV_VS_UNKNOWN = 0,    /* not understood: legacy heuristic path */
    RV_VS_QC_SPC = 1,     /* QuartzCore fixed_vert_*_spc: stage_in via MTLVertexDescriptor */
    RV_VS_QC_GEN = 2,     /* QuartzCore fixed_vert_*_gen: vertex pulling from buffer 1, config at buffer 0 */
    RV_VS_SL_TEX = 3,     /* SkyLight SimpleVertex & co: attr0 = float2 pos, attr1 = float2 tex */
    RV_VS_SL_COLOR = 4,   /* SkyLight SimpleColorVertex: attr0 = float4 colour, attr1 = float2 pos */
    RV_VS_VD_GENERIC = 5, /* unknown vertex shader but a vertex descriptor: attr0 = position */
    RV_VS_SKIP = 6        /* known shader that draws nothing we can reproduce (stencil/path helpers) */
};
enum {
    RV_FS_SKIP = 0,         /* effect we cannot reproduce (glass, blur, rim, backdrop): draw nothing */
    RV_FS_COLOR = 1,        /* vertex colour */
    RV_FS_TEX = 2,          /* texture0 * vertex colour */
    RV_FS_TEX_ALPHA = 3,    /* texture0.a * vertex colour (A8 glyphs, "_Ialp") */
    RV_FS_TEX_MASK = 4,     /* texture0 * texture1.a * vertex colour ("Tmua") */
    RV_FS_SHADOW_ALPHA = 5, /* (0,0,0,texture0.a) (SkyLight AlphaTextureFragment) */
    RV_FS_GENERIC = 6,      /* QuartzCore generic uber shader: texture0 if a real one is bound, else colour */
    RV_FS_QC = 7,           /* QuartzCore texture stage: op(input0[, input1]) * colour, evaluated per pixel */
    RV_FS_GLASS = 8, /* Liquid Glass fallback: rounded-rect SDF (shape coords in tc0) filled with a tint */
    RV_FS_VBLUR = 9, /* variable_blur_frag: material blur with a per-pixel radius (see rv_vblur_*) */
    RV_FS_BLUR = 10, /* downsample_N_frag_lph / single_pass_blur_3_lph multi-tap blur */
    RV_FS_GLASS_TEX =
        11, /* Liquid Glass with SDF texture (t1) + blurred backdrop (t0), e.g. glass_background_cr_lph */
};
/* QuartzCore texture-stage ops ("T<op>") and inputs ("_I<in>") */
/* RV_OP_PNC "pnc" (14): colour * in0.a * (1 - in1.a)          (window shadow outside the window shape)
 * RV_OP_BDS "bds" (15): mix(in1, dest, in0.a)                   (keep the destination inside the shape)
 * RV_OP_BVC "bvc" (52): vibrant_color_matrix(in0, in1)          (matrix recolours in1, weighted by in0.a)
 * RV_OP_LRP "lrp" (7):  mix(in1, in0, colour.a)
 * RV_OP_ADD "add" (10): in1 + in0 */
enum {
    RV_OP_IMG = 1,
    RV_OP_MUA = 2,
    RV_OP_M1A = 3,
    RV_OP_VCM = 4 /* vibrant colour matrix of the destination */,
    RV_OP_PNC = 5,
    RV_OP_BDS = 6,
    RV_OP_BVC = 7,
    RV_OP_LRP = 8,
    RV_OP_ADD = 9
};
/* UberShader texture functions beyond img/cim/mua/m1a (generic codes: 57, 20, 104) */
enum {
    RV_TF_NONE = 0,
    RV_TF_LUMC = 1 /* luminance_curve ("crv", 57) */,
    RV_TF_CM3 = 2 /* color_matrix_3x3_bias ("c3s", 20) */,
    RV_TF_SDRN = 3 /* sdr_normalize ("sdr", generic 104) */,
    RV_TF_MIX = 4 /* "mpc" (56): mix(in0, in1 or dest, k) per component, k = Uniform union half4 */,
    RV_TF_DKF = 5 /* "dkf" (generic 68): sdf_diffuse_kf_highlight - glass rim highlight from an SDF */,
    RV_TF_GAIN = 6 /* "sdr" (generic 103): rgb *= union.x, alpha unchanged */,
    RV_TF_RIM =
        7 /* "rim" (generic 91): sdf_rim - anti-aliased band 0..w of a distance field, times colour */,
    RV_TF_CMA = 8 /* "cma" (generic 13): vertex colour premultiplied by its alpha (no image) */,
    RV_TF_SPL = 9 /* "spl" (generic 11): vertex colour * in0.a */,
    RV_TF_S1A = 10 /* (generic 12): vertex colour * (1 - in0.a) */,
    RV_TF_CM3NB = 11 /* "c33" (generic 18): color_matrix_3x3 without bias or vertex alpha */,
    RV_TF_CM4 = 13, /* premultiplied RGBA with bias */
    RV_TF_DFF = 12  /* "dff" (generic 60): ShaderUtils::sdf_fill - antialiased SDF solid fill */
};
#include "fragment_blend.h"
#include "fragment_inputs.h"
#include "image_inputs.h"
/* QuartzCore blur/downsample fragment shaders (DownsampleBlurUniforms {float2 off[8]; half4 w[2]} /
 * NarrowBlurUniforms {float2 off[8]; half4 w[2]; half divide_alpha}), tap layouts read from their AIR:
 *   DS4    sum_k w[k] S(uv + off[k]), k < 4
 *   NARROW3  w[0] sum_k S(uv + off[k]), k < 4; optional divide by alpha
 *   DS6    sum_k w[k] (S(uv + off[k]) + S(uv - off[k])), k < 3
 *   DS8    1/16 sum_k S(uv + (+-off[k].x, +-off[k].y)), k < 4 (16 taps, no weights)
 *   DSB2   w[0] S(uv) + sum_k w[k+1] (S(uv + off[k]) + S(uv - off[k])), k < 3
 *   DSB4   w[0] S(uv) + sum_k w[k+1] (S(uv + off[k]) + S(uv - off[k])), k < 6 */
enum { RV_BLUR_DS4 = 0, RV_BLUR_NARROW3, RV_BLUR_DS6, RV_BLUR_DS8, RV_BLUR_DSB2, RV_BLUR_DSB4 };

typedef struct {
    float x, y;           /* window coordinates (pixels, y down) */
    float u0, v0, u1, v1; /* texcoords after the texture matrix */
    float r, g, b, a;     /* premultiplied colour */
} RvVert;

typedef struct {
    const uint8_t *base;
    size_t pitch, len;
    int w, h;
    NSUInteger pf;
    const uint8_t *alpha; /* plane 1 of 2-plane RGB10A8 surfaces */
    size_t alphaPitch, alphaLen;
    int normalized; /* texcoords are 0..1 (else texels) */
    int linear;     /* bilinear filtering */
    int alphaOnly;  /* use only .a, broadcast */
    int mip;        /* MFWS_MIP_*: how smaller levels are used (GPU path only) */
} RvTex;

typedef struct {
    uint8_t *dst;
    size_t dstPitch, dstLen;
    int dstW, dstH;
    NSUInteger dstPf;
    uint8_t *dstAlpha;
    size_t dstAlphaPitch, dstAlphaLen;
    int clipX0, clipY0, clipX1, clipY1;
    int fs;
    int qcOp, qcIn0, qcIn1;
    RvTex t0, t1;
    int hasT0, hasT1;
    int blendOn;
    uint8_t sRGB, dRGB, sA, dA, opRGB, opA, wmask;
    uint8_t plusD;
    float vcm[20], vcmP0, vcmP1;
    int vcmValid;
    int texFn, blendFn, needDst;
    float tfArg[12]; /* RV_TF_* parameters (Uniform union @208, halfs) */
    float bvcm[20], bvcmP0, bvcmP1;
    int bvcmValid; /* RV_BF_VCM matrix (Uniform blend_arg @96, halfs) */
    float hk[28];  /* Uniform union @208 as half4[7] (RV_TF_DKF parameters) */
    int tfArgOk;   /* tfArg came from the uniform (else a per-function identity) */
    float sdfK;    /* Uniform blend_arg[0].x (RV_BF_SDFU smoothing width) */
    int sdfPath;   /* 1 = float SDF path: stage 0 yields (distance, nx, ny, 1) in float */
    int floatOut;  /* SDF path writes raw half4 values into an RGBA16Float target ("Xhfcu") */
    int hdr;       /* unbounded pipeline while a display shows HDR: images are not clamped either */
    int unbounded; /* pipeline output stage has unbounded_range ("X...u"): in-shader blends keep RGB unclamped */
    float vb[14]; /* VariableBlurUniforms (fragment buffer 1): max_blur, noise, divide, offset, dx, dy,
                            * fade_mul, fade_add, fill_radius, fill_darken/lighten/normal_opacity, high_quality */
    float vbEdr;  /* edr_scale (fragment buffer 6, half) */
    float *sat;   /* summed-area table of t0 (RGBA float, (w+1) x (h+1)) for RV_FS_VBLUR */
    int satW, satH;
    int satX0, satY0, satX1, satY1; /* the cells of sat this draw filled (and can read), inclusive */
    struct RvSatBuf *satBuf;        /* sat's allocation (rv_sat_take / rv_sat_release) */
    float glassHx, glassHy, glassR;
    int glassOk; /* RV_FS_GLASS shape: half extents + corner radius */
    /* Uniform filter union: 5 x float4 colour matrix @272, two params @352 */ /* in-shader "Bpld" (plus-darker) blend replaces the fixed-function blend */
    uint32_t cprog
        [2]; /* videocolor: QuartzCore colour program of stage image 0, 1: 5 bits per opcode, first in bits 0-4 */
    const float
        *cparams[2];    /* ... its numbers (fragment buffer 4, 7 float4 per opcode), used during the draw */
    int cclamp;         /* ... fc_clamp_color: saturate after it */
    float stArg[2][12]; /* per-stage image parameters: Uniform.image_arg[3*stage .. 3*stage+2] */
    float blurOff[16];  /* RV_FS_BLUR: float2 off[8] (DownsampleBlurUniforms / NarrowBlurUniforms @0) */
    float blurW[8];     /* RV_FS_BLUR: half4 w[2] (@64) */
    float blurEdr;      /* RV_FS_BLUR: edr_scale (fragment buffer 6, half) */
    int blurTaps;       /* RV_FS_BLUR: number of taps (4, 6, 8) */
    int blurDivA;       /* RV_FS_BLUR: single_pass_blur_3 divide_alpha (@80) */
    int blurUniformW;   /* RV_FS_BLUR: 1 = all taps share blurW[0] (single_pass_blur_3) */
    int blurSym; /* RV_FS_BLUR: 0 = taps as listed, 1 = each tap also at -offset, 2 = all four (+-du, +-dv) */
    float glassCm[12]; /* RV_FS_GLASS_TEX: GlassBackgroundUniforms face_cm0..2 @80..103 (3 x float4) */
    float glassOp;     /* RV_FS_GLASS_TEX: GlassBackgroundUniforms face_opacity @182 (0..1) */
    float
        glassMlc;  /* RV_FS_GLASS_TEX: GlassBackgroundUniformsExt face_color_matrix_max_luma_complement @16 */
    int glassCmOk; /* RV_FS_GLASS_TEX: 1 if glassCm/glassOp decoded validly */
    uint64_t pixels;
} RvRaster;

static inline int rv_source_over(const RvRaster *r) {
    return fragment_source_over(r->sRGB, r->dRGB, r->opRGB, r->sA, r->dA, r->opA);
}

static inline float rv_floorf(float v) {
    return __builtin_floorf(v);
}
static inline float rv_ceilf(float v) {
    return __builtin_ceilf(v);
}
static inline int rv_isfinite(float v) {
    return (v == v) && v < 3.0e38f && v > -3.0e38f;
}

static inline float rv_half_to_float(uint16_t h) {
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    union {
        uint32_t u;
        float f;
    } r;
    if (exp == 0u) {
        float v = (float)mant * (1.0f / 16777216.0f);
        return sign ? -v : v;
    }
    if (exp == 31u) {
        r.u = sign | 0x7f800000u | (mant << 13);
        return r.f;
    }
    r.u = sign | ((exp + 112u) << 23) | (mant << 13);
    return r.f;
}

/* Fetch one vertex attribute as float4 (missing components default to 0,0,0,1). */
static int rv_fetch_attr(const uint8_t *p, const uint8_t *end, NSUInteger fmt, float out[4]) {
    out[0] = 0.0f;
    out[1] = 0.0f;
    out[2] = 0.0f;
    out[3] = 1.0f;
    if (!p) return 0;
    switch (fmt) {
    case 28:
    case 29:
    case 30:
    case 31: { /* Float, Float2, Float3, Float4 */
        int n = (int)(fmt - 27);
        if (p + 4 * n > end) return 0;
        for (int i = 0; i < n; ++i) {
            float f;
            memcpy(&f, p + 4 * i, 4);
            out[i] = f;
        }
        return 1;
    }
    case 25:
    case 26:
    case 27:
    case 53: { /* Half2, Half3, Half4, Half */
        int n = (fmt == 53) ? 1 : (int)(fmt - 23);
        if (p + 2 * n > end) return 0;
        for (int i = 0; i < n; ++i) {
            uint16_t h;
            memcpy(&h, p + 2 * i, 2);
            out[i] = rv_half_to_float(h);
        }
        return 1;
    }
    case 9:
    case 42: { /* UChar4Normalized, UChar4Normalized_BGRA */
        if (p + 4 > end) return 0;
        for (int i = 0; i < 4; ++i)
            out[i] = (float)p[i] * (1.0f / 255.0f);
        if (fmt == 42) {
            float t = out[0];
            out[0] = out[2];
            out[2] = t;
        }
        return 1;
    }
    case 3: { /* UChar4 */
        if (p + 4 > end) return 0;
        for (int i = 0; i < 4; ++i)
            out[i] = (float)p[i];
        return 1;
    }
    case 16:
    case 22: { /* Short2, Short2Normalized */
        if (p + 4 > end) return 0;
        int16_t s[2];
        memcpy(s, p, 4);
        out[0] = (fmt == 22) ? (float)s[0] / 32767.0f : (float)s[0];
        out[1] = (fmt == 22) ? (float)s[1] / 32767.0f : (float)s[1];
        return 1;
    }
    case 13:
    case 19: { /* UShort2, UShort2Normalized */
        if (p + 4 > end) return 0;
        uint16_t s[2];
        memcpy(s, p, 4);
        out[0] = (fmt == 19) ? (float)s[0] / 65535.0f : (float)s[0];
        out[1] = (fmt == 19) ? (float)s[1] / 65535.0f : (float)s[1];
        return 1;
    }
    default:
        return 0;
    }
}

/* Read one texel as BGRA8 (premultiplied as stored), clamp-to-edge. */
static inline uint32_t rv_texel(const RvTex *t, int x, int y) {
    if (x < 0)
        x = 0;
    else if (x >= t->w)
        x = t->w - 1;
    if (y < 0)
        y = 0;
    else if (y >= t->h)
        y = t->h - 1;
    size_t off = (size_t)y * t->pitch;
    NSUInteger bpp = malum_bpp(t->pf);
    if (off + (size_t)(x + 1) * bpp > t->len) return 0u;
    const uint8_t *row = t->base + off;
    if (t->pf == 80u || t->pf == 81u) return ((const uint32_t *)row)[x];
    const uint8_t *aRow = NULL;
    if (t->alpha) {
        size_t aoff = (size_t)y * t->alphaPitch;
        if (aoff + (size_t)x + 1 <= t->alphaLen) aRow = t->alpha + aoff;
    }
    return malum_read_alpha(row, aRow, (NSUInteger)x, t->pf);
}

static inline uint32_t rv_lerp_swar(uint32_t a, uint32_t b, uint32_t f) {
    /* f in 0..256; two 8-bit lanes per 32-bit word, no lane overflow (255*256 < 65536) */
    uint32_t nf = 256u - f;
    uint32_t rb = (((a & 0x00ff00ffu) * nf + (b & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
    uint32_t ag = ((((a >> 8) & 0x00ff00ffu) * nf + ((b >> 8) & 0x00ff00ffu) * f) >> 8) & 0x00ff00ffu;
    return rb | (ag << 8);
}
static inline uint32_t rv_bilerp_swar(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t fx,
                                      uint32_t fy) {
    return rv_lerp_swar(rv_lerp_swar(c00, c10, fx), rv_lerp_swar(c01, c11, fx), fy);
}
static inline uint32_t rv_sample(const RvTex *t, float s, float tt) {
    if (t->normalized) {
        s *= (float)t->w;
        tt *= (float)t->h;
    }
    uint32_t c;
    if (!t->linear) {
        c = rv_texel(t, (int)rv_floorf(s), (int)rv_floorf(tt));
    } else {
        s -= 0.5f;
        tt -= 0.5f;
        float fx0 = rv_floorf(s), fy0 = rv_floorf(tt);
        int x0 = (int)fx0, y0 = (int)fy0;
        uint32_t fx = (uint32_t)((s - fx0) * 256.0f + 0.5f);
        uint32_t fy = (uint32_t)((tt - fy0) * 256.0f + 0.5f);
        if (fx > 256u) fx = 256u;
        if (fy > 256u) fy = 256u;
        if (fx == 0u && fy == 0u) {
            c = rv_texel(t, x0, y0);
        } else if ((t->pf == 80u || t->pf == 81u) && x0 >= 0 && y0 >= 0 && x0 + 1 < t->w && y0 + 1 < t->h &&
                   (size_t)(y0 + 1) * t->pitch + (size_t)(x0 + 2) * 4u <= t->len) {
            const uint32_t *r0 = (const uint32_t *)(t->base + (size_t)y0 * t->pitch) + x0;
            const uint32_t *r1 = (const uint32_t *)((const uint8_t *)r0 + t->pitch);
            c = rv_bilerp_swar(r0[0], r0[1], r1[0], r1[1], fx, fy);
        } else {
            c = malum_bilerp(rv_texel(t, x0, y0), rv_texel(t, x0 + 1, y0), rv_texel(t, x0, y0 + 1),
                             rv_texel(t, x0 + 1, y0 + 1), fx, fy);
        }
    }
    if (t->alphaOnly) {
        uint32_t a = c >> 24;
        c = (a << 24) | (a << 16) | (a << 8) | a;
    }
    return c;
}

static inline uint32_t rv_blend_factor(int f, uint32_t sc, uint32_t dc, uint32_t sa, uint32_t da) {
    switch (f) {
    case 0:
        return 0u;
    case 1:
        return 255u;
    case 2:
        return sc;
    case 3:
        return 255u - sc;
    case 4:
        return sa;
    case 5:
        return 255u - sa;
    case 6:
        return dc;
    case 7:
        return 255u - dc;
    case 8:
        return da;
    case 9:
        return 255u - da;
    case 10: {
        uint32_t m = 255u - da;
        return sa < m ? sa : m;
    }
    default:
        return 255u;
    }
}

static inline uint32_t rv_blend_op(int op, uint32_t s, uint32_t d) {
    int v;
    switch (op) {
    case 1:
        v = (int)s - (int)d;
        break;
    case 2:
        v = (int)d - (int)s;
        break;
    case 3:
        v = (int)(s < d ? s : d);
        break;
    case 4:
        v = (int)(s > d ? s : d);
        break;
    default:
        v = (int)(s + d);
        break;
    }
    if (v < 0) v = 0;
    if (v > 255 * 255) v = 255 * 255;
    return (uint32_t)v;
}

/* Blend premultiplied BGRA src over dst using the pipeline blend state. */
static inline uint32_t rv_blend(const RvRaster *R, uint32_t src, uint32_t dst) {
    if (!R->blendOn) return src;
    uint32_t sb = src & 0xffu, sg = (src >> 8) & 0xffu, sr = (src >> 16) & 0xffu, sa = src >> 24;
    if (rv_source_over(R)) {
        if (sa == 255u) return src;
        if (src == 0u) return dst;
        uint32_t ia = 255u - sa;
        uint32_t b = sb + (((dst & 0xffu) * ia + 127u) / 255u);
        uint32_t g = sg + ((((dst >> 8) & 0xffu) * ia + 127u) / 255u);
        uint32_t r = sr + ((((dst >> 16) & 0xffu) * ia + 127u) / 255u);
        uint32_t a = sa + (((dst >> 24) * ia + 127u) / 255u);
        if (b > 255u) b = 255u;
        if (g > 255u) g = 255u;
        if (r > 255u) r = 255u;
        if (a > 255u) a = 255u;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    uint32_t db = dst & 0xffu, dg = (dst >> 8) & 0xffu, dr = (dst >> 16) & 0xffu, da = dst >> 24;
    uint32_t ob = rv_blend_op(R->opRGB, sb * rv_blend_factor(R->sRGB, sb, db, sa, da),
                              db * rv_blend_factor(R->dRGB, sb, db, sa, da));
    uint32_t og = rv_blend_op(R->opRGB, sg * rv_blend_factor(R->sRGB, sg, dg, sa, da),
                              dg * rv_blend_factor(R->dRGB, sg, dg, sa, da));
    uint32_t orr = rv_blend_op(R->opRGB, sr * rv_blend_factor(R->sRGB, sr, dr, sa, da),
                               dr * rv_blend_factor(R->dRGB, sr, dr, sa, da));
    uint32_t oa = rv_blend_op(R->opA, sa * rv_blend_factor(R->sA, sa, da, sa, da),
                              da * rv_blend_factor(R->dA, sa, da, sa, da));
    ob = (ob + 127u) / 255u;
    og = (og + 127u) / 255u;
    orr = (orr + 127u) / 255u;
    oa = (oa + 127u) / 255u;
    return (oa << 24) | (orr << 16) | (og << 8) | ob;
}

static inline float rv_satf(float x) {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}
static inline uint32_t rv_pack_f4(float b, float g, float r, float a) {
    a = rv_satf(a);
    b = rv_satf(b);
    g = rv_satf(g);
    r = rv_satf(r);
    return (uint32_t)(b * 255.0f + 0.5f) | ((uint32_t)(g * 255.0f + 0.5f) << 8) |
           ((uint32_t)(r * 255.0f + 0.5f) << 16) | ((uint32_t)(a * 255.0f + 0.5f) << 24);
}
/* kCGBlendModePlusDarker, premultiplied: out = D*(1-Sa) + max(0, S - Sa + Sa*D) per colour channel. */
/* QuartzCore UberShader::vibrant_color_matrix: unpremultiply, 4x5 matrix (column float4 per input
 * channel + bias), saturate alpha, premultiply, scale by the colour's alpha, optional luma clamp. */
static uint32_t rv_vcm_m(const float *M, float P0, float P1, uint32_t s, uint32_t ma256) {
    float a = (float)(s >> 24) * (1.0f / 255.0f);
    float ia = 1.0f / (a > 1e-6f ? a : 1e-6f);
    float c[3] = {(float)((s >> 16) & 255u) * (1.0f / 255.0f) * ia,
                  (float)((s >> 8) & 255u) * (1.0f / 255.0f) * ia, (float)(s & 255u) * (1.0f / 255.0f) * ia};
    float o[4];
    for (int k = 0; k < 4; ++k)
        o[k] = M[k] * c[0] + M[4 + k] * c[1] + M[8 + k] * c[2] + M[12 + k] * a + M[16 + k];
    float oa = o[3] < 0.0f ? 0.0f : (o[3] > 1.0f ? 1.0f : o[3]);
    float k2 = (float)ma256 * (1.0f / 256.0f);
    float fa = oa * k2;
    float rgb[3] = {o[0] * fa, o[1] * fa, o[2] * fa};
    if (P0 > 0.0f) {
        float d = fa > 1e-6f ? fa : 1e-6f;
        float u[3] = {rgb[0] / d, rgb[1] / d, rgb[2] / d};
        if (P1 > 0.0f) {
            float m = u[0] > u[1] ? u[0] : u[1];
            if (u[2] > m) m = u[2];
            if (m > P0) {
                float sc = P0 / m;
                u[0] *= sc;
                u[1] *= sc;
                u[2] *= sc;
            }
        } else {
            for (int k = 0; k < 3; ++k) {
                if (u[k] < -0.75f) u[k] = -0.75f;
                if (u[k] > P0) u[k] = P0;
            }
        }
        for (int k = 0; k < 3; ++k)
            rgb[k] = u[k] * fa;
    }
    uint32_t q[4];
    float vv[4] = {rgb[2], rgb[1], rgb[0], fa};
    for (int k = 0; k < 4; ++k) {
        float x = vv[k];
        if (x < 0.0f) x = 0.0f;
        if (x > fa && k < 3) x = fa;
        if (x > 1.0f) x = 1.0f;
        q[k] = (uint32_t)(x * 255.0f + 0.5f);
    }
    return q[0] | (q[1] << 8) | (q[2] << 16) | (q[3] << 24);
}
static inline uint32_t rv_vcm(const RvRaster *R, uint32_t s, uint32_t ma256) {
    return rv_vcm_m(R->vcm, R->vcmP0, R->vcmP1, s, ma256);
}

/* Texture functions applied to the stage input (premultiplied BGRA), from the UberShader IR:
 *   luminance_curve(c, k, t): l = sat(dot(unpremul(c).rgb, Rec.709)); y = sat(((l*k0 + k1)*l + k2)*l + k3);
 *                             rgb = mix(unpremul(c).rgb, y, t) * c.a   (t = vertex colour alpha)
 *   color_matrix_3x3_bias:    rgb = M0*c.r + M1*c.g + M2*c.b + M3*c.a, then * colour alpha
 *   sdr_normalize(c, p, q):   keeps colours within the SDR range p */
static uint32_t rv_texfn(const RvRaster *R, uint32_t s, uint32_t ma256, uint32_t other) {
    float a = (float)(s >> 24) * (1.0f / 255.0f);
    float c[3] = {(float)((s >> 16) & 255u) * (1.0f / 255.0f), (float)((s >> 8) & 255u) * (1.0f / 255.0f),
                  (float)(s & 255u) * (1.0f / 255.0f)};
    float t = (float)(ma256 > 256u ? 256u : ma256) * (1.0f / 256.0f);
    const float *k = R->tfArg;
    switch (R->texFn) {
    case RV_TF_LUMC: {
        float ia = 1.0f / (a > 1e-4f ? a : 1e-4f);
        float u[3] = {c[0] * ia, c[1] * ia, c[2] * ia};
        float l = rv_satf(u[0] * 0.2126f + u[1] * 0.7152f + u[2] * 0.0722f);
        float y = rv_satf(((l * k[0] + k[1]) * l + k[2]) * l + k[3]);
        float o[3];
        for (int i = 0; i < 3; ++i)
            o[i] = (u[i] + (y - u[i]) * t) * a;
        return rv_pack_f4(o[2], o[1], o[0], a);
    }
    case RV_TF_CM4: {
        float out[4];
        transform_rgba(R->hk, (float[]){c[0], c[1], c[2], a}, out);
        return rv_pack_f4(out[2], out[1], out[0], out[3]);
    }
    case RV_TF_CM3: {
        float o[3];
        for (int i = 0; i < 3; ++i)
            o[i] = (k[i] * c[0] + k[3 + i] * c[1] + k[6 + i] * c[2] + k[9 + i] * a) * t;
        return rv_pack_f4(o[2], o[1], o[0], a * t);
    }
    case RV_TF_CM3NB: {
        float o[3];
        for (int i = 0; i < 3; ++i)
            o[i] = k[i] * c[0] + k[3 + i] * c[1] + k[6 + i] * c[2];
        return rv_pack_f4(o[2], o[1], o[0], a);
    }
    case RV_TF_SDRN: {
        float p = k[0], q = k[1];
        if (q > 0.0f) {
            if (p == 1.0f) {
                float m = c[0] > c[1] ? c[0] : c[1];
                if (c[2] > m) m = c[2];
                if (a > m) m = a;
                float sc = a / (m > 1e-4f ? m : 1e-4f);
                return rv_pack_f4(c[2] * sc, c[1] * sc, c[0] * sc, a);
            }
            float ia = 1.0f / (a > 1e-4f ? a : 1e-4f);
            float u[3] = {c[0] * ia, c[1] * ia, c[2] * ia};
            float m = u[0] > u[1] ? u[0] : u[1];
            if (u[2] > m) m = u[2];
            float sc = (m > p && m > 0.0f) ? p / m : 1.0f;
            return rv_pack_f4(u[2] * sc * a, u[1] * sc * a, u[0] * sc * a, a);
        }
        return s; /* clamp(-0.75, p): already within 0..1 in 8-bit */
    }
    case RV_TF_GAIN: {
        /* rgb * k (k = union half x); alpha kept, rgb clamped to alpha (premultiplied) */
        uint32_t a = s >> 24, o = s & 0xff000000u;
        float g = !R->tfArgOk ? 1.0f : (k[0] < 0.0f ? 0.0f : k[0]);
        for (int i = 0; i < 3; ++i) {
            float x = (float)((s >> (8 * i)) & 255u) * g + 0.5f;
            uint32_t q = x >= (float)a ? a : (uint32_t)x;
            o |= q << (8 * i);
        }
        return o;
    }
    case RV_TF_MIX: {
        /* per-component mix(in0, other, k), k = (r, g, b, a) */
        float kb = k[2], kg = k[1], kr = k[0], ka = k[3];
        float kk[4] = {kb, kg, kr, ka};
        uint32_t o = 0u;
        for (int i = 0; i < 4; ++i) {
            float x = (float)((s >> (8 * i)) & 255u), y = (float)((other >> (8 * i)) & 255u);
            float m = x + (y - x) * rv_satf(kk[i]);
            o |= (uint32_t)(m + 0.5f) << (8 * i);
        }
        return o;
    }
    default:
        return s;
    }
}

/* UberShader vibrant_color_matrix_sover(src, dst): v = vibrant_color_matrix(src.a, dst) using the
 * blend_arg matrix, out = v + (1 - v.a) * dst. Replaces the fixed-function blend ("Bvcm", generic 43). */
static uint32_t rv_vcm_sover(const RvRaster *R, uint32_t s, uint32_t d) {
    if (!R->bvcmValid) return d;
    uint32_t sa = s >> 24;
    uint32_t v = rv_vcm_m(R->bvcm, R->bvcmP0, R->bvcmP1, d, sa + (sa >> 7));
    uint32_t inv = 255u - (v >> 24);
    uint32_t out = 0u;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t x = ((v >> sh) & 255u) + (((d >> sh) & 255u) * inv + 127u) / 255u;
        out |= (x > 255u ? 255u : x) << sh;
    }
    return out;
}

static inline uint32_t rv_blend_plusd(uint32_t src, uint32_t dst) {
    uint32_t sa = src >> 24;
    if (sa == 0u) return dst;
    uint32_t out = 0u;
    for (int sh = 0; sh < 24; sh += 8) {
        int sc = (int)((src >> sh) & 0xffu), dc = (int)((dst >> sh) & 0xffu);
        int t = sc - (int)sa + (int)((sa * (uint32_t)dc + 127u) / 255u);
        if (t < 0) t = 0;
        int o = dc - (int)((sa * (uint32_t)dc + 127u) / 255u) + t;
        if (o > 255) o = 255;
        out |= (uint32_t)o << sh;
    }
    uint32_t da = dst >> 24;
    uint32_t oa = sa + da - (sa * da + 127u) / 255u;
    return out | ((oa > 255u ? 255u : oa) << 24);
}

/* QuartzCore UberShader ColorDodge (blend_function 32, "Bcdg"), premultiplied:
 *   base = d * (1 - sa) + s * (1 - da);  b = min(sa, sa^2 * d / max(sa - s, 1e-4));
 *   out.rgb = base.rgb + b;  out.a = base.a + sa * da. */
static uint32_t rv_blend_cdg(uint32_t s, uint32_t d) {
    float sa = (float)(s >> 24) * (1.0f / 255.0f);
    float da = (float)(d >> 24) * (1.0f / 255.0f);
    float sc[3] = {(float)((s >> 16) & 255u) * (1.0f / 255.0f), (float)((s >> 8) & 255u) * (1.0f / 255.0f),
                   (float)(s & 255u) * (1.0f / 255.0f)};
    float dc[3] = {(float)((d >> 16) & 255u) * (1.0f / 255.0f), (float)((d >> 8) & 255u) * (1.0f / 255.0f),
                   (float)(d & 255u) * (1.0f / 255.0f)};
    float invS = 1.0f - sa, invD = 1.0f - da, sa2 = sa * sa;
    float o[3];
    for (int i = 0; i < 3; ++i) {
        float base = dc[i] * invS + sc[i] * invD;
        float den = sa - sc[i];
        if (den < 1e-4f) den = 1e-4f;
        float b = (sa2 * dc[i]) / den;
        if (b > sa) b = sa;
        o[i] = base + b;
    }
    float oa = da * invS + sa * invD + sa * da;
    return rv_pack_f4(o[2], o[1], o[0], oa);
}

/* QuartzCore UberShader Darken (blend_function 30, "Bdrk"), premultiplied:
 *   out.rgb = min(s.rgb * da, d.rgb * sa) + s.rgb * (1 - da) + d.rgb * (1 - sa);
 *   out.a   = sa + da - sa * da. */
static uint32_t rv_blend_drk(uint32_t s, uint32_t d) {
    uint32_t sa = s >> 24, da = d >> 24;
    if (sa == 0u) return d;
    if (da == 0u) return s;
    uint32_t invS = 255u - sa, invD = 255u - da;
    uint32_t out = 0u;
    for (int sh = 0; sh < 24; sh += 8) {
        uint32_t sc = (s >> sh) & 255u, dc = (d >> sh) & 255u;
        uint32_t a = sc * da, b = dc * sa;
        uint32_t m = (a < b ? a : b) + sc * invD + dc * invS;
        uint32_t v = (m + 127u) / 255u;
        out |= (v > 255u ? 255u : v) << sh;
    }
    uint32_t oa = sa + da - (sa * da + 127u) / 255u;
    return out | ((oa > 255u ? 255u : oa) << 24);
}

static inline uint32_t rv_apply_wmask(uint8_t wm, uint32_t out, uint32_t dst) {
    if ((wm & 15u) == 15u) return out;
    uint32_t keep = 0u;
    if (!(wm & 8u)) keep |= 0x00ff0000u; /* red */
    if (!(wm & 4u)) keep |= 0x0000ff00u; /* green */
    if (!(wm & 2u)) keep |= 0x000000ffu; /* blue */
    if (!(wm & 1u)) keep |= 0xff000000u; /* alpha */
    return (out & ~keep) | (dst & keep);
}

static inline uint32_t rv_mod_color(uint32_t c, uint32_t mr, uint32_t mg, uint32_t mb, uint32_t ma) {
    /* m* in 0..256 */
    uint32_t b = ((c & 0xffu) * mb + 128u) >> 8;
    uint32_t g = (((c >> 8) & 0xffu) * mg + 128u) >> 8;
    uint32_t r = (((c >> 16) & 0xffu) * mr + 128u) >> 8;
    uint32_t a = ((c >> 24) * ma + 128u) >> 8;
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static inline uint32_t rv_q256(float v) {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 256u;
    return (uint32_t)(v * 256.0f + 0.5f);
}

static inline uint32_t rv_color_bgra(float r, float g, float b, float a) {
    uint32_t R = rv_q256(r), G = rv_q256(g), B = rv_q256(b), A = rv_q256(a);
    if (R > 255u) R = 255u;
    if (G > 255u) G = 255u;
    if (B > 255u) B = 255u;
    if (A > 255u) A = 255u;
    return (A << 24) | (R << 16) | (G << 8) | B;
}

static inline uint32_t rv_dst_read(const RvRaster *R, uint8_t *row, int x, int y) {
    if (R->dstPf == 80u || R->dstPf == 81u) return ((uint32_t *)row)[x];
    const uint8_t *aRow = NULL;
    if (R->dstAlpha) {
        size_t aoff = (size_t)y * R->dstAlphaPitch;
        if (aoff + (size_t)x + 1 <= R->dstAlphaLen) aRow = R->dstAlpha + aoff;
    }
    return malum_read_alpha(row, aRow, (NSUInteger)x, R->dstPf);
}

static inline void rv_dst_write(const RvRaster *R, uint8_t *row, int x, int y, uint32_t c) {
    if (R->dstPf == 80u || R->dstPf == 81u) {
        ((uint32_t *)row)[x] = c;
        return;
    }
    if (R->dstAlpha) {
        size_t aoff = (size_t)y * R->dstAlphaPitch;
        if (aoff + (size_t)x + 1 <= R->dstAlphaLen) R->dstAlpha[aoff + (size_t)x] = (uint8_t)(c >> 24);
        if ((R->dstPf == 550u || R->dstPf == 551u) && (c >> 24) == 0u) {
            ((uint32_t *)row)[x] = (384u << 20) | (384u << 10) | 384u;
            return;
        }
    }
    malum_write(row, (NSUInteger)x, R->dstPf, c);
}

static inline uint32_t rv_cov_bgra(float c) {
    uint32_t v = (c >= 1.0f) ? 255u : (c > 0.0f ? (uint32_t)(c * 255.0f + 0.5f) : 0u);
    return (v << 24) | (v << 16) | (v << 8) | v;
}
static inline float rv_edge_cov(float d, float px) {
    /* signed distance d (in texcoord units, >0 inside) over a pixel footprint px */
    float c = (px > 1e-9f) ? (d / px + 0.5f) : (d >= 0.0f ? 1.0f : 0.0f);
    return c < 0.0f ? 0.0f : (c > 1.0f ? 1.0f : c);
}
