// SPDX-License-Identifier: MIT
/* Adapter preparing NIR emitted by malum-air2v3d (mf_air_to_nir) for Mesa Gallium Panfrost
 * (ARM Mali-G610 / Valhall v10). See mali_air_nir.h.
 */
#include "mali_air_nir.h"

#include <stdio.h>
#include <string.h>

#include "air2nir.h"
#include "mfcs.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_control_flow.h"
#include "panfrost/compiler/pan_compiler.h"

/* Required by malum-air2v3d/runtime/air2nir.c: return Valhall v10 NIR compiler options. */
const struct nir_shader_compiler_options *mf_nir_options(struct mf_device *dev) {
    (void)dev;
    return pan_get_nir_shader_compiler_options(10, MESA_SHADER_FRAGMENT, false);
}

static int find_or_add_slot(uint8_t *table, uint8_t *count, uint8_t max_count, uint8_t slot) {
    for (uint8_t i = 0; i < *count; ++i) {
        if (table[i] == slot) return (int)i;
    }
    if (*count >= max_count) return -1;
    const uint8_t idx = (*count)++;
    table[idx] = slot;
    return (int)idx;
}

struct fb_fetch_state {
    nir_variable *vars[8];
    uint32_t mask;
};

static bool rewrite_tlb_color_cb(nir_builder *b, nir_intrinsic_instr *intrin, void *data) {
    if (intrin->intrinsic != nir_intrinsic_load_tlb_color_brcm) return false;
    struct fb_fetch_state *st = (struct fb_fetch_state *)data;
    if (!nir_src_is_const(intrin->src[0])) {
        st->mask = UINT32_MAX;
        return false;
    }
    const uint32_t rt = nir_src_as_uint(intrin->src[0]);
    if (rt >= MFRP_MAX_RTS) {
        st->mask = UINT32_MAX;
        return false;
    }

    if (!st->vars[rt]) {
        /* Reuse an existing FRAG_RESULT_DATA0+rt output variable if present, else create one. */
        nir_foreach_shader_out_variable(v, b->shader) {
            if (v->data.location == (int)(FRAG_RESULT_DATA0 + rt)) {
                st->vars[rt] = v;
                break;
            }
        }
        if (!st->vars[rt]) {
            char vname[32];
            snprintf(vname, sizeof(vname), "air_fbfetch_rt%u", rt);
            st->vars[rt] = nir_variable_create(b->shader, nir_var_shader_out, glsl_vec4_type(), vname);
            st->vars[rt]->data.location = FRAG_RESULT_DATA0 + (int)rt;
        }
        st->vars[rt]->data.fb_fetch_output = true;
    }
    st->mask |= 1u << rt;

    b->cursor = nir_before_instr(&intrin->instr);
    nir_def *val = nir_load_var(b, st->vars[rt]);
    const unsigned comp = nir_intrinsic_component(intrin);
    nir_def *ch = (comp < val->num_components) ? nir_channel(b, val, comp) : nir_imm_float(b, 0.0f);
    if (intrin->def.bit_size == 16 && ch->bit_size == 32) {
        ch = nir_f2f16(b, ch);
    } else if (intrin->def.bit_size == 32 && ch->bit_size == 16) {
        ch = nir_f2f32(b, ch);
    }
    nir_def_replace(&intrin->def, ch);
    return true;
}

struct cs_param_state {
    uint32_t tg_off[MF_AIR_MAX_TG_BUFFERS];
};

static bool lower_cs_param_loads_cb(nir_builder *b, nir_intrinsic_instr *intrin, void *data) {
    if (intrin->intrinsic != nir_intrinsic_load_ubo) return false;
    if (!nir_src_is_const(intrin->src[0]) || !nir_src_is_const(intrin->src[1])) return false;
    if (nir_src_as_uint(intrin->src[0]) != MF_AIR_IB_PARAM_UBO) return false;

    const uint32_t off = nir_src_as_uint(intrin->src[1]);
    const struct cs_param_state *st = (const struct cs_param_state *)data;
    b->cursor = nir_before_instr(&intrin->instr);

    if (off == MF_AIR_GROUP_PARAM_OFF) {
        nir_def *wg = nir_load_workgroup_size(b);
        if (intrin->def.num_components < 3) wg = nir_trim_vector(b, wg, intrin->def.num_components);
        nir_def_replace(&intrin->def, wg);
        return true;
    }
    if (off >= MF_AIR_TG_PARAM_OFF && off < MF_AIR_TG_PARAM_OFF + 4u * MF_AIR_MAX_TG_BUFFERS &&
        ((off - MF_AIR_TG_PARAM_OFF) & 3u) == 0u && intrin->def.num_components == 1) {
        const uint32_t slot = (off - MF_AIR_TG_PARAM_OFF) / 4u;
        nir_def_replace(&intrin->def, nir_imm_int(b, (int)st->tg_off[slot]));
        return true;
    }
    return false;
}

