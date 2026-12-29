// SPDX-License-Identifier: MIT
/* Radxa ROCK 5B (RK3588) ARM Mali-G610 MP4 (Valhall Gen 10) 3D Shader Compiler.
 *
 * Lowers Metal AIR-derived VS and FS NIR shaders (after mfcs.c texture_memory lowering)
 * to Valhall Gen 10 IDVS binaries via Mesa 26.3.2 libpanfrost_compiler:
 *   - Vertex attributes ([[stage_in]]) lowered to bounds-checked 64-bit global loads
 *     supporting all 13 MF_ATTR_* formats, dynamic strides, and instanced step rates.
 *   - UBOs (0..95, incl. linear textures & param block) and SSBOs/atomics lowered to
 *     bounds-checked 64-bit global accesses via a 96-entry per-draw binding table.
 *   - Framebuffer fetch (load_tlb_color_brcm) lowered to Valhall tilebuffer reads.
 *   - Dynamic viewport transform via VS FAU push constants (zero recompile on resize).
 *   - Hardware fixed-function blending via native BIR_FAU_BLEND_0..3 from SR50.
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../malum-kext/rk3588_mali_uapi.h"
#include "mfrp_mali_internal.h"
#include "mfcs_mali_hooks.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/half_float.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
extern "C" {
#include "compiler/nir/nir_lower_blend.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
}

extern "C" void mfws_log(const char *fmt, ...);

namespace {

constexpr uint32_t kRpUboFsBuf = 48u;

glsl_base_type uint_base_type(unsigned bits) {
    switch (bits) {
    case 8: return GLSL_TYPE_UINT8;
    case 16: return GLSL_TYPE_UINT16;
    case 64: return GLSL_TYPE_UINT64;
    default: return GLSL_TYPE_UINT;
    }
}

nir_def *load_push_u32(nir_builder *b, uint32_t byte_off) {
    return nir_load_push_constant(b, 1, 32, nir_imm_int(b, static_cast<int>(byte_off)), .base = 0, .range = 0);
}

nir_def *load_push_u64(nir_builder *b, uint32_t byte_off) {
    return nir_pack_64_2x32_split(b, load_push_u32(b, byte_off), load_push_u32(b, byte_off + 4u));
}

nir_def *in_range(nir_builder *b, nir_def *va, nir_def *off32, nir_def *sz, uint32_t bytes) {
    nir_def *has_sz = nir_uge(b, sz, nir_imm_int(b, static_cast<int>(bytes)));
    nir_def *lim = nir_iadd_imm(b, sz, -static_cast<int>(bytes));
    return nir_iand(b, nir_ine_imm(b, va, 0), nir_iand(b, has_sz, nir_uge(b, lim, off32)));
}

void load_binding_entry(nir_builder *b, nir_def *slot_idx, uint32_t slot_base, nir_def **out_va, nir_def **out_sz) {
    /* Both Mali3dVsPush and Mali3dFsPush keep table_va at byte offset 0. Guard slot < 96. */
    nir_def *table_va = load_push_u64(b, 0u);
    nir_def *idx = slot_base ? nir_iadd_imm(b, slot_idx, static_cast<int>(slot_base)) : slot_idx;
    nir_def *in_bounds = nir_ult_imm(b, idx, MALI_3D_MAX_UBOS);
    nir_def *safe_idx = nir_bcsel(b, in_bounds, idx, nir_imm_int(b, 0));
    nir_def *entry_va = nir_iadd(b, table_va, nir_ishl_imm(b, nir_u2u64(b, safe_idx), 4));
    nir_def *va_words = nir_load_global(b, 2, 32, entry_va, .align_mul = 8);
    nir_def *raw_va = nir_pack_64_2x32_split(b, nir_channel(b, va_words, 0), nir_channel(b, va_words, 1));
    nir_def *raw_sz = nir_load_global(b, 1, 32, nir_iadd_imm(b, entry_va, 8), .align_mul = 4);
    *out_va = nir_bcsel(b, in_bounds, raw_va, nir_imm_int64(b, 0));
    *out_sz = nir_bcsel(b, in_bounds, raw_sz, nir_imm_int(b, 0));
}

/* ---- Vertex input lowering: VERT_ATTRIB_GENERIC0+loc -> global load via Mali3dVattrDesc ---- */

struct VsInputCtx {
    uint32_t nattrs;
    const uint8_t *attr_loc;
    const uint8_t *attr_type;
    const uint8_t *attr_comps;
};

nir_def *load_typed_attr(nir_builder *b, nir_def *addr, uint8_t type, uint8_t comps, unsigned want_bits) {
    nir_def *c[4] = {nullptr, nullptr, nullptr, nullptr};
    const bool is_int_out =
        (type == MF_ATTR_UINT || type == MF_ATTR_INT || type == MF_ATTR_USHORT || type == MF_ATTR_UBYTE ||
         type == MF_ATTR_SHORT || type == MF_ATTR_BYTE);

    switch (type) {
    case MF_ATTR_FLOAT: {
        nir_def *v = nir_load_global(b, comps, 32, addr, .align_mul = 4);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_channel(b, v, i);
        break;
    }
    case MF_ATTR_HALF: {
        nir_def *v = nir_load_global(b, comps, 16, addr, .align_mul = 2);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_f2f32(b, nir_channel(b, v, i));
        break;
    }
    case MF_ATTR_UBYTE_NORM: {
        nir_def *v = nir_load_global(b, comps, 8, addr, .align_mul = 1);
        for (uint8_t i = 0; i < comps; ++i)
            c[i] = nir_fmul_imm(b, nir_u2f32(b, nir_channel(b, v, i)), 1.0f / 255.0f);
        break;
    }
    case MF_ATTR_BYTE_NORM: {
        nir_def *v = nir_load_global(b, comps, 8, addr, .align_mul = 1);
        for (uint8_t i = 0; i < comps; ++i) {
            nir_def *f = nir_fmul_imm(b, nir_i2f32(b, nir_channel(b, v, i)), 1.0f / 127.0f);
            c[i] = nir_fmax(b, f, nir_imm_float(b, -1.0f));
        }
        break;
    }
    case MF_ATTR_USHORT_NORM: {
        nir_def *v = nir_load_global(b, comps, 16, addr, .align_mul = 2);
        for (uint8_t i = 0; i < comps; ++i)
            c[i] = nir_fmul_imm(b, nir_u2f32(b, nir_channel(b, v, i)), 1.0f / 65535.0f);
        break;
    }
    case MF_ATTR_SHORT_NORM: {
        nir_def *v = nir_load_global(b, comps, 16, addr, .align_mul = 2);
        for (uint8_t i = 0; i < comps; ++i) {
            nir_def *f = nir_fmul_imm(b, nir_i2f32(b, nir_channel(b, v, i)), 1.0f / 32767.0f);
            c[i] = nir_fmax(b, f, nir_imm_float(b, -1.0f));
        }
        break;
    }
    case MF_ATTR_UBYTE_SCALED: {
        nir_def *v = nir_load_global(b, comps, 8, addr, .align_mul = 1);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_u2f32(b, nir_channel(b, v, i));
        break;
    }
    case MF_ATTR_UINT:
    case MF_ATTR_INT: {
        nir_def *v = nir_load_global(b, comps, 32, addr, .align_mul = 4);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_channel(b, v, i);
        break;
    }
    case MF_ATTR_USHORT: {
        nir_def *v = nir_load_global(b, comps, 16, addr, .align_mul = 2);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_u2u32(b, nir_channel(b, v, i));
        break;
    }
    case MF_ATTR_SHORT: {
        nir_def *v = nir_load_global(b, comps, 16, addr, .align_mul = 2);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_i2i32(b, nir_channel(b, v, i));
        break;
    }
    case MF_ATTR_UBYTE: {
        nir_def *v = nir_load_global(b, comps, 8, addr, .align_mul = 1);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_u2u32(b, nir_channel(b, v, i));
        break;
    }
    case MF_ATTR_BYTE: {
        nir_def *v = nir_load_global(b, comps, 8, addr, .align_mul = 1);
        for (uint8_t i = 0; i < comps; ++i) c[i] = nir_i2i32(b, nir_channel(b, v, i));
        break;
    }
    default:
        break;
    }

    for (unsigned i = 0; i < 4; ++i) {
        if (!c[i]) {
            if (is_int_out)
                c[i] = nir_imm_int(b, (i == 3) ? 1 : 0);
            else
                c[i] = nir_imm_float(b, (i == 3) ? 1.0f : 0.0f);
        }
        if (want_bits == 16) {
            c[i] = is_int_out ? nir_u2u16(b, c[i]) : nir_f2f16(b, c[i]);
        } else if (want_bits == 8) {
            c[i] = nir_u2u8(b, c[i]);
        }
    }
    return nir_vec4(b, c[0], c[1], c[2], c[3]);
}

