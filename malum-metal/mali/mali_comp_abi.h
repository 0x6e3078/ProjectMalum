#pragma once
/* Shared FAU push-constant ABI for Mali-G610 (Valhall Gen 10) 2D compositor compute kernels.
 * Used by compile_mali_shaders.cpp (NIR builder), mfws_mali.c (WindowServer), and tests.
 * All structs are 8-byte aligned multiples of 64-bit Valhall FAU slots.
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    MALI_COMP_WG_X = 16u,
    MALI_COMP_WG_Y = 8u,
    MALI_COMP_WG_Z = 1u,
};

enum MaliQuadFlags {
    MALI_QUAD_F_SOVER = 1u << 0,       /* Premultiplied source-over: s + d * (1 - s.a) */
    MALI_QUAD_F_SWAP_RB = 1u << 1,     /* Source 8-bit format is RGBA8 (swap R/B vs BGRA8) */
    MALI_QUAD_F_BILINEAR = 1u << 2,    /* Bilinear filtering (else nearest clamped) */
    MALI_QUAD_F_SRC_R8 = 1u << 3,      /* Source is 1 bpp R8/A8 broadcast (v, v, v, v) */
    MALI_QUAD_F_SOLID = 1u << 4,       /* Solid color (skip source texture fetch) */
    MALI_QUAD_F_SRC_XRG = 1u << 5,     /* Override sampled source alpha to 1.0 */
    MALI_QUAD_F_SRC_16F = 1u << 6,     /* Source is 8 bpp RGBA16Float */
    MALI_QUAD_F_DST_SWAP_RB = 1u << 7, /* Destination 8-bit format is RGBA8 instead of BGRA8 */
    MALI_QUAD_F_UNBOUNDED = 1u << 8,   /* Preserve unclamped extended-sRGB on RGBA16F target */
    MALI_QUAD_F_SRC_RAW = 1u << 9,     /* Read RGBA16F source raw without [0, 1] clamp */
    MALI_QUAD_F_SWIZ_SHIFT = 10u,      /* 4-bit MaliQuadSwizzle in bits [13:10] (extended shader) */
    MALI_QUAD_F_SWIZ_MASK = 0xFu << 10u,
    MALI_QUAD_F_SRC_RG8 = 1u << 14,    /* Source is 2 bpp RG8 -> (r, r, r, g) (extended shader) */
    MALI_QUAD_F_SRC_XR10 = 1u << 15,   /* Source is 4 bpp BGR10_XR -> (r, g, b, 1) (extended shader) */
    MALI_QUAD_F_OP_SHADOW = 1u << 16,  /* Output (0, 0, 0, t.a) * col.a? -> (0, 0, 0, t.a) */
    MALI_QUAD_F_OP_SPL = 1u << 17,     /* Output col * t.a */
    MALI_QUAD_F_OP_S1A = 1u << 18,     /* Output col * (1 - t.a) */
    MALI_QUAD_F_TF_GAIN = 1u << 19,    /* MFWS_TF_GAIN: clamp(rgb * gain, 0..a) where gain in col.rgb */
    MALI_Q2_OP_SHIFT = 20u,            /* 3-bit MaliQuad2Op in flags1 bits [22:20] */
    MALI_Q2_OP_MASK = 0x7u << 20u,
};

enum MaliQuad2Op {
    MALI_Q2_OP_MUA = 0u, /* in0 * col * in1.a (with fp16 round on tinted for ADC) */
    MALI_Q2_OP_M1A = 1u, /* in0 * col * (1 - in1.a) */
    MALI_Q2_OP_PNC = 2u, /* col * in0.a * (1 - in1.a) */
    MALI_Q2_OP_ADD = 3u, /* in1 + in0 */
    MALI_Q2_OP_LRP = 4u, /* mix(in1, in0, col.a) */
};

enum MaliQuadSwizzle {
    MALI_SWIZ_TEX = 0u,  /* t */
    MALI_SWIZ_XRG = 1u,  /* (t.rgb, 1) */
    MALI_SWIZ_AAAA = 2u, /* t.aaaa */
    MALI_SWIZ_RRRR = 3u, /* t.rrrr */
    MALI_SWIZ_GGGG = 4u, /* t.gggg */
    MALI_SWIZ_BBBB = 5u, /* t.bbbb */
    MALI_SWIZ_RRRG = 6u, /* t.rrrg */
    MALI_SWIZ_INV = 7u,  /* 1 - t */
    MALI_SWIZ_AAA1 = 8u, /* (t.aaa, 1) */
    MALI_SWIZ_RRR1 = 9u, /* (t.rrr, 1) */
    MALI_SWIZ_SXR = 10u, /* (t.gra, 1) */
};

