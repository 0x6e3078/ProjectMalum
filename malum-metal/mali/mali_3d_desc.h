// SPDX-License-Identifier: MIT
#pragma once
/* Pure Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10 / CSF) 3D descriptor
 * and command-stream encoders.
 *
 * Bit layouts verified directly against Mesa 26.3.2 (MIT):
 *   - src/panfrost/genxml/v10.xml & cs_builder.h
 *   - src/panfrost/lib/pan_fb.c, pan_desc.c, pan_format.c, pan_blend.c, pan_samples.c
 *   - src/panfrost/vulkan/csf/panvk_vX_cmd_draw.c & panvk_vX_gpu_queue.c
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Valhall v10 CSF Staging Register indices (v10.xml) ---- */
enum {
    MALI_IDVS_SR_SRT_0 = 0u,
    MALI_IDVS_SR_SRT_2 = 4u,
    MALI_IDVS_SR_FAU_0 = 8u,
    MALI_IDVS_SR_FAU_2 = 12u,
    MALI_IDVS_SR_SPD_0 = 16u, /* Vertex Position SPD */
    MALI_IDVS_SR_SPD_1 = 18u, /* Vertex Varying SPD */
    MALI_IDVS_SR_SPD_2 = 20u, /* Fragment SPD */
    MALI_IDVS_SR_TSD_0 = 24u, /* Shared Local Storage (TLS/WLS) */
    MALI_IDVS_SR_GLOBAL_ATTR_OFF = 32u,
    MALI_IDVS_SR_INDEX_COUNT = 33u,
    MALI_IDVS_SR_INSTANCE_COUNT = 34u,
    MALI_IDVS_SR_INDEX_OFFSET = 35u,
    MALI_IDVS_SR_VERTEX_OFFSET = 36u,
    MALI_IDVS_SR_INSTANCE_OFFSET = 37u,
    MALI_IDVS_SR_DCD2 = 38u,
    MALI_IDVS_SR_INDEX_BUFFER_SIZE = 39u,
    MALI_IDVS_SR_TILER_CTX = 40u,
    MALI_IDVS_SR_SCISSOR_BOX = 42u,
    MALI_IDVS_SR_LOW_DEPTH_CLAMP = 44u,
    MALI_IDVS_SR_HIGH_DEPTH_CLAMP = 45u,
    MALI_IDVS_SR_OQ = 46u,
    MALI_IDVS_SR_VARY_SIZE = 48u,
    MALI_IDVS_SR_BLEND_DESC = 50u,
    MALI_IDVS_SR_ZSD = 52u,
    MALI_IDVS_SR_INDEX_BUFFER = 54u,
    MALI_IDVS_SR_TILER_FLAGS = 56u,
    MALI_IDVS_SR_DCD0 = 57u,
    MALI_IDVS_SR_DCD1 = 58u,
    MALI_IDVS_SR_PRIMITIVE_SIZE = 60u,

    MALI_FRAG_SR_FBD_POINTER = 40u,
    MALI_FRAG_SR_BBOX_MIN = 42u,
    MALI_FRAG_SR_BBOX_MAX = 43u,
    MALI_FRAG_SR_TEM_POINTER = 44u,
    MALI_FRAG_SR_TEM_ROW_STRIDE = 46u,
};

/* ---- Valhall v10 Enum Constants (v10.xml) ---- */
enum {
    MALI_DESC_NULL = 0u,
    MALI_DESC_SAMPLER = 1u,
    MALI_DESC_TEXTURE = 2u,
    MALI_DESC_ATTRIBUTE = 5u,
    MALI_DESC_DEPTH_STENCIL = 7u,
    MALI_DESC_SHADER = 8u,
    MALI_DESC_BUFFER = 9u,

    MALI_BUF_SIMPLE = 1u,
    MALI_BUF_TILER_HEAP = 2u,

    MALI_STAGE_COMPUTE = 1u,
    MALI_STAGE_FRAGMENT = 2u,
    MALI_STAGE_VERTEX = 3u,

    MALI_DRAW_NONE = 0u,
    MALI_DRAW_POINTS = 1u,
    MALI_DRAW_LINES = 2u,
    MALI_DRAW_LINE_STRIP = 4u,
    MALI_DRAW_TRIANGLES = 8u,
    MALI_DRAW_TRIANGLE_STRIP = 10u,

    MALI_INDEX_NONE = 0u,
    MALI_INDEX_UINT8 = 1u,
    MALI_INDEX_UINT16 = 2u,
    MALI_INDEX_UINT32 = 3u,