bool lower_vs_input_deref(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    if (in->intrinsic != nir_intrinsic_load_deref) return false;
    nir_deref_instr *d = nir_src_as_deref(in->src[0]);
    nir_variable *v = d ? nir_deref_instr_get_variable(d) : nullptr;
    if (!v || v->data.mode != nir_var_shader_in) return false;
    if (v->data.location < VERT_ATTRIB_GENERIC0) return false;

    const auto *ctx = static_cast<const VsInputCtx *>(data);
    const unsigned loc = static_cast<unsigned>(v->data.location - VERT_ATTRIB_GENERIC0);
    int slot = -1;
    for (uint32_t i = 0; i < ctx->nattrs; ++i) {
        if (ctx->attr_loc[i] == loc) {
            slot = static_cast<int>(i);
            break;
        }
    }

    b->cursor = nir_before_instr(&in->instr);
    const unsigned ncomp = in->def.num_components;
    const unsigned bsz = in->def.bit_size;
    if (slot < 0) {
        nir_def_replace(&in->def, nir_imm_zero(b, ncomp, bsz));
        return true;
    }

    nir_def *vattr_va = load_push_u64(b, offsetof(Mali3dVsPush, vattr_va));
    nir_def *desc_va = nir_iadd_imm(b, vattr_va, static_cast<uint64_t>(slot) * sizeof(Mali3dVattrDesc));
    nir_def *w01 = nir_load_global(b, 2, 32, desc_va, .align_mul = 8);
    nir_def *base_va = nir_pack_64_2x32_split(b, nir_channel(b, w01, 0), nir_channel(b, w01, 1));
    nir_def *meta = nir_load_global(b, 3, 32, nir_iadd_imm(b, desc_va, 8), .align_mul = 4);
    nir_def *stride = nir_channel(b, meta, 0);
    nir_def *divisor = nir_channel(b, meta, 1);
    nir_def *limit = nir_channel(b, meta, 2);

    nir_def *vid = nir_load_raw_vertex_id(b);
    nir_def *iid = nir_iadd(b, nir_load_instance_id(b), load_push_u32(b, offsetof(Mali3dVsPush, base_instance)));
    nir_def *safe_div = nir_umax(b, divisor, nir_imm_int(b, 1));
    nir_def *inst_idx = nir_udiv(b, iid, safe_div);
    nir_def *elem_idx = nir_bcsel(b, nir_ieq_imm(b, divisor, 0), vid, inst_idx);
    nir_def *byte_off = nir_imul(b, elem_idx, stride);
    const uint8_t at = ctx->attr_type[slot];
    const uint32_t elem_b = (at == MF_ATTR_FLOAT || at == MF_ATTR_UINT || at == MF_ATTR_INT) ? 4u
                            : (at == MF_ATTR_HALF || at == MF_ATTR_USHORT || at == MF_ATTR_SHORT ||
                               at == MF_ATTR_USHORT_NORM || at == MF_ATTR_SHORT_NORM) ? 2u : 1u;
    nir_def *ok = in_range(b, base_va, byte_off, limit, elem_b * ctx->attr_comps[slot]);
    nir_def *addr = nir_iadd(b, base_va, nir_u2u64(b, byte_off));

    nir_variable *res = nir_local_variable_create(b->impl, glsl_vector_type(uint_base_type(bsz), ncomp), "mali_va");
    nir_push_if(b, ok);
    {
        nir_def *v4 = load_typed_attr(b, addr, ctx->attr_type[slot], ctx->attr_comps[slot], bsz);
        nir_def *sliced = (ncomp == 4) ? v4 : nir_trim_vector(b, v4, ncomp);
        nir_store_var(b, res, sliced, (1u << ncomp) - 1u);
    }
    nir_push_else(b, nullptr);
    {
        nir_store_var(b, res, nir_imm_zero(b, ncomp, bsz), (1u << ncomp) - 1u);
    }
    nir_pop_if(b, nullptr);

    nir_def_replace(&in->def, nir_load_var(b, res));
    return true;
}

/* ---- Stage-agnostic UBO / SSBO / atomic / sysval lowering ---- */

struct StageIoCtx {
    bool is_fs;
    uint32_t nrt;
    const enum mf_format *rt_fmt;
    bool reads_outputs;
};