enum MaliQuadBlendMode {
    MALI_BLEND_NONE = 0u,
    MALI_BLEND_SOVER = 1u,
    MALI_BLEND_STATE = 2u,
    MALI_BLEND_PLUS_DARKER = 3u,
    MALI_BLEND_CDG = 4u,
    MALI_BLEND_DRK = 5u,
    MALI_BLEND_ADC = 6u,
};

enum MaliGlassFlags {
    MALI_GLASS_F_HAS_T0 = 1u << 0,   /* MFWS_OP_GLASS_TEX has blurred backdrop texture tex[0] */
    MALI_GLASS_F_CM_OK = 1u << 1,    /* GlassBackgroundUniforms face_cm0..2 valid */
    MALI_GLASS_F_ANALYTIC = 1u << 2, /* Analytic rounded-rect platter (MFWS_OP_GLASS) */
    MALI_GLASS_F_OK = 1u << 3,       /* MFWS_OP_GLASS glass_ok != 0 */
};

enum MaliVcmCfg {
    MALI_VCM_MODE_MASK = 0x7u,
    MALI_VCM_MODE_OP_VCM = 0u,       /* MFWS_OP_VCM: vcm(dst, in0.a * sat(col.a), clamp_rgb=true) */
    MALI_VCM_MODE_OP_BVC = 1u,       /* MFWS_OP_BVC: vcm(in1, in0.a * sat(col.a), clamp_rgb=true) */
    MALI_VCM_MODE_BLEND_SINGLE = 2u, /* MFWS_BLEND_VCM on single-stage draw */
    MALI_VCM_MODE_BLEND_QUAD2 = 3u,  /* MFWS_BLEND_VCM on 2-stage quad2 draw */
    MALI_VCM_F_OK = 1u << 3,         /* vcm_ok / bvcm_ok != 0 */
};

enum MaliBlurFlags {
    MALI_BLUR_F_DIV_A = 1u << 0,     /* Divide RGBA by max(a, 0.001) before edr */
    MALI_BLUR_F_SYM_SHIFT = 1u,      /* 2-bit sym mode (0=as-given, 1=+-off, 2=(+-du,+-dv)) */
    MALI_BLUR_F_SYM_MASK = 0x3u << 1u,
};

static inline uint32_t mali_pack_blend_cfg(uint32_t mode, uint32_t srgb, uint32_t drgb, uint32_t oprgb,
                                           uint32_t sa, uint32_t da, uint32_t opa) {
    return (srgb & 0xFu) | ((drgb & 0xFu) << 4u) | ((oprgb & 0x7u) << 8u) |
           ((sa & 0xFu) << 11u) | ((da & 0xFu) << 15u) | ((opa & 0x7u) << 19u) |
           ((mode & 0xFu) << 22u);
}

typedef struct {
    uint64_t dst_va;
    uint32_t dst_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t bgra;
} MaliClearBgra8Args;

typedef struct {
    uint64_t dst_va;
    uint32_t dst_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t rg16f;
    uint32_t ba16f;
    uint32_t pad0;
} MaliClearRgba16fArgs;

typedef struct {
    uint64_t dst_va;
    uint64_t src_va;
    uint32_t dst_pitch_px;
    uint32_t src_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
} MaliBlit16fToBgra8Args;

typedef struct {
    uint64_t dst_va;
    uint64_t src_va;
    uint32_t dst_pitch_px;
    uint32_t src_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t flags;
    uint32_t blend_cfg; /* Packed via mali_pack_blend_cfg() for mali_quad_ext_* (0 for fast path) */
    float u0;
    float v0;
    float du_dx;
    float dv_dy;
    float col_r;
    float col_g;
    float col_b;
    float col_a;
} MaliQuadArgs;

typedef struct {
    uint64_t dst_va;
    uint64_t src0_va;
    uint64_t src1_va;
    uint32_t dst_pitch_px;
    uint32_t src0_pitch_px;
    uint32_t src1_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t src0_w;
    uint32_t src0_h;
    uint32_t src1_w;
    uint32_t src1_h;
    uint32_t flags0;
    uint32_t flags1;
    uint32_t blend_cfg;
    float u0;
    float v0;
    float du0_dx;
    float dv0_dy;
    float u1;
    float v1;
    float du1_dx;
    float dv1_dy;
    float col_r;
    float col_g;
    float col_b;
    float col_a;
} MaliQuad2Args;