    MALI_FUNC_NEVER = 0u,
    MALI_FUNC_LESS = 1u,
    MALI_FUNC_EQUAL = 2u,
    MALI_FUNC_LEQUAL = 3u,
    MALI_FUNC_GREATER = 4u,
    MALI_FUNC_NOTEQUAL = 5u,
    MALI_FUNC_GEQUAL = 6u,
    MALI_FUNC_ALWAYS = 7u,

    MALI_STENCIL_KEEP = 0u,
    MALI_STENCIL_REPLACE = 1u,
    MALI_STENCIL_ZERO = 2u,
    MALI_STENCIL_INVERT = 3u,
    MALI_STENCIL_INCR_WRAP = 4u,
    MALI_STENCIL_DECR_WRAP = 5u,
    MALI_STENCIL_INCR_SAT = 6u,
    MALI_STENCIL_DECR_SAT = 7u,

    MALI_PIXEL_KILL_FORCE_EARLY = 0u,
    MALI_PIXEL_KILL_WEAK_EARLY = 2u,
    MALI_PIXEL_KILL_FORCE_LATE = 3u,

    MALI_BLOCK_NO_WRITE = 0u,
    MALI_BLOCK_U_TILED = 1u,
    MALI_BLOCK_LINEAR = 2u,

    MALI_CB_INT_R8G8B8A8 = 1u,
    MALI_CB_INT_R10G10B10A2 = 2u,
    MALI_CB_INT_R16F = 16u,
    MALI_CB_INT_RG16F = 17u,
    MALI_CB_INT_RGBA16F = 18u,
    MALI_CB_INT_RG11F_B10F = 20u,
    MALI_CB_INT_RAW8 = 32u,
    MALI_CB_INT_RAW16 = 33u,
    MALI_CB_INT_RAW32 = 34u,
    MALI_CB_INT_RAW64 = 35u,
    MALI_CB_INT_RAW128 = 36u,

    MALI_WB_RAW8 = 0u,
    MALI_WB_RAW16 = 1u,
    MALI_WB_RAW32 = 3u,
    MALI_WB_RAW64 = 5u,
    MALI_WB_RAW128 = 7u,
    MALI_WB_R8 = 16u,
    MALI_WB_R8G8 = 17u,
    MALI_WB_R8G8B8A8 = 19u,
    MALI_WB_R10G10B10A2 = 24u,
    MALI_WB_A2B10G10R10 = 25u,
    MALI_WB_R16F = 16u,
    MALI_WB_RG16F = 17u,
    MALI_WB_RGBA16F = 19u,
    MALI_WB_RG11F_B10F = 20u,

    MALI_ZS_D16 = 1u,
    MALI_ZS_D24 = 2u,
    MALI_ZS_D24S8 = 5u,
    MALI_ZS_D32 = 14u,
    MALI_S_S8 = 1u,

    MALI_Z_INT_D16 = 0u,
    MALI_Z_INT_D24 = 1u,
    MALI_Z_INT_D32 = 2u,

    MALI_BLEND_MODE_SHADER = 0u,
    MALI_BLEND_MODE_OPAQUE = 1u,
    MALI_BLEND_MODE_FIXED_FUNCTION = 2u,
    MALI_BLEND_MODE_OFF = 3u,

    /* Blend Operand A (2 bits) */
    MALI_BLEND_A_ZERO = 1u,
    MALI_BLEND_A_SRC = 2u,
    MALI_BLEND_A_DEST = 3u,
    /* Blend Operand B (2 bits) */
    MALI_BLEND_B_SRC_MINUS_DEST = 0u,
    MALI_BLEND_B_SRC_PLUS_DEST = 1u,
    MALI_BLEND_B_SRC = 2u,
    MALI_BLEND_B_DEST = 3u,
    /* Blend Operand C (3 bits) */
    MALI_BLEND_C_ZERO = 1u,
    MALI_BLEND_C_SRC = 2u,
    MALI_BLEND_C_DEST = 3u,
    MALI_BLEND_C_SRC_X_2 = 4u,
    MALI_BLEND_C_SRC_ALPHA = 5u,
    MALI_BLEND_C_DEST_ALPHA = 6u,
    MALI_BLEND_C_CONSTANT = 7u,