bool lower_mali_3d_io_instr(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    auto *ctx = static_cast<StageIoCtx *>(data);
    switch (in->intrinsic) {
    case nir_intrinsic_load_deref: {
        if (!ctx->is_fs) return false;
        nir_deref_instr *d = nir_src_as_deref(in->src[0]);
        nir_variable *v = d ? nir_deref_instr_get_variable(d) : nullptr;
        if (!v || v->data.mode != nir_var_shader_in) return false;
        if (v->data.location == VARYING_SLOT_POS) {
            b->cursor = nir_before_instr(&in->instr);
            nir_def *fc = nir_load_frag_coord(b);
            if (in->def.num_components < 4) fc = nir_trim_vector(b, fc, in->def.num_components);
            nir_def_replace(&in->def, fc);
            return true;
        }
        if (v->data.location == VARYING_SLOT_PNTC) {
            b->cursor = nir_before_instr(&in->instr);
            nir_def *pc = nir_load_point_coord(b);
            if (in->def.num_components < 2) pc = nir_trim_vector(b, pc, in->def.num_components);
            nir_def_replace(&in->def, pc);
            return true;
        }
        return false;
    }
    case nir_intrinsic_load_tlb_color_brcm: {
        if (!ctx->is_fs) return false;
        b->cursor = nir_before_instr(&in->instr);
        const unsigned rt = nir_src_is_const(in->src[0]) ? nir_src_as_uint(in->src[0]) : 0u;
        const unsigned comp = nir_intrinsic_component(in);
        nir_io_semantics sem{};
        sem.location = FRAG_RESULT_DATA0 + rt;
        sem.num_slots = 1;
        sem.fb_fetch_output = 1;
        nir_def *ld = nir_load_output(b, 4, 32, nir_imm_int(b, 0), .base = static_cast<int>(rt), .component = 0,
                                      .dest_type = nir_type_float32, .io_semantics = sem);
        ctx->reads_outputs = true;
        nir_def_replace(&in->def, nir_channel(b, ld, comp & 3u));
        return true;
    }
    case nir_intrinsic_load_base_instance: {
        b->cursor = nir_before_instr(&in->instr);
        nir_def_replace(&in->def, load_push_u32(b, offsetof(Mali3dVsPush, base_instance)));
        return true;
    }
    case nir_intrinsic_load_first_vertex: {
        b->cursor = nir_before_instr(&in->instr);
        nir_def_replace(&in->def, load_push_u32(b, offsetof(Mali3dVsPush, first_vertex)));
        return true;
    }
    case nir_intrinsic_load_base_vertex: {
        b->cursor = nir_before_instr(&in->instr);
        nir_def_replace(&in->def, load_push_u32(b, offsetof(Mali3dVsPush, base_vertex)));
        return true;
    }
    case nir_intrinsic_get_ssbo_size: {
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[0].ssa, ctx->is_fs ? kRpUboFsBuf : 0u, &va, &sz);
        nir_def_replace(&in->def, sz);
        return true;
    }
    case nir_intrinsic_load_ubo:
    case nir_intrinsic_load_ssbo: {
        const uint32_t base = (in->intrinsic == nir_intrinsic_load_ssbo && ctx->is_fs) ? kRpUboFsBuf : 0u;
        const unsigned ncomp = in->def.num_components;
        const unsigned bsz = in->def.bit_size;
        const unsigned align = nir_intrinsic_align_mul(in) ? nir_intrinsic_align_mul(in) : (bsz / 8u);
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[0].ssa, base, &va, &sz);
        nir_def *off32 = in->src[1].ssa;
        nir_def *ok = in_range(b, va, off32, sz, (ncomp * bsz) / 8u);
        nir_def *addr = nir_iadd(b, va, nir_u2u64(b, off32));
        nir_variable *res =
            nir_local_variable_create(b->impl, glsl_vector_type(uint_base_type(bsz), ncomp), "mali_ld");
        nir_push_if(b, ok);
        {
            nir_def *val = nir_load_global(b, ncomp, bsz, addr, .align_mul = align);
            nir_store_var(b, res, val, (1u << ncomp) - 1u);
        }
        nir_push_else(b, nullptr);
        {
            nir_store_var(b, res, nir_imm_zero(b, ncomp, bsz), (1u << ncomp) - 1u);
        }
        nir_pop_if(b, nullptr);
        nir_def_replace(&in->def, nir_load_var(b, res));
        return true;
    }
    case nir_intrinsic_store_ssbo: {
        const uint32_t base = ctx->is_fs ? kRpUboFsBuf : 0u;
        nir_def *val = in->src[0].ssa;
        const unsigned bsz = val->bit_size;
        const unsigned wmask = nir_intrinsic_write_mask(in);
        const unsigned align = nir_intrinsic_align_mul(in) ? nir_intrinsic_align_mul(in) : (bsz / 8u);
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[1].ssa, base, &va, &sz);
        nir_def *off32 = in->src[2].ssa;
        const uint32_t hi_lane = wmask ? static_cast<uint32_t>(32 - __builtin_clz(wmask)) : 1u;
        nir_def *ok = in_range(b, va, off32, sz, (hi_lane * bsz) / 8u);
        nir_def *addr = nir_iadd(b, va, nir_u2u64(b, off32));
        nir_push_if(b, ok);
        {
            nir_store_global(b, val, addr, .write_mask = wmask, .align_mul = align);
        }
        nir_pop_if(b, nullptr);
        nir_instr_remove(&in->instr);
        return true;
    }
    case nir_intrinsic_ssbo_atomic:
    case nir_intrinsic_ssbo_atomic_swap: {
        const uint32_t base = ctx->is_fs ? kRpUboFsBuf : 0u;
        const bool is_swap = (in->intrinsic == nir_intrinsic_ssbo_atomic_swap);
        const unsigned bsz = in->def.bit_size;
        const nir_atomic_op aop = nir_intrinsic_atomic_op(in);
        b->cursor = nir_before_instr(&in->instr);
        nir_def *va = nullptr, *sz = nullptr;
        load_binding_entry(b, in->src[0].ssa, base, &va, &sz);
        nir_def *off32 = in->src[1].ssa;
        nir_def *ok = in_range(b, va, off32, sz, bsz / 8u);
        nir_def *addr = nir_iadd(b, va, nir_u2u64(b, off32));
        nir_variable *res =
            nir_local_variable_create(b->impl, glsl_scalar_type(uint_base_type(bsz)), "mali_atom");
        nir_push_if(b, ok);
        {
            nir_def *r = is_swap ? nir_global_atomic_swap(b, bsz, addr, in->src[2].ssa, in->src[3].ssa,
                                                          .atomic_op = aop)
                                 : nir_global_atomic(b, bsz, addr, in->src[2].ssa, .atomic_op = aop);
            nir_store_var(b, res, r, 1u);
        }
        nir_push_else(b, nullptr);
        {
            nir_store_var(b, res, nir_imm_zero(b, 1, bsz), 1u);
        }
        nir_pop_if(b, nullptr);
        nir_def_replace(&in->def, nir_load_var(b, res));
        return true;
    }
    default:
        return false;
    }
}

/* ---- Post-pan_postprocess_nir sysval lowering (viewport, noperspective, rt_conversion) ---- */

struct PostSysvalCtx {
    uint32_t nopersp_mask;
    uint32_t nrt;
    const enum mf_format *rt_fmt;
};

