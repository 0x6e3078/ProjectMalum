/* SPDX-License-Identifier: MIT */
/* What the Mali driver gets of a shader: air2nir.c with air.patch, then mali_air_prepare_nir(). Nothing is
 * compiled for the GPU here.
 *
 * Usage: rk3588_mali_air_test <fs_builtins.air> <vs_ids.air> <cs_levels.air> <cs_block.air>
 *        <fs_fbfetch.air> <cs_tile.air> <fs_two_sources.air>
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "air2nir.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "mali_air_nir.h"
#include "mfcs.h"

#include "rk3588_mali_test.h"

/* Real writes to a 2D image, or -1 if a marked imageblock write is left, which the driver would lose. */
static int image_writes(struct nir_shader *nir) {
    int writes = 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_image_store) continue;
                if (nir_intrinsic_image_dim(in) != GLSL_SAMPLER_DIM_2D) return -1;
                writes++;
            }
        }
    }
    return writes;
}

/* ALU instructions whose operands of open size differ in size. Panfrost gives such operands the wrong bits;
 * nir_validate would find them, but the driver library is built without it. */
static unsigned mixed_sizes(struct nir_shader *nir) {
    unsigned found = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                const nir_alu_instr *alu = nir_instr_as_alu(instr);
                const nir_op_info *info = &nir_op_infos[alu->op];
                unsigned bits = 0u;
                bool mixed = false;
                for (unsigned i = 0u; i < info->num_inputs; ++i) {
                    if (nir_alu_type_get_type_size(info->input_types[i])) continue;
                    const unsigned src = nir_src_bit_size(alu->src[i].src);
                    mixed |= bits && src != bits;
                    bits = src;
                }
                if (!nir_alu_type_get_type_size(info->output_type))
                    mixed |= bits && alu->def.bit_size != bits;
                found += mixed;
            }
        }
    }
    return found;
}

/* Reads of color 0 as it is in the render target, or -1 if one is left for the V3D's tile buffer. */
static int output_reads(struct nir_shader *nir) {
    int reads = 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic == nir_intrinsic_load_tlb_color_brcm) return -1;
                if (in->intrinsic != nir_intrinsic_load_deref) continue;
                const nir_variable *var = nir_intrinsic_get_var(in, 0);
                reads += var && var->data.fb_fetch_output && var->data.location == FRAG_RESULT_DATA0;
            }
        }
    }
    return reads;
}

/* Every load of the pixel's coordinate is only used with something added to it. */
static bool centered(struct nir_shader *nir) {
    unsigned loads = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_load_frag_coord) continue;
                loads++;
                nir_foreach_use(use, &in->def) {
                    nir_instr *user = nir_src_use_instr(use);
                    if (user->type != nir_instr_type_alu) return false;
                    nir_alu_instr *alu = nir_instr_as_alu(user);
                    if (alu->op != nir_op_fadd || !nir_src_is_const(alu->src[1].src)) return false;
                    if (nir_src_comp_as_float(alu->src[1].src, alu->src[1].swizzle[0]) != 0.5) return false;
                }
            }
        }
    }
    return loads > 0u;
}