    /* Blend Internal Conversion Memory Formats (verified against Mesa v10.xml & pan_format.c) */
    MALI_PIXFMT_R11F_G11F_B10F = 89u,
    MALI_PIXFMT_R8UI = 131u,
    MALI_PIXFMT_R16UI = 132u,
    MALI_PIXFMT_R32UI = 133u,
    MALI_PIXFMT_RG8UI = 139u,
    MALI_PIXFMT_RG16UI = 140u,
    MALI_PIXFMT_RG32UI = 141u,
    MALI_PIXFMT_RGBA8UI = 155u,
    MALI_PIXFMT_RGBA16UI = 156u,
    MALI_PIXFMT_RGBA32UI = 157u,
    MALI_PIXFMT_R32F = 167u,
    MALI_PIXFMT_RG32F = 175u,
    MALI_PIXFMT_RGBA32F = 191u,
    MALI_PIXFMT_R8I = 195u,
    MALI_PIXFMT_R16I = 196u,
    MALI_PIXFMT_R32I = 197u,
    MALI_PIXFMT_R16F = 199u,
    MALI_PIXFMT_RG8I = 203u,
    MALI_PIXFMT_RG16I = 204u,
    MALI_PIXFMT_RG32I = 205u,
    MALI_PIXFMT_RG16F = 207u,
    MALI_PIXFMT_RGBA8I = 219u,
    MALI_PIXFMT_RGBA16I = 220u,
    MALI_PIXFMT_RGBA32I = 221u,
    MALI_PIXFMT_RGBA16F = 223u,
    MALI_PIXFMT_RGBA8_TB = 237u,
    MALI_PIXFMT_RGB10_A2_TB = 238u,
    MALI_PIXFMT_RGB10_A2UI = 71u,

    MALI_DEPTH_SRC_FIXED = 2u,
    MALI_DEPTH_SRC_SHADER = 3u,

    /* Component Swizzles (3 bits per lane: R=0, G=1, B=2, A=3, 0=4, 1=5) */
    MALI_SWIZZLE_RGBA = (0u << 0) | (1u << 3) | (2u << 6) | (3u << 9),
    MALI_SWIZZLE_BGRA = (2u << 0) | (1u << 3) | (0u << 6) | (3u << 9),
    MALI_SWIZZLE_R001 = (0u << 0) | (4u << 3) | (4u << 6) | (5u << 9),
    MALI_SWIZZLE_RG01 = (0u << 0) | (1u << 3) | (4u << 6) | (5u << 9),
    MALI_SWIZZLE_000A = (4u << 0) | (4u << 3) | (4u << 6) | (3u << 9),

    MALI_TIE_BREAK_MINUS_180_IN_0_OUT = 2u,
    MALI_TILE_ORDER_Z = 0u,
    MALI_FIFO_BASIC = 1u,
    MALI_FIFO_EXTENDED = 2u,
};

/* ---- CSF Instruction Encoders (v10.xml) ---- */
static inline uint64_t mali_cs_move48(uint8_t dst, uint64_t imm) {
    return (1ULL << 56) | ((uint64_t)dst << 48) | (imm & 0x0000FFFFFFFFFFFFULL);
}
static inline uint64_t mali_cs_move32(uint8_t dst, uint32_t imm) {
    return (2ULL << 56) | ((uint64_t)dst << 48) | (uint64_t)imm;
}
static inline uint64_t mali_cs_wait(uint8_t sb_mask) {
    return (3ULL << 56) | ((uint64_t)sb_mask << 16);
}
static inline uint64_t mali_cs_set_sb_entry(uint8_t ep_slot, uint8_t other_slot) {
    return (23ULL << 56) | (uint64_t)(ep_slot & 7u) | ((uint64_t)(other_slot & 7u) << 4);
}
/* REQ_RESOURCE: bit 0=compute, bit 1=fragment, bit 2=tiler, bit 3=idvs */
static inline uint64_t mali_cs_req_resource(uint32_t mask) {
    return (34ULL << 56) | (uint64_t)(mask & 0xFu);
}
static inline uint64_t mali_cs_flush_cache2(uint8_t l2_mode, uint8_t lsc_mode, uint8_t other_mode,
                                            uint8_t wait_mask, uint8_t flush_id_reg, uint8_t sig_slot) {
    return (36ULL << 56) | ((uint64_t)(sig_slot & 7u) << 48) | ((uint64_t)flush_id_reg << 40) |
           ((uint64_t)wait_mask << 16) | ((uint64_t)(other_mode & 3u) << 8) |
           ((uint64_t)(lsc_mode & 3u) << 4) | (uint64_t)(l2_mode & 3u);
}
/* CS RUN_IDVS (opcode 6):
 *   varying uses SRT_0/FAU_0/SPD_1/TSD_0; fragment uses SRT_2/FAU_2/SPD_2/TSD_0. */
static inline uint64_t mali_cs_run_idvs(uint32_t flags_override, bool malloc_enable, bool frag_srt2) {
    return (6ULL << 56) | (frag_srt2 ? (1ULL << 38) : 0ULL) | (malloc_enable ? (1ULL << 33) : 0ULL) |
           (uint64_t)flags_override;
}
static inline uint64_t mali_cs_finish_tiling(void) {
    return (9ULL << 56);
}
static inline uint64_t mali_cs_run_fragment(bool enable_tem, uint8_t tile_order) {
    return (7ULL << 56) | ((uint64_t)(tile_order & 0xFu) << 4) | (enable_tem ? 1ULL : 0ULL);
}