bool lower_post_vs_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    const auto *ctx = static_cast<const PostSysvalCtx *>(data);
    b->cursor = nir_before_instr(&in->instr);
    switch (in->intrinsic) {
    case nir_intrinsic_load_viewport_scale: {
        nir_def *v = nir_vec3(b, load_push_u32(b, offsetof(Mali3dVsPush, vp_scale[0])),
                              load_push_u32(b, offsetof(Mali3dVsPush, vp_scale[1])),
                              load_push_u32(b, offsetof(Mali3dVsPush, vp_scale[2])));
        nir_def_replace(&in->def, v);
        return true;
    }
    case nir_intrinsic_load_viewport_offset: {
        nir_def *v = nir_vec3(b, load_push_u32(b, offsetof(Mali3dVsPush, vp_offset[0])),
                              load_push_u32(b, offsetof(Mali3dVsPush, vp_offset[1])),
                              load_push_u32(b, offsetof(Mali3dVsPush, vp_offset[2])));
        nir_def_replace(&in->def, v);
        return true;
    }
    case nir_intrinsic_load_noperspective_varyings_pan: {
        nir_def_replace(&in->def, nir_imm_int(b, static_cast<int>(ctx->nopersp_mask)));
        return true;
    }
    case nir_intrinsic_load_raw_vertex_offset: {
        /* SR36 (VERTEX_OFFSET) already offsets r60 in Valhall malloc_idvs. */
        nir_def_replace(&in->def, nir_imm_int(b, 0));
        return true;
    }
    default:
        return false;
    }
}

bool lower_post_fs_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    const auto *ctx = static_cast<const PostSysvalCtx *>(data);
    if (in->intrinsic == nir_intrinsic_load_blend_const_color_rgba) {
        b->cursor = nir_before_instr(&in->instr);
        nir_def *c = nir_vec4(b, load_push_u32(b, offsetof(Mali3dFsPush, blend_color[0])),
                              load_push_u32(b, offsetof(Mali3dFsPush, blend_color[1])),
                              load_push_u32(b, offsetof(Mali3dFsPush, blend_color[2])),
                              load_push_u32(b, offsetof(Mali3dFsPush, blend_color[3])));
        if (in->def.bit_size == 16) c = nir_f2f16(b, c);
        nir_def_replace(&in->def, c);
        return true;
    }
    if (in->intrinsic != nir_intrinsic_load_rt_conversion_pan) return false;
    const unsigned rt = nir_intrinsic_base(in);
    const enum mf_format fmt = (rt < ctx->nrt) ? ctx->rt_fmt[rt] : MF_FORMAT_BGRA8_UNORM;
    const Mali3dRtFmtInfo fi = mali_3d_rt_fmt_info(fmt);
    const uint32_t word = (fi.conv_mem_fmt & 0x3FFFFFu) | (fi.is_raw ? (1u << 22) : 0u);
    b->cursor = nir_before_instr(&in->instr);
    nir_def_replace(&in->def, nir_imm_int(b, static_cast<int>(word)));
    return true;
}

uint32_t collect_nopersp_mask(const nir_shader *fs, const struct pan_varying_layout *layout) {
    uint32_t mask = 0u;
    nir_foreach_shader_in_variable(var, fs) {
        if (var->data.interpolation != INTERP_MODE_NOPERSPECTIVE) continue;
        if (var->data.location >= VARYING_SLOT_VAR0 && var->data.location < VARYING_SLOT_VAR0 + 32) {
            const unsigned idx = static_cast<unsigned>(var->data.location - VARYING_SLOT_VAR0);
            if (pan_varying_layout_find_slot(layout, static_cast<gl_varying_slot>(var->data.location)) != nullptr) {
                mask |= (1u << idx);
            }
        }
    }
    return mask;
}

void copy_fau_consts(const struct pan_shader_info *info, uint32_t reserved, uint32_t *out_words,
                     uint32_t *out_slots, uint32_t out_consts[MALI_3D_MAX_FAU_WORDS],
                     uint8_t out_mask[(MALI_3D_MAX_FAU_WORDS + 7u) / 8u]) {
    const uint32_t total = (info->fau.count > reserved) ? info->fau.count : reserved;
    const uint32_t n = (total < MALI_3D_MAX_FAU_WORDS) ? total : MALI_3D_MAX_FAU_WORDS;
    *out_words = n;
    *out_slots = (total + 1u) / 2u;
    memset(out_consts, 0, sizeof(uint32_t) * MALI_3D_MAX_FAU_WORDS);
    memset(out_mask, 0, (MALI_3D_MAX_FAU_WORDS + 7u) / 8u);
    for (uint32_t w = reserved; w < n; ++w) {
        if (BITSET_TEST(info->fau.is_const, w)) {
            out_consts[w] = info->fau.words[w].constant;
            out_mask[w >> 3] |= static_cast<uint8_t>(1u << (w & 7u));
        }
    }
}