typedef struct {
    uint64_t dst_va;
    uint64_t src0_va;
    uint64_t src1_va;
    uint32_t dst_pitch_px;
    uint32_t src0_pitch_px;
    uint32_t src1_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t src0_w;
    uint32_t src0_h;
    uint32_t src1_w;
    uint32_t src1_h;
    uint32_t flags0;
    uint32_t flags1;
    uint32_t blend_cfg;
    uint32_t glass_flags;
    float u0;
    float v0;
    float du0_dx;
    float dv0_dy;
    float u1;
    float v1;
    float du1_dx;
    float dv1_dy;
    float aa;
    float glass_op;
    float glass_mlc;
    float glass_cm[12]; /* GLASS_TEX: 3x4 rows; ANALYTIC GLASS: [0..2] = (hx, hy, r) */
} MaliGlassArgs;

typedef struct {
    uint64_t dst_va;
    uint64_t src0_va;
    uint64_t src1_va;
    uint32_t dst_pitch_px;
    uint32_t src0_pitch_px;
    uint32_t src1_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t src0_w;
    uint32_t src0_h;
    uint32_t src1_w;
    uint32_t src1_h;
    uint32_t flags0;
    uint32_t flags1;
    uint32_t blend_cfg;
    uint32_t vcm_cfg;
    float u0;
    float v0;
    float du0_dx;
    float dv0_dy;
    float u1;
    float v1;
    float du1_dx;
    float dv1_dy;
    float col_r;
    float col_g;
    float col_b;
    float col_a;
    float vcm[20]; /* 5 float4 columns: c0, c1, c2, c3, bias */
    float vcm_p[2];
    uint32_t pad0;
} MaliVcmArgs;

typedef struct {
    uint64_t dst_va;
    uint64_t src_va;
    uint32_t dst_pitch_px;
    uint32_t src_pitch_px;
    uint32_t x0;
    uint32_t y0;
    uint32_t w;
    uint32_t h;
    uint32_t src_w;
    uint32_t src_h;
    uint32_t flags;
    uint32_t blend_cfg;
    float u0;
    float v0;
    float du_dx;
    float dv_dy;
    uint32_t taps;
    uint32_t blur_flags;
    float edr;
    uint32_t pad0;
    float off[16]; /* 8 x (du, dv) in texels */
    float weight[8];
} MaliBlurArgs;

typedef struct {
    const char *name;
    const uint64_t *code;
    uint32_t qwords;
    uint16_t preload;
    uint16_t work_regs;
    uint32_t tls_size;
    uint32_t fau_slots;
    uint8_t wg_x;
    uint8_t wg_y;
    uint8_t wg_z;
    uint8_t reg_alloc; /* v10.xml: 0 = 64/thread, 2 = 32/thread */
} MaliCompiledProgram;

#ifdef __cplusplus
#define MALI_COMP_CHECK static_assert
#else
#define MALI_COMP_CHECK _Static_assert
#endif
MALI_COMP_CHECK(sizeof(MaliClearBgra8Args) == 32u, "MaliClearBgra8Args size");
MALI_COMP_CHECK(sizeof(MaliClearRgba16fArgs) == 40u, "MaliClearRgba16fArgs size");
MALI_COMP_CHECK(sizeof(MaliBlit16fToBgra8Args) == 40u, "MaliBlit16fToBgra8Args size");
MALI_COMP_CHECK(sizeof(MaliQuadArgs) == 88u, "MaliQuadArgs size");
MALI_COMP_CHECK(sizeof(MaliQuad2Args) == 128u, "MaliQuad2Args size");
MALI_COMP_CHECK(sizeof(MaliGlassArgs) == 176u, "MaliGlassArgs size");
MALI_COMP_CHECK(sizeof(MaliVcmArgs) == 224u, "MaliVcmArgs size");
MALI_COMP_CHECK(sizeof(MaliBlurArgs) == 184u, "MaliBlurArgs size");
MALI_COMP_CHECK(__builtin_offsetof(MaliQuadArgs, u0) == 56u, "MaliQuadArgs u0 offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliQuadArgs, col_r) == 72u, "MaliQuadArgs col_r offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliQuad2Args, u0) == 80u, "MaliQuad2Args u0 offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliQuad2Args, u1) == 96u, "MaliQuad2Args u1 offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliQuad2Args, col_r) == 112u, "MaliQuad2Args col_r offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliGlassArgs, glass_cm) == 128u, "MaliGlassArgs glass_cm offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliVcmArgs, vcm) == 132u, "MaliVcmArgs vcm offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliBlurArgs, off) == 88u, "MaliBlurArgs off offset");
#undef MALI_COMP_CHECK

#ifdef __cplusplus
}
#endif