struct remap_state {
    struct mali_air_binding_map *map;
    bool overflow;
    char err[192];
};

/* The operand with the mip level, or -1. */
static int image_level_src(const nir_intrinsic_instr *in) {
    switch (in->intrinsic) {
    case nir_intrinsic_image_store:
        return 4;
    case nir_intrinsic_image_load:
        return 3;
    case nir_intrinsic_image_size:
        return 1;
    default:
        return -1;
    }
}

static int find_or_add_image(struct mali_air_binding_map *map, unsigned texture, unsigned level) {
    for (unsigned i = 0u; i < map->image_count; ++i)
        if (map->image[i].texture == texture && map->image[i].level == level) return (int)i;
    if (map->image_count >= MALI_AIR_MAX_IMAGES) return -1;
    map->image[map->image_count].texture = (uint8_t)texture;
    map->image[map->image_count].level = (uint8_t)level;
    return map->image_count++;
}

/* A write to a level that is only known at run time becomes one write per possible level. */
static bool split_image_levels_cb(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    if (in->intrinsic != nir_intrinsic_image_store && in->intrinsic != nir_intrinsic_image_size) return false;
    nir_src *src = &in->src[image_level_src(in)];
    if (nir_src_is_const(*src)) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *level = src->ssa, *size = NULL;
    for (unsigned l = 0u; l < MFCS_MAX_LEVELS; ++l) {
        nir_def *is = nir_ieq_imm(b, level, l);
        if (in->intrinsic == nir_intrinsic_image_store) nir_push_if(b, is);
        nir_intrinsic_instr *one = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));
        nir_def *index = nir_imm_int(b, (int)l);
        nir_builder_instr_insert(b, &one->instr);
        nir_src_rewrite(&one->src[image_level_src(in)], index);
        if (in->intrinsic == nir_intrinsic_image_store)
            nir_pop_if(b, NULL);
        else
            size = size ? nir_bcsel(b, is, &one->def, size) : &one->def;
    }
    if (size) nir_def_rewrite_uses(&in->def, size);
    nir_instr_remove(&in->instr);
    return true;
}