int main(int argc, char **argv) {
    CHECK(argc == 8);
    size_t fs_bi_sz = 0u, vs_ids_sz = 0u, cs_levels_sz = 0u, cs_block_sz = 0u, fetch_sz = 0u, tile_sz = 0u,
           two_sz = 0u;
    uint8_t *fs_bi_air = read_file_all(argv[1], &fs_bi_sz);
    uint8_t *vs_ids_air = read_file_all(argv[2], &vs_ids_sz);
    uint8_t *cs_levels_air = read_file_all(argv[3], &cs_levels_sz);
    uint8_t *cs_block_air = read_file_all(argv[4], &cs_block_sz);
    uint8_t *fetch_air = read_file_all(argv[5], &fetch_sz), *tile_air = read_file_all(argv[6], &tile_sz);
    uint8_t *two_air = read_file_all(argv[7], &two_sz);
    CHECK(fs_bi_air && vs_ids_air && cs_levels_air && cs_block_air && fetch_air && tile_air && two_air);
    char err[256] = "";
    glsl_type_singleton_init_or_ref();

    /* [[position]] and [[point_coord]] are system values on Mali, not varyings to link with the VS. */
    struct mf_air_varyings vary = {0};
    struct mf_air_info info;
    struct mali_air_binding_map map;
    struct nir_shader *bi_nir =
        mf_air_to_nir(NULL, fs_bi_air, fs_bi_sz, "fs_builtins", NULL, &vary, &info, err, sizeof(err));
    CHECK(bi_nir != NULL && mali_air_prepare_nir(bi_nir, NULL, &map, err, sizeof(err)));
    CHECK(bi_nir->info.inputs_read == VARYING_BIT_VAR(0));
    CHECK(BITSET_TEST(bi_nir->info.system_values_read, SYSTEM_VALUE_FRAG_COORD));
    CHECK(BITSET_TEST(bi_nir->info.system_values_read, SYSTEM_VALUE_POINT_COORD));
    CHECK(centered(bi_nir));
    ralloc_free(bi_nir);

    /* Both sources of dual-source blending belong to render target 0. */
    struct nir_shader *two_nir =
        mf_air_to_nir(NULL, two_air, two_sz, "fs_two_sources", NULL, &vary, &info, err, sizeof(err));
    CHECK(two_nir != NULL && info.render_target_mask == 1u);
    unsigned sources = 0u;
    nir_foreach_shader_out_variable(var, two_nir) {
        CHECK(var->data.location == FRAG_RESULT_DATA0);
        sources |= 1u << var->data.index;
    }
    CHECK(sources == 3u);
    ralloc_free(two_nir);

    /* Reading the render target is a load of the output, which Panfrost turns into a tile buffer read. */
    struct nir_shader *fetch_nir =
        mf_air_to_nir(NULL, fetch_air, fetch_sz, "fs_fbfetch", NULL, &vary, &info, err, sizeof(err));
    CHECK(fetch_nir != NULL && mali_air_prepare_nir(fetch_nir, NULL, &map, err, sizeof(err)));
    CHECK(map.fb_fetch_mask == 1u && fetch_nir->info.fs.uses_fbfetch_output);
    CHECK(output_reads(fetch_nir) > 0);
    ralloc_free(fetch_nir);

    /* [[vertex_id]] and the other draw indices may be ushort: RenderBox's path shaders switch on them. */
    struct nir_shader *ids_nir =
        mf_air_to_nir(NULL, vs_ids_air, vs_ids_sz, "vs_ids", NULL, &vary, &info, err, sizeof(err));
    CHECK(ids_nir != NULL && mixed_sizes(ids_nir) == 0u);
    /* [[base_vertex]] is the first vertex in draws without indices too, where NIR's base_vertex is 0. */
    nir_shader_gather_info(ids_nir, nir_shader_get_entrypoint(ids_nir));
    CHECK(BITSET_TEST(ids_nir->info.system_values_read, SYSTEM_VALUE_FIRST_VERTEX));
    CHECK(!BITSET_TEST(ids_nir->info.system_values_read, SYSTEM_VALUE_BASE_VERTEX));
    ralloc_free(ids_nir);

    /* Every mip level that a kernel writes has its own image: 0 and 1 by name, any of 15 at run time. */
    struct mali_air_cs_config cs_cfg = {.local_size = {8u, 8u, 1u}};
    struct nir_shader *cs_nir =
        mf_air_to_nir(NULL, cs_levels_air, cs_levels_sz, "cs_levels", NULL, &vary, &info, err, sizeof(err));
    CHECK(cs_nir != NULL && mali_air_prepare_nir(cs_nir, &cs_cfg, &map, err, sizeof(err)));
    CHECK(map.image_mask == 1u << 3 && map.image_count == MFCS_MAX_LEVELS);
    uint32_t levels_seen = 0u;
    for (unsigned i = 0u; i < map.image_count; ++i)
        if (map.image[i].texture == 3u) levels_seen |= 1u << map.image[i].level;
    CHECK(levels_seen == (1u << MFCS_MAX_LEVELS) - 1u);
    CHECK(image_writes(cs_nir) == 2 + MFCS_MAX_LEVELS);
    ralloc_free(cs_nir);

    /* An imageblock has memory of its own, and its slice reaches the texture, at the level asked for. */
    cs_nir = mf_air_to_nir(NULL, cs_block_air, cs_block_sz, "cs_block", NULL, &vary, &info, err, sizeof(err));
    CHECK(cs_nir != NULL && info.imageblock_pixel_bytes == 8u);
    cs_cfg = (struct mali_air_cs_config){.local_size = {16u, 16u, 1u},
                                         .imageblock = {16u, 16u},
                                         .imageblock_base = info.imageblock_shared_base,
                                         .imageblock_pixel_bytes = info.imageblock_pixel_bytes};
    CHECK(mali_air_prepare_nir(cs_nir, &cs_cfg, &map, err, sizeof(err)));
    CHECK(image_writes(cs_nir) == 1 && map.image_count == 1u);
    CHECK(map.image[0].texture == 2u && map.image[0].level == 1u);
    CHECK(map.total_shared_bytes == info.imageblock_shared_base + 16u * 16u * 8u);
    ralloc_free(cs_nir);
    cs_nir = mf_air_to_nir(NULL, cs_block_air, cs_block_sz, "cs_block", NULL, &vary, &info, err, sizeof(err));
    cs_cfg.imageblock[0] = cs_cfg.imageblock[1] = 128u; /* 128 KiB, over the limit of a group */
    CHECK(cs_nir != NULL && !mali_air_prepare_nir(cs_nir, &cs_cfg, &map, err, sizeof(err)));
    ralloc_free(cs_nir);

    /* [[threadgroup(n)]] buffers count too: one that just fits, one byte more, and one that overflows 32 bits. */
    const uint32_t lengths[] = {MFCS_MAX_THREADGROUP_MEMORY, MFCS_MAX_THREADGROUP_MEMORY + 1u, UINT32_MAX};
    for (unsigned i = 0u; i < 3u; ++i) {
        cs_nir = mf_air_to_nir(NULL, cs_levels_air, cs_levels_sz, "cs_levels", NULL, &vary, &info, err,
                               sizeof(err));
        cs_cfg = (struct mali_air_cs_config){.local_size = {8u, 8u, 1u}, .tg_len = {lengths[i]}};
        CHECK(cs_nir != NULL && mali_air_prepare_nir(cs_nir, &cs_cfg, &map, err, sizeof(err)) == (i == 0u));
        ralloc_free(cs_nir);
    }

    /* A tile function's SIMD-groups go through threadgroup memory, which can't tell the active threads. */
    err[0] = 0;
    CHECK(!mf_air_to_nir(NULL, tile_air, tile_sz, "cs_tile", NULL, &vary, &info, err, sizeof(err)));
    CHECK(strstr(err, "simd_active_threads_mask") && strstr(err, "in a tile function"));

    glsl_type_singleton_decref();
    free(fs_bi_air);
    free(vs_ids_air);
    free(cs_levels_air);
    free(cs_block_air);
    free(fetch_air);
    free(tile_air);
    free(two_air);
    puts("ALL PASS: air");
    return 0;
}
