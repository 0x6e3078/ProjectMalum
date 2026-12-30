// SPDX-License-Identifier: MIT
#pragma once
/* Adapter preparing NIR emitted by malum-air2v3d (mf_air_to_nir) for Mesa Gallium Panfrost
 * (ARM Mali-G610 / Valhall v10).
 *
 * Bridges the minimal differences between air2nir's V3D-origin conventions and Gallium Panfrost:
 *  - Remaps sparse Metal UBO indices (0..30 + MF_AIR_IB_PARAM_UBO=31) into dense Gallium UBO
 *    slots 1..PAN_MAX_CONST_BUFFERS-2 (overflowing any excess read-only UBOs to SSBO slots). Slot 0
 *    is GL's default uniform block: Panfrost reads it with the CPU at draw time and drops the whole
 *    UBO table when a GPU buffer is bound there. Only the parameter block, always CPU data, uses it.
 *  - Rewrites V3D's load_tlb_color_brcm (Metal [[color(n)]] framebuffer fetch) into Gallium
 *    Panfrost's standard fb_fetch_output variable load (lowered to Valhall LD_TILE).
 *  - Lowers compute MF_AIR_GROUP_PARAM_OFF to nir_load_workgroup_size and MF_AIR_TG_PARAM_OFF
 *    to explicit shared-memory byte offsets after static shared_size.
 *  - Optionally guards dispatchThreads grids against out-of-bounds threads using the grid
 *    uvec3 at MF_AIR_GRID_PARAM_OFF in the parameter UBO.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nir_shader;

enum {
    MALI_AIR_MAX_UBOS = 16u,   /* PAN_MAX_CONST_BUFFERS */
    MALI_AIR_MAX_SSBOS = 16u,  /* pan_screen.c max_shader_buffers */
    MALI_AIR_MAX_IMAGES = 64u, /* PIPE_MAX_SHADER_IMAGES */
    MALI_AIR_PARAM_SLOT = 31u, /* MF_AIR_IB_PARAM_UBO */
};

struct mali_air_binding_map {
    /* Gallium UBO index [0..ubo_count-1] -> Metal buffer slot (0..30) or MALI_AIR_PARAM_SLOT (31). */
    uint8_t ubo_metal_slot[MALI_AIR_MAX_UBOS];
    uint8_t ubo_count;
    int8_t param_ubo_idx; /* dense Gallium UBO index holding MF_AIR_IB_PARAM_UBO, or -1 */

    /* Gallium SSBO index [0..ssbo_count-1] -> Metal buffer slot (0..30). */
    uint8_t ssbo_metal_slot[MALI_AIR_MAX_SSBOS];
    uint8_t ssbo_count;
    uint32_t ssbo_write_mask; /* bit i: dense SSBO i may be written by the shader */

    /* Bitmasks of bound Metal resource slots (1:1 with Gallium on Valhall). */
    uint32_t texture_mask; /* 0..15 */
    uint32_t sampler_mask; /* 0..23 (16..23 are Metal inline constexpr samplers) */
    uint32_t image_mask;   /* 0..15: textures used as storage images */
    /* A Gallium image is one mip level, so each level a shader names has an image of its own. */
    struct {
        uint8_t texture, level;
    } image[MALI_AIR_MAX_IMAGES];
    uint8_t image_count;
    uint32_t vs_attr_mask; /* VERT_ATTRIB_GENERIC0+loc bits live in VS, matching driver_location order */
    uint32_t fb_fetch_mask;
    uint32_t total_shared_bytes;
};

struct mali_air_cs_config {
    uint32_t local_size[3]; /* 0 = keep shader default / variable */
    bool variable_local_size;
    bool bounded_grid;      /* guard global_id < grid (uvec3 at MF_AIR_GRID_PARAM_OFF) */
    uint32_t tg_len[31];    /* setThreadgroupMemoryLength:atIndex: (bytes) */
    uint32_t imageblock[2]; /* pixels, only with imageblock_pixel_bytes */
    uint32_t imageblock_base, imageblock_pixel_bytes; /* mf_air_info */
};

/* Gives the kernel its imageblock memory and turns the marked writes to textures into real ones. */
bool mali_lower_imageblock(struct nir_shader *nir, const struct mali_air_cs_config *cfg, char *err,
                           size_t err_size);

/* Prepare a cloned or owned NIR shader produced by mf_air_to_nir() for Gallium Panfrost.
 * cs_cfg may be NULL for vertex/fragment shaders. Returns true on success. */
bool mali_air_prepare_nir(struct nir_shader *nir, const struct mali_air_cs_config *cs_cfg,
                          struct mali_air_binding_map *out_map, char *err, size_t err_size);

#ifdef __cplusplus
}
#endif
