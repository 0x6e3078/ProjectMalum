// SPDX-License-Identifier: MIT
#pragma once
/* Internal shared types between mfrp_mali_compile.cpp and mfrp_mali.cpp
 * (Radxa ROCK 5B / RK3588 ARM Mali-G610 MP4 Valhall Gen 10 3D Render Pipeline).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "mali_3d_desc.h"
#include "mfv3d.h"

#ifdef __cplusplus
extern "C" {
#endif

struct nir_shader;

#define MALI_3D_GPU_ID 0xA8670005ULL
#define MALI_3D_ARCH 10u
#define MALI_3D_MAX_UBOS 96u
#define MALI_3D_MAX_ATTRS 16u
#define MALI_3D_MAX_FAU_WORDS 64u

typedef struct {
    uint64_t va;
    uint32_t size;
    uint32_t pad;
} Mali3dBinding;

typedef struct {
    uint64_t base_va;
    uint32_t stride;
    uint32_t divisor; /* 0 = per-vertex, >0 = per-instance step_rate */
    uint32_t limit_bytes;
    uint32_t pad[3];
} Mali3dVattrDesc;

/* Vertex Shader FAU push constants (64 B = 16 u32s = 8 FAU slots). */
typedef struct {
    uint64_t table_va;      /* 96 x Mali3dBinding */
    uint64_t vattr_va;      /* 16 x Mali3dVattrDesc */
    float vp_scale[3];      /* (w/2, -h/2, zmax-zmin) */
    float vp_offset[3];     /* (x + w/2, y + h/2, zmin) */
    int32_t base_vertex;
    uint32_t base_instance;
    uint32_t first_vertex;
    uint32_t pad;
} Mali3dVsPush;

/* Fragment Shader FAU push constants (32 B = 8 u32s = 4 FAU slots). */
typedef struct {
    uint64_t table_va;   /* 96 x Mali3dBinding */
    uint64_t pad;        /* preload: row_stride in low 32 bits */
    float blend_color[4];
} Mali3dFsPush;

typedef struct {
    uint32_t handle;
    uint64_t gpu_va;
    uint8_t *cpu;
    uint64_t size;
} Mali3dBo;

typedef struct {
    uint32_t internal_fmt;  /* MALI_CB_INT_* */
    uint32_t writeback_fmt; /* MALI_WB_* */
    uint32_t swizzle;       /* MALI_SWIZZLE_* */
    uint32_t conv_mem_fmt;  /* 22-bit Pixel Format for Blend / load_tile_pan */
    uint8_t cpp;            /* bytes per pixel in linear memory */
    uint8_t num_comps;      /* 1..4 */
    bool srgb;
    bool is_raw;
    bool is_float;
    bool is_int;
    bool supported;
} Mali3dRtFmtInfo;

typedef struct {
    Mali3dBo vs_bo;
    Mali3dBo fs_bo;
    uint32_t vs_size;
    uint32_t fs_size;
    uint32_t vs_secondary_offset;
    bool vs_has_secondary;
    bool vs_needs_extended_fifo;
    bool vs_writes_point_size;
    uint32_t vary_size;

    uint16_t vs_preload;
    uint16_t vs_sec_preload;
    uint16_t fs_preload;
    uint8_t vs_reg_alloc;
    uint8_t vs_sec_reg_alloc;
    uint8_t fs_reg_alloc;
    uint32_t vs_tls_size;
    uint32_t fs_tls_size;

    uint32_t vs_fau_slots;
    uint32_t vs_fau_words;
    uint32_t vs_fau_consts[MALI_3D_MAX_FAU_WORDS];
    uint8_t vs_fau_const_mask[(MALI_3D_MAX_FAU_WORDS + 7u) / 8u];

    uint32_t fs_fau_slots;
    uint32_t fs_fau_words;
    uint32_t fs_fau_consts[MALI_3D_MAX_FAU_WORDS];
    uint8_t fs_fau_const_mask[(MALI_3D_MAX_FAU_WORDS + 7u) / 8u];

    bool fs_writes_depth;
    bool fs_writes_stencil;
    bool fs_can_discard;
    bool fs_can_early_z;
    bool fs_can_fpk;
    bool fs_reads_frag_coord;
    bool fs_reads_point_coord;
    bool fs_reads_outputs;
    bool fs_requires_helpers;
    bool alpha_to_one;
    bool alpha_to_coverage;

    uint32_t nrt;
    enum mf_format rt_fmt[MF_MAX_RTS];
    uint32_t nattrs;
    uint8_t attr_loc[MALI_3D_MAX_ATTRS];
    uint8_t attr_type[MALI_3D_MAX_ATTRS];
    uint8_t attr_comps[MALI_3D_MAX_ATTRS];
} Mali3dProg;

/* Shared RT format, clear-color, and blend/enum helpers (defined in mfrp_mali_formats.cpp). */
Mali3dRtFmtInfo mali_3d_rt_fmt_info(enum mf_format fmt);
void mali_3d_pack_clear_color(enum mf_format fmt, const double clear[4], uint32_t out[4]);
uint8_t mali_3d_v3d_stencil(uint8_t op);
uint32_t mali_3d_v3d_prim(uint8_t prim);
uint32_t mali_3d_pack_v3d_blend_chan(uint8_t mode, uint8_t src_f, uint8_t dst_f, bool is_alpha);
bool mali_3d_blend_can_ff(enum mf_format fmt, uint8_t mode, uint8_t src_f, uint8_t dst_f, bool is_alpha);
bool mali_3d_blend_reads_dest(const struct mf_draw_rt *rt);
uint32_t mali_3d_mf_to_pipe_format(enum mf_format fmt);

/* Shared Mali BO helpers (exposed from mfcs_mali.cpp). */
uint32_t mf_mali_get_conn(void);
uint32_t mf_mali_get_core_id_range(void);
bool mf_mali_bo_alloc_raw(uint32_t conn, uint64_t bytes, uint32_t flags, bool need_map, Mali3dBo *out);
void mf_mali_bo_free_raw(uint32_t conn, Mali3dBo *bo);

/* Compile internal fullscreen preload shader (color RT linear LOAD or D32F depth LOAD). */
bool mali_3d_compile_preload(uint32_t conn, enum mf_format fmt, uint32_t rt_idx, bool is_depth, Mali3dProg *out);

/* Host-testable Valhall Gen 10 VS+FS compilation (no IOKit BO allocation). */
typedef struct {
    uint64_t *vs_code;
    uint32_t vs_bytes;
    uint64_t *fs_code;
    uint32_t fs_bytes;
    uint32_t vary_size;
    uint32_t vs_secondary_offset;
    bool vs_has_secondary;
    uint16_t vs_preload;
    uint16_t vs_sec_preload;
    uint16_t fs_preload;
    uint32_t vs_work_regs;
    uint32_t fs_work_regs;
    bool fs_reads_outputs;
    bool fs_can_discard;
    bool fs_writes_depth;
} Mali3dCompileResult;

bool mf_mali_render_compile_host(struct nir_shader *vs, struct nir_shader *fs, uint32_t nattrs,
                                 const uint8_t *attr_loc, const uint8_t *attr_type, const uint8_t *attr_comps,
                                 const enum mf_format *rt_fmt, uint32_t nrt, const struct mf_fs_ms *ms,
                                 Mali3dCompileResult *res, FILE *log);

#ifdef __cplusplus
}
#endif