/* ---- Helper: float bits ---- */
static inline uint32_t mali_f32_bits(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static inline uint32_t mali_log2_u32(uint32_t v) {
    return v ? (31u - (uint32_t)__builtin_clz(v)) : 0u;
}

/* Compute valid 8-level hierarchy mask for fb_width x fb_height (pan_tiler.c). */
static inline uint32_t mali_tiler_hierarchy_mask(uint32_t w, uint32_t h) {
    uint32_t dim = (w > h) ? w : h;
    if (dim <= 16u) return 1u;
    uint32_t log2_ceil = mali_log2_u32(dim - 1u) + 1u;
    if (log2_ceil < 4u) log2_ceil = 4u;
    if (log2_ceil > 11u) log2_ceil = 11u; /* up to 8 levels (16..2048 px) */
    const uint32_t levels = log2_ceil - 4u + 1u;
    return (1u << levels) - 1u;
}

/* ---- Descriptor Packing (exact v10.xml word layouts) ---- */

static inline uint16_t mali_preload_r48_63(uint64_t preload_mask) {
    return (uint16_t)(preload_mask >> 48);
}

/* Shader Program Descriptor (32 B, align 32).
 * stage: MALI_STAGE_COMPUTE(1), MALI_STAGE_FRAGMENT(2), MALI_STAGE_VERTEX(3).
 * reg_alloc: 0=32 regs, 1=64 regs. */
static inline void mali_pack_spd(uint32_t out[8], uint32_t stage, uint64_t binary_va, uint16_t preload_r48_63,
                                 uint8_t reg_alloc, bool requires_helper_threads) {
    memset(out, 0, 32u);
    out[0] = (MALI_DESC_SHADER & 0xFu) | ((stage & 0xFu) << 4) |
             ((stage == MALI_STAGE_FRAGMENT && requires_helper_threads) ? (1u << 28) : 0u) |
             ((uint32_t)(reg_alloc & 3u) << 30);
    out[1] = (uint32_t)preload_r48_63;
    out[2] = (uint32_t)(binary_va & 0xFFFFFFFFULL);
    out[3] = (uint32_t)(binary_va >> 32);
}

/* Local Storage Descriptor (32 B, align 64, v10.xml:1547-1556 & pan_desc.c:1008-1011).
 * On Valhall v10, packed TLS mode (Address Mode = 1) stores tls_base_va >> 8. */
static inline void mali_pack_tsd(uint32_t out[8], uint32_t tls_log2_size, uint64_t tls_base_va) {
    memset(out, 0, 32u);
    out[1] = 31u; /* MALI_LOCAL_STORAGE_NO_WORKGROUP_MEM = log2(0x80000000) = 31 */
    if (tls_base_va != 0ULL) {
        const uint64_t shifted = tls_base_va >> 8;
        out[0] = tls_log2_size & 0x1Fu;
        out[2] = (uint32_t)(shifted & 0xFFFFFFFFULL);
        out[3] = (uint32_t)((shifted >> 32) & 0xFFFFULL) | (1u << 28); /* MALI_ADDRESS_MODE_PACKED */
    }
}

/* Tiler Heap Descriptor (32 B, align 32).
 * chunk_va must be 4 KiB aligned; first 64 bytes of chunk must be zeroed before each pass. */
static inline void mali_pack_tiler_heap(uint32_t out[8], uint64_t chunk_va, uint32_t chunk_size) {
    memset(out, 0, 32u);
    out[0] = (MALI_DESC_BUFFER & 0xFu) | ((MALI_BUF_TILER_HEAP & 0xFu) << 4);
    out[1] = chunk_size & ~0xFFFu;
    out[2] = (uint32_t)(chunk_va & 0xFFFFFFFFULL);
    out[3] = (uint32_t)(chunk_va >> 32);
    const uint64_t bottom = chunk_va + 64ULL;
    const uint64_t top = chunk_va + (uint64_t)(chunk_size & ~0xFFFu);
    out[4] = (uint32_t)(bottom & 0xFFFFFFFFULL);
    out[5] = (uint32_t)(bottom >> 32);
    out[6] = (uint32_t)(top & 0xFFFFFFFFULL);
    out[7] = (uint32_t)(top >> 32);
}

/* Tiler Context Descriptor (128 B = 32 words, align 64).
 * geom_buf_va must be 4 KiB aligned; geom_buf_size is 65536 (64 KiB) by default. */
static inline void mali_pack_tiler_ctx(uint32_t out[32], uint32_t fb_width, uint32_t fb_height,
                                       uint32_t hierarchy_mask, uint64_t heap_desc_va, uint64_t geom_buf_va,
                                       uint32_t geom_buf_size, bool first_provoking_vertex) {
    memset(out, 0, 128u);
    /* words 0..1: Polygon List = 0 (hardware allocates from Tiler Heap) */
    out[2] = (hierarchy_mask & 0x1FFFu) | (first_provoking_vertex ? (1u << 18) : 0u);
    out[3] = ((fb_width - 1u) & 0xFFFFu) | (((fb_height - 1u) & 0xFFFFu) << 16);
    out[4] = 0u; /* layer_count - 1 = 0 (1 layer), layer_offset = 0 */
    out[6] = (uint32_t)(heap_desc_va & 0xFFFFFFFFULL);
    out[7] = (uint32_t)(heap_desc_va >> 32);
    const uint64_t geom = (geom_buf_va & ~0xFFFULL) | (((uint64_t)geom_buf_size >> 12) & 0xFFFULL);
    out[8] = (uint32_t)(geom & 0xFFFFFFFFULL);
    out[9] = (uint32_t)(geom >> 32);
    /* words 10..13 (completed_top/bottom) and 24..31 (private state) zeroed */
}

/* Sample Positions LUT for Single-Sampled mode (256 B, align 64, pan_samples.c).
 * SAMPLE4(0,0) = ((0+8)*16, (0+8)*16) = (0x0080, 0x0080). */
static inline void mali_pack_sample_positions_1x(uint32_t out[64]) {
    memset(out, 0, 256u);
    const uint32_t center = 0x00800080u;
    out[0] = center;  /* positions[0] */
    out[32] = center; /* origin */
}

/* Framebuffer Parameters (128 B = 64 B params + 64 B padding, align 64). */
typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bound_min_x;
    uint32_t bound_min_y;
    uint32_t bound_max_x;
    uint32_t bound_max_y;
    uint32_t effective_tile_px; /* e.g. 256 (16x16), 128, 64 */
    uint32_t rt_count;          /* 1..8 */
    uint32_t color_buf_alloc_B; /* 1024-byte aligned */
    uint64_t sample_pos_va;
    uint64_t tiler_ctx_va;
    bool has_zs_crc_ext;
    bool z_write_enable;
    bool s_write_enable;
    uint32_t z_internal_fmt; /* MALI_Z_INT_D24 / MALI_Z_INT_D32 */
    float z_clear;
    uint8_t s_clear;
} MaliFbdParams;