static bool remap_buffers_cb(nir_builder *b, nir_intrinsic_instr *intrin, void *data) {
    struct remap_state *st = (struct remap_state *)data;
    if (st->overflow) return false;

    switch (intrin->intrinsic) {
    case nir_intrinsic_load_ubo: {
        if (!nir_src_is_const(intrin->src[0])) {
            snprintf(st->err, sizeof(st->err), "non-constant UBO index is unsupported");
            st->overflow = true;
            return false;
        }
        const uint32_t slot = nir_src_as_uint(intrin->src[0]);
        if (slot > MALI_AIR_PARAM_SLOT) {
            snprintf(st->err, sizeof(st->err), "UBO slot %u out of range", slot);
            st->overflow = true;
            return false;
        }
        /* Use slots 0..14 (15 UBOs, slot 0 for the parameter block) so Panfrost always has room for PAN_UBO_SYSVALS if needed. */
        int dense = find_or_add_slot(st->map->ubo_metal_slot, &st->map->ubo_count,
                                     (uint8_t)(MALI_AIR_MAX_UBOS - 1u), (uint8_t)slot);
        if (dense >= 0) {
            if (slot == MALI_AIR_PARAM_SLOT) st->map->param_ubo_idx = (int8_t)dense;
            b->cursor = nir_before_instr(&intrin->instr);
            nir_src_rewrite(&intrin->src[0], nir_imm_int(b, dense));
            return true;
        }
        /* Overflow read-only UBO (>14 distinct constant buffers) to a dense SSBO binding. */
        int ssbo = find_or_add_slot(st->map->ssbo_metal_slot, &st->map->ssbo_count,
                                    (uint8_t)MALI_AIR_MAX_SSBOS, (uint8_t)slot);
        if (ssbo < 0) {
            snprintf(st->err, sizeof(st->err), "exceeded %u UBO + %u SSBO bindings", MALI_AIR_MAX_UBOS - 2u,
                     MALI_AIR_MAX_SSBOS);
            st->overflow = true;
            return false;
        }
        b->cursor = nir_before_instr(&intrin->instr);
        nir_def *ld = nir_load_ssbo(b, intrin->def.num_components, intrin->def.bit_size, nir_imm_int(b, ssbo),
                                    intrin->src[1].ssa, .align_mul = nir_intrinsic_align_mul(intrin),
                                    .align_offset = nir_intrinsic_align_offset(intrin));
        nir_def_replace(&intrin->def, ld);
        return true;
    }
    case nir_intrinsic_load_ssbo:
    case nir_intrinsic_store_ssbo:
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap: {
        const bool is_store = (intrin->intrinsic == nir_intrinsic_store_ssbo);
        const bool is_write = (intrin->intrinsic != nir_intrinsic_load_ssbo);
        nir_src *buf_src = &intrin->src[is_store ? 1 : 0];
        if (!nir_src_is_const(*buf_src)) {
            /* A dynamic Metal index cannot address the densely reordered Gallium slots. */
            snprintf(st->err, sizeof(st->err), "dynamic SSBO selection unsupported");
            st->overflow = true;
            return false;
        }
        const uint32_t slot = nir_src_as_uint(*buf_src);
        if (slot >= 31u) {
            snprintf(st->err, sizeof(st->err), "SSBO slot %u out of range", slot);
            st->overflow = true;
            return false;
        }
        int ssbo = find_or_add_slot(st->map->ssbo_metal_slot, &st->map->ssbo_count,
                                    (uint8_t)MALI_AIR_MAX_SSBOS, (uint8_t)slot);
        if (ssbo < 0) {
            snprintf(st->err, sizeof(st->err), "exceeded %u SSBO bindings", MALI_AIR_MAX_SSBOS);
            st->overflow = true;
            return false;
        }
        if (is_write) st->map->ssbo_write_mask |= 1u << (uint32_t)ssbo;
        b->cursor = nir_before_instr(&intrin->instr);
        nir_src_rewrite(buf_src, nir_imm_int(b, ssbo));
        return true;
    }
    case nir_intrinsic_image_load:
    case nir_intrinsic_image_store:
    case nir_intrinsic_image_atomic:
    case nir_intrinsic_image_atomic_swap:
    case nir_intrinsic_image_size:
    case nir_intrinsic_image_samples:
        if (!nir_src_is_const(intrin->src[0]) || nir_src_as_uint(intrin->src[0]) >= MFCS_MAX_TEXTURES) {
            snprintf(st->err, sizeof(st->err), "unsupported storage image index");
            st->overflow = true;
            return false;
        }
        const unsigned texture = nir_src_as_uint(intrin->src[0]);
        const int level_src = image_level_src(intrin);
        if (level_src >= 0 && (!nir_src_is_const(intrin->src[level_src]) ||
                               nir_src_as_uint(intrin->src[level_src]) >= MFCS_MAX_LEVELS)) {
            snprintf(st->err, sizeof(st->err), "unsupported mip level of storage image %u", texture);
            st->overflow = true;
            return false;
        }
        const int image = find_or_add_image(st->map, texture,
                                            level_src >= 0 ? nir_src_as_uint(intrin->src[level_src]) : 0u);
        if (image < 0) {
            snprintf(st->err, sizeof(st->err), "exceeded %u storage images", MALI_AIR_MAX_IMAGES);
            st->overflow = true;
            return false;
        }
        st->map->image_mask |= 1u << texture;
        b->cursor = nir_before_instr(&intrin->instr);
        nir_src_rewrite(&intrin->src[0], nir_imm_int(b, image));
        if (level_src >= 0) nir_src_rewrite(&intrin->src[level_src], nir_imm_int(b, 0));
        return true;
    default:
        return false;
    }
}

static void guard_compute_grid(nir_shader *nir, int param_ubo_idx) {
    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    nir_cf_list body;
    nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));

    nir_builder b = nir_builder_at(nir_before_impl(impl));
    nir_def *gid = nir_load_global_invocation_id(&b, 32);
    nir_def *grid =
        nir_load_ubo(&b, 3, 32, nir_imm_int(&b, param_ubo_idx), nir_imm_int(&b, MF_AIR_GRID_PARAM_OFF),
                     .align_mul = 16, .align_offset = 0, .range_base = 0, .range = 16);
    nir_def *ok_x = nir_ult(&b, nir_channel(&b, gid, 0), nir_channel(&b, grid, 0));
    nir_def *ok_y = nir_ult(&b, nir_channel(&b, gid, 1), nir_channel(&b, grid, 1));
    nir_def *ok_z = nir_ult(&b, nir_channel(&b, gid, 2), nir_channel(&b, grid, 2));
    nir_def *in_bounds = nir_iand(&b, nir_iand(&b, ok_x, ok_y), ok_z);

    nir_if *nif = nir_push_if(&b, in_bounds);
    nir_cf_reinsert(&body, nir_before_cf_list(&nif->then_list));
    nir_pop_if(&b, nif);
    nir_progress(true, impl, nir_metadata_none);
}