bool compile_vs_fs_internal(nir_shader *vs, nir_shader *fs, uint32_t nattrs, const uint8_t *attr_loc,
                            const uint8_t *attr_type, const uint8_t *attr_comps, const enum mf_format *rt_fmt,
                            uint32_t nrt, const struct mf_fs_ms *ms, struct util_dynarray *vs_bin,
                            struct util_dynarray *fs_bin, struct pan_shader_info *vs_info,
                            struct pan_shader_info *fs_info, uint32_t *out_vary_size, bool *out_reads_outputs,
                            FILE *log) {
    if (!vs || !fs) return false;
    const struct pan_model *model = pan_get_model(MALI_3D_GPU_ID, 0u, 4u, 0ULL);
    if (!model) return false;

    vs->options = pan_get_nir_shader_compiler_options(MALI_3D_ARCH, MESA_SHADER_VERTEX, false);
    fs->options = pan_get_nir_shader_compiler_options(MALI_3D_ARCH, MESA_SHADER_FRAGMENT, false);
    vs->info.separate_shader = true;
    fs->info.separate_shader = true;

    /* 1. Lower VS [[stage_in]] attributes to global loads before removing shader_in vars. */
    VsInputCtx vctx = {nattrs, attr_loc, attr_type, attr_comps};
    NIR_PASS(_, vs, nir_shader_intrinsics_pass, lower_vs_input_deref, nir_metadata_none, &vctx);
    NIR_PASS(_, vs, nir_remove_dead_variables, nir_var_shader_in, nullptr);

    /* 2. Lower UBOs, SSBOs, atomics, frag_coord, point_coord, framebuffer fetch. */
    StageIoCtx vio = {false, nrt, rt_fmt, false};
    StageIoCtx fio = {true, nrt, rt_fmt, false};
    NIR_PASS(_, vs, nir_shader_intrinsics_pass, lower_mali_3d_io_instr, nir_metadata_none, &vio);
    NIR_PASS(_, fs, nir_shader_intrinsics_pass, lower_mali_3d_io_instr, nir_metadata_none, &fio);

    /* Remove VARYING_SLOT_POS / VARYING_SLOT_PNTC input variables in FS now that loads are intrinsics. */
    NIR_PASS(_, fs, nir_remove_dead_variables, nir_var_shader_in, nullptr);

    NIR_PASS(_, vs, nir_lower_vars_to_ssa);
    NIR_PASS(_, fs, nir_lower_vars_to_ssa);
    NIR_PASS(_, vs, nir_lower_system_values);
    NIR_PASS(_, fs, nir_lower_system_values);

    /* 3. Assign IO locations & lower derefs to load_interpolated_input / store_output. */
    nir_assign_io_var_locations(vs, nir_var_shader_out);
    nir_assign_io_var_locations(fs, nir_var_shader_in);
    nir_assign_io_var_locations(fs, nir_var_shader_out);

    NIR_PASS(_, vs, nir_lower_var_copies);
    NIR_PASS(_, fs, nir_lower_var_copies);
    NIR_PASS(_, vs, nir_lower_io, nir_var_shader_out, glsl_count_attribute_slots, (nir_lower_io_options)0);
    NIR_PASS(_, fs, nir_lower_io, nir_var_shader_in | nir_var_shader_out, glsl_count_attribute_slots,
             nir_lower_io_use_interpolated_input_intrinsics);
    if (ms && ms->soft_blend) {
        nir_lower_blend_options bopts{};
        for (uint32_t i = 0; i < nrt && i < MF_MAX_RTS; ++i) {
            bopts.rt[i].format = static_cast<enum pipe_format>(mali_3d_mf_to_pipe_format(rt_fmt[i]));
            bopts.rt[i].colormask = 0xFu;
            bopts.rt[i].rgb.func = static_cast<enum pipe_blend_func>(ms->blend[i].func_rgb);
            bopts.rt[i].rgb.src_factor = static_cast<enum pipe_blendfactor>(ms->blend[i].src_rgb);
            bopts.rt[i].rgb.dst_factor = static_cast<enum pipe_blendfactor>(ms->blend[i].dst_rgb);
            bopts.rt[i].alpha.func = static_cast<enum pipe_blend_func>(ms->blend[i].func_a);
            bopts.rt[i].alpha.src_factor = static_cast<enum pipe_blendfactor>(ms->blend[i].src_a);
            bopts.rt[i].alpha.dst_factor = static_cast<enum pipe_blendfactor>(ms->blend[i].dst_a);
        }
        NIR_PASS(_, fs, nir_lower_blend, &bopts);
        if (fs->info.outputs_read != 0u) fio.reads_outputs = true;
    }
    NIR_PASS(_, vs, nir_opt_constant_folding);
    NIR_PASS(_, fs, nir_opt_constant_folding);
    NIR_PASS(_, vs, nir_opt_dce);
    NIR_PASS(_, fs, nir_opt_dce);

    /* 4. Panfrost preprocess + shared compact varying layout (built authoritatively from VS). */
    pan_preprocess_nir(vs, MALI_3D_ARCH);
    pan_preprocess_nir(fs, MALI_3D_ARCH);

    struct pan_varying_layout vlayout{};
    pan_varying_collect_formats(&vlayout, vs, MALI_3D_ARCH);
    pan_build_varying_layout_compact(&vlayout, vs, MALI_3D_ARCH);
    const uint32_t nopersp = collect_nopersp_mask(fs, &vlayout);

    /* 5. Panfrost postprocess + late sysval lowering + Valhall v10 compile. */
    struct pan_compile_inputs vs_in{};
    vs_in.arch = MALI_3D_ARCH;
    vs_in.model = model;
    vs_in.fau.reserved = sizeof(Mali3dVsPush) / 4u;
    vs_in.fau.pushable_ubos = 0u;
    vs_in.fau.promote_immediates = false;
    vs_in.varying_layout = &vlayout;

    struct pan_compile_inputs fs_in{};
    fs_in.arch = MALI_3D_ARCH;
    fs_in.model = model;
    fs_in.fau.reserved = sizeof(Mali3dFsPush) / 4u;
    fs_in.fau.pushable_ubos = 0u;
    fs_in.fau.promote_immediates = false;
    fs_in.varying_layout = &vlayout;
    fs_in.fragcolor_nr_cbufs = nrt ? nrt : 1u;

    memset(vs_info, 0, sizeof(*vs_info));
    memset(fs_info, 0, sizeof(*fs_info));
    pan_postprocess_nir(vs, &vs_in, vs_info);
    pan_postprocess_nir(fs, &fs_in, fs_info);

    PostSysvalCtx post_ctx = {nopersp, nrt, rt_fmt};
    NIR_PASS(_, vs, nir_shader_intrinsics_pass, lower_post_vs_sysvals, nir_metadata_control_flow, &post_ctx);
    NIR_PASS(_, fs, nir_shader_intrinsics_pass, lower_post_fs_sysvals, nir_metadata_control_flow, &post_ctx);

    pan_shader_compile(vs, &vs_in, vs_bin, vs_info);
    pan_shader_compile(fs, &fs_in, fs_bin, fs_info);

    if (vs_bin->size == 0u || (vs_bin->size % 8u) != 0u || fs_bin->size == 0u || (fs_bin->size % 8u) != 0u) {
        if (log) {
            fprintf(log, "[mfrp-mali] pan_shader_compile empty/unaligned binary (vs=%u B, fs=%u B)\n",
                    vs_bin->size, fs_bin->size);
        }
        return false;
    }

    *out_vary_size = vlayout.generic_size_B;
    *out_reads_outputs = fio.reads_outputs || (fs_info->fs.outputs_read != 0u);
    return true;
}

} // namespace