static inline void mali_pack_fbd(uint32_t out[32], const MaliFbdParams *p) {
    memset(out, 0, 128u);
    out[4] = (uint32_t)(p->sample_pos_va & 0xFFFFFFFFULL);
    out[5] = (uint32_t)(p->sample_pos_va >> 32);
    out[8] = ((p->width - 1u) & 0xFFFFu) | (((p->height - 1u) & 0xFFFFu) << 16);
    out[9] = (p->bound_min_x & 0xFFFFu) | ((p->bound_min_y & 0xFFFFu) << 16);
    out[10] = (p->bound_max_x & 0xFFFFu) | ((p->bound_max_y & 0xFFFFu) << 16);
    const uint32_t tile_log2 = mali_log2_u32(p->effective_tile_px);
    const uint32_t alloc_kb = (p->color_buf_alloc_B >> 10) & 0xFFu;
    out[11] = (0u << 0) /* sample_count = log2(1) = 0 */ | (0u << 3) /* single-sampled */ |
              (MALI_TIE_BREAK_MINUS_180_IN_0_OUT << 6) | ((tile_log2 & 0xFu) << 9) |
              (1u << 15) /* point_sprite_coord_origin_max_y */ |
              (((p->rt_count - 1u) & 0xFu) << 19) | (alloc_kb << 24);
    out[12] = (uint32_t)p->s_clear | (p->s_write_enable ? (1u << 8) : 0u) |
              ((p->z_internal_fmt & 3u) << 16) | (p->z_write_enable ? (1u << 18) : 0u) |
              (p->has_zs_crc_ext ? (1u << 21) : 0u);
    out[13] = mali_f32_bits(p->z_clear);
    out[14] = (uint32_t)(p->tiler_ctx_va & 0xFFFFFFFFULL);
    out[15] = (uint32_t)(p->tiler_ctx_va >> 32);
}

static inline uint64_t mali_make_fbd_pointer(uint64_t fbd_va, uint32_t rt_count, bool has_zs_crc_ext) {
    return (fbd_va & ~0x3FULL) | 1ULL | (has_zs_crc_ext ? (1ULL << 1) : 0ULL) |
           (((uint64_t)(rt_count - 1u) & 0xFULL) << 2);
}