static bool center_frag_coord_cb(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    if (in->intrinsic != nir_intrinsic_load_frag_coord) return false;
    b->cursor = nir_after_instr(&in->instr);
    nir_def *half = nir_imm_vec4(b, 0.5f, 0.5f, 0.0f, 0.0f);
    nir_def *pos = nir_fadd(b, &in->def, nir_channels(b, half, nir_component_mask(in->def.num_components)));
    nir_def_rewrite_uses_after(&in->def, pos);
    return true;
}

/* air2nir emits [[position]] and [[point_coord]] as FS inputs, the form V3D reads. Valhall has them as
 * system values (caps fs_position_is_sysval, fs_point_is_sysval): left as inputs, Panfrost would link
 * them with the VS outputs and read the varying buffer instead. */
static void lower_fs_builtin_inputs(nir_shader *nir) {
    bool changed = false;
    nir_foreach_shader_in_variable(var, nir) {
        if (var->data.location == VARYING_SLOT_POS)
            var->data.location = SYSTEM_VALUE_FRAG_COORD;
        else if (var->data.location == VARYING_SLOT_PNTC)
            var->data.location = SYSTEM_VALUE_POINT_COORD;
        else
            continue;
        var->data.mode = nir_var_system_value;
        changed = true;
    }
    if (!changed) return;
    nir_fixup_deref_modes(nir);
    NIR_PASS(_, nir, nir_lower_system_values);
    /* Panfrost counts pixels. Their middle, which Metal's [[position]] is, is up to the API above it: Mesa's
     * state tracker for OpenGL, nir_lower_wpos_center for Vulkan. V3D's coordinate has the half already. */
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, center_frag_coord_cb, nir_metadata_control_flow, NULL);
}

