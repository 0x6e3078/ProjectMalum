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
};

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
    uint32_t pad0;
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
MALI_COMP_CHECK(__builtin_offsetof(MaliQuadArgs, u0) == 56u, "MaliQuadArgs u0 offset");
MALI_COMP_CHECK(__builtin_offsetof(MaliQuadArgs, col_r) == 72u, "MaliQuadArgs col_r offset");
#undef MALI_COMP_CHECK

#ifdef __cplusplus
}
#endif