/* Linear RGB Render Target Descriptor (64 B = 16 words, align 64). */
typedef struct {
    uint32_t internal_buf_off_B;
    uint32_t internal_fmt;  /* MALI_CB_INT_* */
    uint32_t writeback_fmt; /* MALI_WB_* */
    uint32_t swizzle;       /* MALI_SWIZZLE_* */
    bool write_enable;
    bool srgb;
    bool clean_tile_write;
    uint64_t base_va;
    uint32_t row_stride;
    uint32_t surface_stride;
    uint32_t clear[4];
} MaliRgbRtParams;

static inline void mali_pack_rgb_rt(uint32_t out[16], const MaliRgbRtParams *r) {
    memset(out, 0, 64u);
    out[0] = (((r->internal_buf_off_B >> 4) & 0xFFFu) << 4) | ((r->internal_fmt & 0x3Fu) << 26);
    out[1] = (r->write_enable ? 1u : 0u) | ((r->writeback_fmt & 0x1Fu) << 3) |
             ((r->write_enable ? MALI_BLOCK_LINEAR : MALI_BLOCK_U_TILED) << 8) |
             (r->srgb ? (1u << 14) : 0u) | (1u << 15) /* dithering */ |
             ((r->swizzle & 0xFFFu) << 16) | (r->clean_tile_write ? (1u << 31) : 0u);
    out[8] = (uint32_t)(r->base_va & 0xFFFFFFFFULL);
    out[9] = (uint32_t)(r->base_va >> 32);
    out[10] = r->row_stride;
    out[11] = r->surface_stride;
    out[12] = r->clear[0];
    out[13] = r->clear[1];
    out[14] = r->clear[2];
    out[15] = r->clear[3];
}

/* Linear ZS CRC Extension Descriptor (64 B = 16 words, align 64). */
static inline void mali_pack_zs_linear(uint32_t out[16], uint32_t z_fmt, uint64_t z_va, uint32_t z_row_stride,
                                       uint32_t z_surf_stride, bool clean_tile_write, uint32_t s_fmt, uint64_t s_va,
                                       uint32_t s_row_stride, uint32_t s_surf_stride) {
    memset(out, 0, 64u);
    if (z_fmt) {
        out[0] |= (z_fmt & 0xFu) | (MALI_BLOCK_LINEAR << 4) | (clean_tile_write ? (1u << 31) : 0u);
        out[8] = (uint32_t)(z_va & 0xFFFFFFFFULL);
        out[9] = (uint32_t)(z_va >> 32);
        out[10] = z_row_stride;
        out[11] = z_surf_stride;
    }
    if (s_fmt) {
        out[0] |= ((s_fmt & 0xFu) << 16) | (MALI_BLOCK_LINEAR << 20) | (clean_tile_write ? (1u << 31) : 0u);
        out[12] = (uint32_t)(s_va & 0xFFFFFFFFULL);
        out[13] = (uint32_t)(s_va >> 32);
        out[14] = s_row_stride;
        out[15] = s_surf_stride;
    }
}

/* Blend Function (12 bits): A + B * C (v10.xml:1014-1022). */
static inline uint32_t mali_pack_blend_fn(uint32_t a, bool neg_a, uint32_t b, bool neg_b, uint32_t c, bool inv_c) {
    return (a & 3u) | (neg_a ? (1u << 3) : 0u) | ((b & 3u) << 4) | (neg_b ? (1u << 7) : 0u) |
           ((c & 7u) << 8) | (inv_c ? (1u << 11) : 0u);
}

/* Blend Descriptor (16 B = 4 words, align 64 for array base).
 * Returns the 64-bit internal blend word (words 2..3) for FS FAU push sysval `blend_descs[rt]`. */
static inline uint64_t mali_pack_blend_opaque(uint32_t out[4], uint32_t rt_idx, uint32_t conv_mem_fmt,
                                              bool srgb) {
    memset(out, 0, 16u);
    /* Opaque: SRC * 1 + 0 -> A=ZERO, B=SRC, C=ZERO(inv=1 => 1), color_mask=0xF */
    const uint32_t fn = mali_pack_blend_fn(MALI_BLEND_A_ZERO, false, MALI_BLEND_B_SRC, false, MALI_BLEND_C_ZERO, true);
    out[0] = (1u << 9) /* enable */ | (srgb ? (1u << 10) : 0u) | (1u << 11) /* round_to_fb_precision */;
    out[1] = fn | (fn << 12) | (0xFu << 28);
    out[2] = MALI_BLEND_MODE_OPAQUE | (3u << 3) /* num_comps-1 = 3 (4 comps) */ | ((rt_idx & 0xFu) << 16);
    out[3] = conv_mem_fmt & 0x3FFFFFu;
    return (uint64_t)out[2] | ((uint64_t)out[3] << 32);
}