bool mali_air_prepare_nir(struct nir_shader *nir, const struct mali_air_cs_config *cs_cfg,
                          struct mali_air_binding_map *out_map, char *err, size_t err_size) {
    if (!nir || !out_map) {
        if (err && err_size) snprintf(err, err_size, "invalid NULL argument");
        return false;
    }
    memset(out_map, 0, sizeof(*out_map));
    out_map->param_ubo_idx = -1;
    out_map->ubo_metal_slot[0] = (uint8_t)MALI_AIR_PARAM_SLOT;
    out_map->ubo_count = 1u;

    /* 1. Rewrite V3D TLB framebuffer fetch intrinsics to standard Gallium fb_fetch_output loads. */
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        struct fb_fetch_state fb = {0};
        NIR_PASS(_, nir, nir_shader_intrinsics_pass, rewrite_tlb_color_cb, nir_metadata_control_flow, &fb);
        if (fb.mask == UINT32_MAX) {
            if (err && err_size) snprintf(err, err_size, "unsupported framebuffer fetch index");
            return false;
        }
        out_map->fb_fetch_mask = fb.mask;
        if (fb.mask) nir->info.fs.uses_fbfetch_output = true;
        lower_fs_builtin_inputs(nir);
    }

    /* 2. Compute workgroup size, [[threadgroup(n)]] shared-memory offsets, and group-size loads. */
    if (nir->info.stage == MESA_SHADER_COMPUTE) {
        if (cs_cfg && !mali_lower_imageblock(nir, cs_cfg, err, err_size)) return false;
        struct cs_param_state cst = {0};
        uint64_t sh = ((uint64_t)nir->info.shared_size + 15u) & ~15ull;
        if (cs_cfg) {
            for (unsigned i = 0; i < MF_AIR_MAX_TG_BUFFERS; ++i) {
                if (cs_cfg->tg_len[i]) {
                    cst.tg_off[i] = (uint32_t)sh;
                    sh += ((uint64_t)cs_cfg->tg_len[i] + 15u) & ~15ull;
                }
            }
            if (cs_cfg->variable_local_size) {
                nir->info.workgroup_size_variable = true;
                nir->info.workgroup_size[0] = 0;
                nir->info.workgroup_size[1] = 0;
                nir->info.workgroup_size[2] = 0;
            } else if (cs_cfg->local_size[0] && cs_cfg->local_size[1] && cs_cfg->local_size[2]) {
                nir->info.workgroup_size_variable = false;
                nir->info.workgroup_size[0] = (uint16_t)cs_cfg->local_size[0];
                nir->info.workgroup_size[1] = (uint16_t)cs_cfg->local_size[1];
                nir->info.workgroup_size[2] = (uint16_t)cs_cfg->local_size[2];
            }
        }
        if (sh > MFCS_MAX_THREADGROUP_MEMORY) {
            if (err && err_size)
                snprintf(err, err_size, "%llu bytes of threadgroup memory don't fit", (unsigned long long)sh);
            return false;
        }
        nir->info.shared_size = (uint32_t)sh;
        out_map->total_shared_bytes = (uint32_t)sh;
        NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_cs_param_loads_cb, nir_metadata_control_flow,
                 &cst);
        /* Valhall lowers load_local_invocation_index to local_invocation_id + workgroup_size
         * (bifrost_nir_options.lower_cs_local_index_to_id = true); Panfrost expects frontends
         * to run this pass before handing compute NIR to create_compute_state(). */
        NIR_PASS(_, nir, nir_lower_compute_system_values, NULL);
    }

    /* 3. Remap sparse Metal UBO/SSBO indices into dense Gallium Panfrost slots. */
    NIR_PASS(_, nir, nir_opt_constant_folding);
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, split_image_levels_cb, nir_metadata_none, NULL);
    struct remap_state rm = {.map = out_map, .overflow = false};
    NIR_PASS(_, nir, nir_shader_intrinsics_pass, remap_buffers_cb, nir_metadata_control_flow, &rm);
    if (rm.overflow) {
        if (err && err_size) snprintf(err, err_size, "%s", rm.err);
        return false;
    }

    if (nir->info.stage == MESA_SHADER_VERTEX && (out_map->ssbo_count || out_map->image_mask)) {
        if (err && err_size) snprintf(err, err_size, "Panfrost does not expose vertex storage bindings");
        return false;
    }

    /* 4. Optional dispatchThreads() bounds guard for compute shaders. */
    if (nir->info.stage == MESA_SHADER_COMPUTE && cs_cfg && cs_cfg->bounded_grid) {
        out_map->param_ubo_idx = 0;
        guard_compute_grid(nir, 0);
    }

    /* 5. Collect exact texture and sampler bitmasks and refresh nir->info for Panfrost. */
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_tex) continue;
                nir_tex_instr *t = nir_instr_as_tex(instr);
                if (t->texture_index >= MFCS_MAX_TEXTURES ||
                    nir_tex_instr_src_index(t, nir_tex_src_texture_offset) >= 0 ||
                    (nir_tex_instr_need_sampler(t) &&
                     (t->sampler_index >= MF_AIR_INLINE_SAMPLER_BASE + MF_AIR_MAX_INLINE_SAMPLERS ||
                      nir_tex_instr_src_index(t, nir_tex_src_sampler_offset) >= 0))) {
                    if (err && err_size) snprintf(err, err_size, "unsupported texture or sampler index");
                    return false;
                }
                out_map->texture_mask |= 1u << t->texture_index;
                if (nir_tex_instr_need_sampler(t)) out_map->sampler_mask |= 1u << t->sampler_index;
            }
        }
    }

    nir->info.internal = false;
    nir->info.first_ubo_is_default_ubo = true;
    if (nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir->info.fs.origin_upper_left = true;
        nir->info.fs.pixel_center_integer = false;
    }
    if (nir->info.stage == MESA_SHADER_VERTEX || nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_assign_io_var_locations(nir, nir_var_shader_in);
        nir_assign_io_var_locations(nir, nir_var_shader_out);
    }
    if (nir->info.stage == MESA_SHADER_VERTEX) {
        nir_foreach_shader_in_variable(v, nir) {
            if (v->data.location >= VERT_ATTRIB_GENERIC0 && v->data.location < VERT_ATTRIB_GENERIC0 + 16) {
                out_map->vs_attr_mask |= 1u << (unsigned)(v->data.location - VERT_ATTRIB_GENERIC0);
            }
        }
    }
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir->info.num_ubos = out_map->ubo_count;
    nir->info.num_images = out_map->image_count;
    nir->info.num_ssbos = out_map->ssbo_count;
    if (out_map->fb_fetch_mask) {
        for (unsigned rt = 0; rt < 8u; ++rt) {
            if (out_map->fb_fetch_mask & (1u << rt))
                nir->info.outputs_read |= BITFIELD64_BIT(FRAG_RESULT_DATA0 + rt);
        }
        nir->info.fs.uses_fbfetch_output = true;
    }

    nir_validate_shader(nir, "mali_air_prepare_nir");
    return true;
}