extern "C" {

bool mf_mali_render_compile_host(struct nir_shader *vs, struct nir_shader *fs, uint32_t nattrs,
                                 const uint8_t *attr_loc, const uint8_t *attr_type, const uint8_t *attr_comps,
                                 const enum mf_format *rt_fmt, uint32_t nrt, const struct mf_fs_ms *ms,
                                 Mali3dCompileResult *res, FILE *log) {
    if (!res) return false;
    memset(res, 0, sizeof(*res));
    glsl_type_singleton_init_or_ref();

    struct util_dynarray vs_bin = UTIL_DYNARRAY_INIT;
    struct util_dynarray fs_bin = UTIL_DYNARRAY_INIT;
    struct pan_shader_info vs_info{};
    struct pan_shader_info fs_info{};
    uint32_t vary_size = 0u;
    bool reads_outputs = false;

    const bool ok = compile_vs_fs_internal(vs, fs, nattrs, attr_loc, attr_type, attr_comps, rt_fmt, nrt, ms,
                                           &vs_bin, &fs_bin, &vs_info, &fs_info, &vary_size, &reads_outputs, log);
    ralloc_free(vs);
    ralloc_free(fs);
    if (!ok) {
        util_dynarray_fini(&vs_bin);
        util_dynarray_fini(&fs_bin);
        return false;
    }

    res->vs_code = static_cast<uint64_t *>(malloc(vs_bin.size));
    res->fs_code = static_cast<uint64_t *>(malloc(fs_bin.size));
    if (!res->vs_code || !res->fs_code) {
        free(res->vs_code);
        free(res->fs_code);
        memset(res, 0, sizeof(*res));
        util_dynarray_fini(&vs_bin);
        util_dynarray_fini(&fs_bin);
        return false;
    }
    memcpy(res->vs_code, vs_bin.data, vs_bin.size);
    memcpy(res->fs_code, fs_bin.data, fs_bin.size);
    res->vs_bytes = vs_bin.size;
    res->fs_bytes = fs_bin.size;
    res->vary_size = vary_size;
    res->vs_secondary_offset = vs_info.vs.secondary_offset;
    res->vs_has_secondary = vs_info.vs.secondary_enable;
    res->vs_preload = mali_preload_r48_63(vs_info.preload);
    res->vs_sec_preload = mali_preload_r48_63(vs_info.vs.secondary_preload);
    res->fs_preload = mali_preload_r48_63(fs_info.preload);
    res->vs_work_regs = vs_info.work_reg_count;
    res->fs_work_regs = fs_info.work_reg_count;
    res->fs_reads_outputs = reads_outputs;
    res->fs_can_discard = fs_info.fs.can_discard;
    res->fs_writes_depth = fs_info.fs.writes_depth;

    util_dynarray_fini(&vs_bin);
    util_dynarray_fini(&fs_bin);
    return true;
}

bool mf_mali_render_compile(struct mf_device *dev, struct nir_shader *vs, struct nir_shader *fs, uint32_t nattrs,
                            const uint8_t *attr_loc, const uint8_t *attr_type, const uint8_t *attr_comps,
                            const enum mf_format *rt_fmt, uint32_t nrt, const struct mf_fs_ms *ms,
                            struct mf_render_pipeline *out, FILE *log) {
    (void)dev;
    memset(out, 0, sizeof(*out));
    const uint32_t conn = mf_mali_get_conn();
    if (!conn || !vs || !fs) {
        if (vs) ralloc_free(vs);
        if (fs) ralloc_free(fs);
        return false;
    }
    for (uint32_t i = 0; i < nrt && i < MF_MAX_RTS; ++i) {
        if (!mali_3d_rt_fmt_info(rt_fmt[i]).supported) {
            if (log) fprintf(log, "[mfrp-mali] unsupported RT%u format %d\n", i, (int)rt_fmt[i]);
            ralloc_free(vs);
            ralloc_free(fs);
            return false;
        }
    }

    auto *prog = static_cast<Mali3dProg *>(calloc(1, sizeof(Mali3dProg)));
    if (!prog) {
        ralloc_free(vs);
        ralloc_free(fs);
        return false;
    }

    struct util_dynarray vs_bin = UTIL_DYNARRAY_INIT;
    struct util_dynarray fs_bin = UTIL_DYNARRAY_INIT;
    struct pan_shader_info vs_info{};
    struct pan_shader_info fs_info{};
    uint32_t vary_size = 0u;
    bool reads_outputs = false;

    const bool ok = compile_vs_fs_internal(vs, fs, nattrs, attr_loc, attr_type, attr_comps, rt_fmt, nrt, ms, &vs_bin,
                                           &fs_bin, &vs_info, &fs_info, &vary_size, &reads_outputs, log);
    ralloc_free(vs);
    ralloc_free(fs);
    if (!ok) {
        util_dynarray_fini(&vs_bin);
        util_dynarray_fini(&fs_bin);
        free(prog);
        return false;
    }

    const uint64_t vs_alloc = (static_cast<uint64_t>(vs_bin.size) + 4095ULL) & ~4095ULL;
    const uint64_t fs_alloc = (static_cast<uint64_t>(fs_bin.size) + 4095ULL) & ~4095ULL;
    if (!mf_mali_bo_alloc_raw(conn, vs_alloc ? vs_alloc : 4096ULL, MALUM_MALI_BO_EXEC, true, &prog->vs_bo) ||
        !mf_mali_bo_alloc_raw(conn, fs_alloc ? fs_alloc : 4096ULL, MALUM_MALI_BO_EXEC, true, &prog->fs_bo)) {
        mf_mali_bo_free_raw(conn, &prog->vs_bo);
        mf_mali_bo_free_raw(conn, &prog->fs_bo);
        util_dynarray_fini(&vs_bin);
        util_dynarray_fini(&fs_bin);
        free(prog);
        return false;
    }
    memcpy(prog->vs_bo.cpu, vs_bin.data, vs_bin.size);
    memcpy(prog->fs_bo.cpu, fs_bin.data, fs_bin.size);

    prog->vs_size = vs_bin.size;
    prog->fs_size = fs_bin.size;
    prog->vs_secondary_offset = vs_info.vs.secondary_offset;
    prog->vs_has_secondary = vs_info.vs.secondary_enable;
    prog->vs_needs_extended_fifo = vs_info.vs.needs_extended_fifo;
    prog->vs_writes_point_size = vs_info.vs.writes_point_size;
    prog->vary_size = vary_size;

    prog->vs_preload = mali_preload_r48_63(vs_info.preload);
    prog->vs_sec_preload = mali_preload_r48_63(vs_info.vs.secondary_preload);
    prog->fs_preload = mali_preload_r48_63(fs_info.preload);
    prog->vs_reg_alloc = (vs_info.work_reg_count <= 32u) ? 2u : 0u;
    prog->vs_sec_reg_alloc = (vs_info.vs.secondary_work_reg_count <= 32u) ? 2u : 0u;
    prog->fs_reg_alloc = (fs_info.work_reg_count <= 32u) ? 2u : 0u;
    prog->vs_tls_size = vs_info.tls_size;
    prog->fs_tls_size = fs_info.tls_size;

    copy_fau_consts(&vs_info, sizeof(Mali3dVsPush) / 4u, &prog->vs_fau_words, &prog->vs_fau_slots, prog->vs_fau_consts,
                    prog->vs_fau_const_mask);
    copy_fau_consts(&fs_info, sizeof(Mali3dFsPush) / 4u, &prog->fs_fau_words, &prog->fs_fau_slots, prog->fs_fau_consts,
                    prog->fs_fau_const_mask);

    prog->fs_writes_depth = fs_info.fs.writes_depth;
    prog->fs_writes_stencil = fs_info.fs.writes_stencil;
    prog->fs_can_discard = fs_info.fs.can_discard;
    prog->fs_can_early_z = fs_info.fs.can_early_z;
    prog->fs_can_fpk = fs_info.fs.can_fpk && !reads_outputs;
    prog->fs_reads_frag_coord = fs_info.fs.reads_frag_coord;
    prog->fs_reads_point_coord = fs_info.fs.reads_point_coord;
    prog->fs_reads_outputs = reads_outputs;
    prog->fs_requires_helpers = fs_info.contains_barrier || (fs_info.fs.can_discard && fs_info.fs.reads_frag_coord);
    prog->alpha_to_one = ms ? ms->alpha_to_one : false;
    prog->alpha_to_coverage = ms ? ms->alpha_to_coverage : false;

    prog->nrt = (nrt <= MF_MAX_RTS) ? nrt : MF_MAX_RTS;
    for (uint32_t i = 0; i < prog->nrt; ++i) prog->rt_fmt[i] = rt_fmt[i];
    prog->nattrs = (nattrs <= MALI_3D_MAX_ATTRS) ? nattrs : MALI_3D_MAX_ATTRS;
    for (uint32_t i = 0; i < prog->nattrs; ++i) {
        prog->attr_loc[i] = attr_loc[i];
        prog->attr_type[i] = attr_type[i];
        prog->attr_comps[i] = attr_comps[i];
    }

    out->vs.qpu_count = vs_bin.size / 8u;
    out->fs.qpu_count = fs_bin.size / 8u;
    out->fs.reads_position = prog->fs_reads_frag_coord;
    out->fs.prog_data = reinterpret_cast<struct v3d_prog_data *>(prog);
    out->num_vattrs = prog->nattrs;
    for (uint32_t i = 0; i < prog->nattrs; ++i) out->vattr_components[i] = attr_comps[i];

    util_dynarray_fini(&vs_bin);
    util_dynarray_fini(&fs_bin);

    static uint64_t s_compiles = 0;
    const uint64_t n = __atomic_add_fetch(&s_compiles, 1ULL, __ATOMIC_RELAXED);
    if (n <= 16ULL || (n % 32ULL) == 0ULL) {
        mfws_log("[mfrp-mali] compiled 3D #%llu: VS=%u B (sec=%d vary=%u B) FS=%u B (nrt=%u attrs=%u fbf=%d)",
                 (unsigned long long)n, prog->vs_size, prog->vs_has_secondary ? 1 : 0, prog->vary_size,
                 prog->fs_size, prog->nrt, prog->nattrs, prog->fs_reads_outputs ? 1 : 0);
    }
    return true;
}

void mf_mali_render_destroy(struct mf_device *dev, struct mf_render_pipeline *p) {
    (void)dev;
    if (!p) return;
    auto *prog = reinterpret_cast<Mali3dProg *>(p->fs.prog_data);
    if (prog) {
        const uint32_t conn = mf_mali_get_conn();
        if (conn) {
            mf_mali_bo_free_raw(conn, &prog->vs_bo);
            mf_mali_bo_free_raw(conn, &prog->fs_bo);
        }
        free(prog);
    }
    memset(p, 0, sizeof(*p));
}

/* ---- Internal fullscreen preload shader (linear RT or D32F -> tilebuffer LOAD) ---- */

bool mali_3d_compile_preload(uint32_t conn, enum mf_format fmt, uint32_t rt_idx, bool is_depth, Mali3dProg *out) {
    memset(out, 0, sizeof(*out));
    const Mali3dRtFmtInfo fi = is_depth ? Mali3dRtFmtInfo{} : mali_3d_rt_fmt_info(fmt);
    if (!is_depth && !fi.supported) return false;

    const nir_shader_compiler_options *vs_opts =
        pan_get_nir_shader_compiler_options(MALI_3D_ARCH, MESA_SHADER_VERTEX, false);
    const nir_shader_compiler_options *fs_opts =
        pan_get_nir_shader_compiler_options(MALI_3D_ARCH, MESA_SHADER_FRAGMENT, false);

    /* Fullscreen triangle VS: vid 0=(-1,-1), 1=(3,-1), 2=(-1,3). */
    nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, vs_opts, "mali_preload_vs");
    nir_variable *vpos = nir_variable_create(vb.shader, nir_var_shader_out, glsl_vec4_type(), "gl_Position");
    vpos->data.location = VARYING_SLOT_POS;
    nir_def *vid = nir_load_raw_vertex_id(&vb);
    nir_def *x = nir_bcsel(&vb, nir_ieq_imm(&vb, vid, 1), nir_imm_float(&vb, 3.0f), nir_imm_float(&vb, -1.0f));
    nir_def *y = nir_bcsel(&vb, nir_ieq_imm(&vb, vid, 2), nir_imm_float(&vb, 3.0f), nir_imm_float(&vb, -1.0f));
    nir_store_var(&vb, vpos, nir_vec4(&vb, x, y, nir_imm_float(&vb, 0.0f), nir_imm_float(&vb, 1.0f)), 0xFu);

    /* Fullscreen linear read FS: Mali3dFsPush.table_va = base_va, Mali3dFsPush.pad[31:0] = row_stride. */
    nir_builder fb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, fs_opts, "mali_preload_fs");
    nir_def *fc = nir_load_frag_coord(&fb);
    nir_def *px = nir_f2u32(&fb, nir_channel(&fb, fc, 0));
    nir_def *py = nir_f2u32(&fb, nir_channel(&fb, fc, 1));
    nir_def *base_va = load_push_u64(&fb, 0u);
    nir_def *stride = load_push_u32(&fb, 8u);
    const uint32_t cpp = is_depth ? 4u : fi.cpp;
    nir_def *off = nir_iadd(&fb, nir_imul(&fb, py, stride), nir_imul_imm(&fb, px, static_cast<int>(cpp)));
    nir_def *addr = nir_iadd(&fb, base_va, nir_u2u64(&fb, off));

    if (is_depth) {
        nir_variable *zd = nir_variable_create(fb.shader, nir_var_shader_out, glsl_float_type(), "gl_FragDepth");
        zd->data.location = FRAG_RESULT_DEPTH;
        nir_def *zval = nir_load_global(&fb, 1, 32, addr, .align_mul = 4);
        nir_store_var(&fb, zd, zval, 1u);
    } else {
        const glsl_type *otype = fi.is_int ? glsl_uvec4_type() : glsl_vec4_type();
        nir_variable *cout = nir_variable_create(fb.shader, nir_var_shader_out, otype, "out_color");
        cout->data.location = FRAG_RESULT_DATA0 + rt_idx;
        nir_def *rgba = nullptr;
        if (fi.internal_fmt == MALI_CB_INT_R8G8B8A8) {
            nir_def *w = (fi.cpp == 4u)   ? nir_load_global(&fb, 1, 32, addr, .align_mul = 4)
                         : (fi.cpp == 2u) ? nir_u2u32(&fb, nir_load_global(&fb, 1, 16, addr, .align_mul = 2))
                                          : nir_u2u32(&fb, nir_load_global(&fb, 1, 8, addr, .align_mul = 1));
            nir_def *b0 = nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 0, 8)), 1.0f / 255.0f);
            nir_def *b1 = nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 8, 8)), 1.0f / 255.0f);
            nir_def *b2 = nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 16, 8)), 1.0f / 255.0f);
            nir_def *b3 = nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 24, 8)), 1.0f / 255.0f);
            if (fi.swizzle == MALI_SWIZZLE_BGRA)
                rgba = nir_vec4(&fb, b2, b1, b0, b3);
            else if (fi.cpp == 1u)
                rgba = nir_vec4(&fb, b0, nir_imm_float(&fb, 0.0f), nir_imm_float(&fb, 0.0f), nir_imm_float(&fb, 1.0f));
            else if (fi.cpp == 2u)
                rgba = nir_vec4(&fb, b0, b1, nir_imm_float(&fb, 0.0f), nir_imm_float(&fb, 1.0f));
            else
                rgba = nir_vec4(&fb, b0, b1, b2, b3);
        } else if (fi.internal_fmt == MALI_CB_INT_RGBA16F) {
            nir_def *h = nir_load_global(&fb, 4, 16, addr, .align_mul = 8);
            rgba = nir_f2f32(&fb, h);
        } else if (fi.internal_fmt == MALI_CB_INT_RG16F) {
            nir_def *h = nir_f2f32(&fb, nir_load_global(&fb, 2, 16, addr, .align_mul = 4));
            rgba = nir_vec4(&fb, nir_channel(&fb, h, 0), nir_channel(&fb, h, 1), nir_imm_float(&fb, 0.0f),
                            nir_imm_float(&fb, 1.0f));
        } else if (fi.internal_fmt == MALI_CB_INT_R16F) {
            nir_def *h = nir_f2f32(&fb, nir_load_global(&fb, 1, 16, addr, .align_mul = 2));
            rgba = nir_vec4(&fb, h, nir_imm_float(&fb, 0.0f), nir_imm_float(&fb, 0.0f), nir_imm_float(&fb, 1.0f));
        } else if (fi.internal_fmt == MALI_CB_INT_R10G10B10A2) {
            nir_def *w = nir_load_global(&fb, 1, 32, addr, .align_mul = 4);
            nir_def *c0 =
                nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 0, 10)), 1.0f / 1023.0f);
            nir_def *c1 =
                nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 10, 10)), 1.0f / 1023.0f);
            nir_def *c2 =
                nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 20, 10)), 1.0f / 1023.0f);
            nir_def *c3 = nir_fmul_imm(&fb, nir_u2f32(&fb, nir_ubitfield_extract_imm(&fb, w, 30, 2)), 1.0f / 3.0f);
            rgba = (fi.swizzle == MALI_SWIZZLE_BGRA) ? nir_vec4(&fb, c2, c1, c0, c3) : nir_vec4(&fb, c0, c1, c2, c3);
        } else if (fi.cpp == 16u) {
            rgba = nir_load_global(&fb, 4, 32, addr, .align_mul = 16);
        } else if (fi.cpp == 8u) {
            nir_def *v = nir_load_global(&fb, 2, 32, addr, .align_mul = 8);
            rgba = nir_vec4(&fb, nir_channel(&fb, v, 0), nir_channel(&fb, v, 1), nir_imm_int(&fb, 0),
                            nir_imm_int(&fb, 0));
        } else if (fi.cpp == 4u) {
            nir_def *v = nir_load_global(&fb, 1, 32, addr, .align_mul = 4);
            rgba = nir_vec4(&fb, v, nir_imm_int(&fb, 0), nir_imm_int(&fb, 0), nir_imm_int(&fb, 0));
        } else if (fi.cpp == 2u) {
            nir_def *v = nir_u2u32(&fb, nir_load_global(&fb, 1, 16, addr, .align_mul = 2));
            rgba = nir_vec4(&fb, v, nir_imm_int(&fb, 0), nir_imm_int(&fb, 0), nir_imm_int(&fb, 0));
        } else {
            nir_def *v = nir_u2u32(&fb, nir_load_global(&fb, 1, 8, addr, .align_mul = 1));
            rgba = nir_vec4(&fb, v, nir_imm_int(&fb, 0), nir_imm_int(&fb, 0), nir_imm_int(&fb, 0));
        }
        nir_store_var(&fb, cout, rgba, 0xFu);
    }

    enum mf_format fmts[MF_MAX_RTS] = {MF_FORMAT_BGRA8_UNORM, MF_FORMAT_BGRA8_UNORM, MF_FORMAT_BGRA8_UNORM,
                                       MF_FORMAT_BGRA8_UNORM};
    if (!is_depth && rt_idx < MF_MAX_RTS) fmts[rt_idx] = fmt;

    struct util_dynarray vs_bin = UTIL_DYNARRAY_INIT;
    struct util_dynarray fs_bin = UTIL_DYNARRAY_INIT;
    struct pan_shader_info vs_info{};
    struct pan_shader_info fs_info{};
    uint32_t vary_size = 0u;
    bool reads_outputs = false;
    const bool ok = compile_vs_fs_internal(vb.shader, fb.shader, 0u, nullptr, nullptr, nullptr, fmts,
                                           is_depth ? 1u : (rt_idx + 1u), nullptr, &vs_bin, &fs_bin, &vs_info,
                                           &fs_info, &vary_size, &reads_outputs, nullptr);
    ralloc_free(vb.shader);
    ralloc_free(fb.shader);
    if (!ok) {
        util_dynarray_fini(&vs_bin);
        util_dynarray_fini(&fs_bin);
        return false;
    }

    const uint64_t vs_alloc = (static_cast<uint64_t>(vs_bin.size) + 4095ULL) & ~4095ULL;
    const uint64_t fs_alloc = (static_cast<uint64_t>(fs_bin.size) + 4095ULL) & ~4095ULL;
    if (!mf_mali_bo_alloc_raw(conn, vs_alloc ? vs_alloc : 4096ULL, MALUM_MALI_BO_EXEC, true, &out->vs_bo) ||
        !mf_mali_bo_alloc_raw(conn, fs_alloc ? fs_alloc : 4096ULL, MALUM_MALI_BO_EXEC, true, &out->fs_bo)) {
        mf_mali_bo_free_raw(conn, &out->vs_bo);
        mf_mali_bo_free_raw(conn, &out->fs_bo);
        util_dynarray_fini(&vs_bin);
        util_dynarray_fini(&fs_bin);
        return false;
    }
    memcpy(out->vs_bo.cpu, vs_bin.data, vs_bin.size);
    memcpy(out->fs_bo.cpu, fs_bin.data, fs_bin.size);
    out->vs_size = vs_bin.size;
    out->fs_size = fs_bin.size;
    out->vs_secondary_offset = vs_info.vs.secondary_offset;
    out->vs_has_secondary = vs_info.vs.secondary_enable;
    out->vary_size = vary_size;
    out->vs_preload = mali_preload_r48_63(vs_info.preload);
    out->vs_sec_preload = mali_preload_r48_63(vs_info.vs.secondary_preload);
    out->fs_preload = mali_preload_r48_63(fs_info.preload);
    out->vs_reg_alloc = (vs_info.work_reg_count <= 32u) ? 2u : 0u;
    out->vs_sec_reg_alloc = (vs_info.vs.secondary_work_reg_count <= 32u) ? 2u : 0u;
    out->fs_reg_alloc = (fs_info.work_reg_count <= 32u) ? 2u : 0u;
    out->fs_writes_depth = is_depth;
    copy_fau_consts(&vs_info, sizeof(Mali3dVsPush) / 4u, &out->vs_fau_words, &out->vs_fau_slots, out->vs_fau_consts,
                    out->vs_fau_const_mask);
    copy_fau_consts(&fs_info, sizeof(Mali3dFsPush) / 4u, &out->fs_fau_words, &out->fs_fau_slots, out->fs_fau_consts,
                    out->fs_fau_const_mask);
    util_dynarray_fini(&vs_bin);
    util_dynarray_fini(&fs_bin);
    return true;
}

} // extern "C"