static inline uint64_t mali_pack_blend_ff(uint32_t out[4], uint32_t rt_idx, uint32_t conv_mem_fmt, bool srgb,
                                          uint32_t rgb_fn, uint32_t alpha_fn, uint8_t color_mask,
                                          uint16_t blend_const, bool load_dest) {
    memset(out, 0, 16u);
    out[0] = (load_dest ? 1u : 0u) | (1u << 9) /* enable */ | (srgb ? (1u << 10) : 0u) |
             (1u << 11) /* round_to_fb_precision */ | ((uint32_t)blend_const << 16);
    out[1] = (rgb_fn & 0xFFFu) | ((alpha_fn & 0xFFFu) << 12) | ((uint32_t)(color_mask & 0xFu) << 28);
    out[2] = MALI_BLEND_MODE_FIXED_FUNCTION | (3u << 3) /* 4 comps */ | ((rt_idx & 0xFu) << 16);
    out[3] = conv_mem_fmt & 0x3FFFFFu;
    return (uint64_t)out[2] | ((uint64_t)out[3] << 32);
}

static inline uint64_t mali_pack_blend_off(uint32_t out[4], uint32_t rt_idx, uint32_t conv_mem_fmt) {
    memset(out, 0, 16u);
    out[2] = MALI_BLEND_MODE_OFF | (3u << 3) | ((rt_idx & 0xFu) << 16);
    out[3] = conv_mem_fmt & 0x3FFFFFu;
    return (uint64_t)out[2] | ((uint64_t)out[3] << 32);
}

static inline uint64_t mali_pack_blend_ff_ex(uint32_t out[4], uint32_t rt_idx, uint32_t conv_mem_fmt, bool srgb,
                                             bool raw_conv, uint32_t num_comps, bool alpha_to_one, uint32_t rgb_fn,
                                             uint32_t alpha_fn, uint8_t color_mask, uint16_t blend_const,
                                             bool load_dest, bool opaque_mode) {
    memset(out, 0, 16u);
    const uint32_t nc = (num_comps >= 1u && num_comps <= 4u) ? (num_comps - 1u) : 3u;
    if (color_mask == 0u) return mali_pack_blend_off(out, rt_idx, conv_mem_fmt);
    out[0] = (load_dest ? 1u : 0u) | (alpha_to_one ? (1u << 8) : 0u) | (1u << 9) /* enable */ |
             (srgb ? (1u << 10) : 0u) | (!raw_conv ? (1u << 11) : 0u) /* round_to_fb_precision */ |
             ((uint32_t)blend_const << 16);
    out[1] = (rgb_fn & 0xFFFu) | ((alpha_fn & 0xFFFu) << 12) | ((uint32_t)(color_mask & 0xFu) << 28);
    out[2] = (opaque_mode ? MALI_BLEND_MODE_OPAQUE : MALI_BLEND_MODE_FIXED_FUNCTION) | (nc << 3) |
             ((rt_idx & 0xFu) << 16);
    out[3] = (conv_mem_fmt & 0x3FFFFFu) | (raw_conv ? (1u << 22) : 0u);
    return (uint64_t)out[2] | ((uint64_t)out[3] << 32);
}

/* Full Depth/Stencil Descriptor (32 B = 8 words, align 32, v10.xml:2109-2137). */
typedef struct {
    uint8_t front_func, front_sfail, front_dfail, front_dpass;
    uint8_t front_wmask, front_vmask, front_ref;
    uint8_t back_func, back_sfail, back_dfail, back_dpass;
    uint8_t back_wmask, back_vmask, back_ref;
    bool stencil_enable;
    bool stencil_from_shader;
    uint8_t depth_func;
    bool depth_write;
    bool depth_cull;
    bool depth_clamp_bounds;
    bool depth_from_shader;
    bool depth_bias_enable;
    float depth_units;
    float depth_factor;
    float depth_bias_clamp;
} MaliDepthStencilParams;

static inline void mali_pack_depth_stencil_full(uint32_t out[8], const MaliDepthStencilParams *p) {
    memset(out, 0, 32u);
    out[0] = MALI_DESC_DEPTH_STENCIL | ((uint32_t)(p->front_func & 7u) << 4) |
             ((uint32_t)(p->front_sfail & 7u) << 7) | ((uint32_t)(p->front_dfail & 7u) << 10) |
             ((uint32_t)(p->front_dpass & 7u) << 13) | ((uint32_t)(p->back_func & 7u) << 16) |
             ((uint32_t)(p->back_sfail & 7u) << 19) | ((uint32_t)(p->back_dfail & 7u) << 22) |
             ((uint32_t)(p->back_dpass & 7u) << 25) | (p->stencil_from_shader ? (1u << 30) : 0u) |
             (p->stencil_enable ? (1u << 31) : 0u);
    out[1] = (uint32_t)p->front_wmask | ((uint32_t)p->back_wmask << 8) | ((uint32_t)p->front_vmask << 16) |
             ((uint32_t)p->back_vmask << 24);
    out[2] = (uint32_t)p->front_ref | ((uint32_t)p->back_ref << 8);
    const uint32_t dsrc = p->depth_from_shader ? MALI_DEPTH_SRC_SHADER : MALI_DEPTH_SRC_FIXED;
    const uint32_t dclamp = p->depth_clamp_bounds ? 2u : 1u;
    out[4] = (p->depth_cull ? (1u << 22) : 0u) | (dclamp << 23) | (dsrc << 25) |
             (p->depth_write ? (1u << 27) : 0u) | (p->depth_bias_enable ? (1u << 28) : 0u) |
             ((uint32_t)(p->depth_func & 7u) << 29);
    if (p->depth_bias_enable) {
        out[5] = mali_f32_bits(p->depth_units);
        out[6] = mali_f32_bits(p->depth_factor);
        out[7] = mali_f32_bits(p->depth_bias_clamp);
    }
}

/* Simple Depth/Stencil Descriptor (32 B = 8 words, align 32). */
static inline void mali_pack_depth_stencil(uint32_t out[8], uint32_t depth_func, bool depth_write,
                                           bool depth_cull) {
    MaliDepthStencilParams p;
    memset(&p, 0, sizeof(p));
    p.depth_func = (uint8_t)depth_func;
    p.depth_write = depth_write;
    p.depth_cull = depth_cull;
    mali_pack_depth_stencil_full(out, &p);
}

/* Primitive Flags word for MALI_IDVS_SR_TILER_FLAGS (v10.xml:1109-1124). */
static inline uint32_t mali_pack_primitive_flags_ex(uint32_t draw_mode, uint32_t index_type, bool secondary_shader,
                                                    bool depth_clip, bool prim_restart, bool point_size_fp16,
                                                    bool extended_fifo) {
    return (draw_mode & 0xFu) | ((index_type & 7u) << 8) | (point_size_fp16 ? (2u << 11) : 0u) |
           (depth_clip ? ((1u << 16) | (1u << 17)) : 0u) | (secondary_shader ? (1u << 18) : 0u) |
           (prim_restart ? (1u << 19) : 0u) | ((extended_fifo ? MALI_FIFO_EXTENDED : MALI_FIFO_BASIC) << 22);
}

static inline uint32_t mali_pack_primitive_flags(uint32_t draw_mode, uint32_t index_type, bool secondary_shader,
                                                 bool depth_clip) {
    return mali_pack_primitive_flags_ex(draw_mode, index_type, secondary_shader, depth_clip, false, false, false);
}

/* Scissor Box (64-bit value for MALI_IDVS_SR_SCISSOR_BOX, inclusive max). */
static inline uint64_t mali_pack_scissor(uint16_t min_x, uint16_t min_y, uint16_t max_x, uint16_t max_y) {
    const uint32_t lo = (uint32_t)min_x | ((uint32_t)min_y << 16);
    const uint32_t hi = (uint32_t)max_x | ((uint32_t)max_y << 16);
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

/* DCD Flags 0 / 1 / 2 (v10.xml:2148-2179). Never set allow_primitive_reorder (bit 6), which
 * breaks API draw order when blended and depth-tested draws overlap. */
static inline uint32_t mali_pack_dcd0(uint32_t pixel_kill, uint32_t zs_update, bool allow_fpk, bool front_ccw,
                                      bool cull_front, bool cull_back) {
    return (allow_fpk ? 3u : 2u) /* allow_fpk_to_kill only when opaque; allow_to_be_killed=1 */ |
           ((pixel_kill & 3u) << 2) | ((zs_update & 3u) << 4) | (front_ccw ? (1u << 16) : 0u) |
           (cull_front ? (1u << 17) : 0u) | (cull_back ? (1u << 18) : 0u) | (1u << 23) /* scissor_to_bbox */;
}

static inline uint32_t mali_pack_dcd1(uint16_t sample_mask, uint8_t rt_mask) {
    return (uint32_t)sample_mask | ((uint32_t)rt_mask << 16);
}

static inline uint32_t mali_pack_dcd2(uint16_t read_mask, uint16_t write_mask) {
    return (uint32_t)(read_mask & 0xFFFu) | ((uint32_t)(write_mask & 0xFFFu) << 12);
}

#ifdef __cplusplus
}
#endif
