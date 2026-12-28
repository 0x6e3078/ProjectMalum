// SPDX-License-Identifier: MIT
/* Standalone Radxa ROCK 5B (RK3588) Mali-G610 MP4 (Valhall Gen 10 / CSF) 3D Hardware Proof.
 *
 * Compiles Valhall Gen 10 Vertex (IDVS: position + varying) and Fragment shaders via Mesa 26.3.2
 * libpanfrost_only.a and executes 3 live 3D render passes on Mali-G610 silicon via MALUM_MALI_*:
 *   Test 1: Hardware clear-only render pass (128x128 BGRA8 linear writeback)
 *   Test 2: Hardware 3D triangle with interpolated RGB vertex color varying (RUN_IDVS + RUN_FRAGMENT)
 *   Test 3: Hardware depth test (LESS, D32F) + hardware fixed-function SOVER alpha blending
 */

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../malum-kext/rk3588_mali_uapi.h"
#include "../mali/mali_3d_desc.h"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "util/ralloc.h"
#include "util/u_dynarray.h"
extern "C" {
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
}

namespace {

constexpr uint64_t kMaliG610GpuId = 0xA8670005ULL;
constexpr unsigned kArch = 10u;
constexpr uint32_t kFbW = 128u;
constexpr uint32_t kFbH = 128u;
constexpr uint32_t kFbStride = kFbW * 4u;
constexpr uint32_t kFbBytes = kFbStride * kFbH;
constexpr uint32_t kTilerChunkBytes = 2u * 1024u * 1024u;
constexpr uint32_t kGeomBufBytes = 64u * 1024u;

struct alignas(8) VsPush {
    uint64_t vb_va;
    float vp_scale[3];
    float vp_offset[3];
};
static_assert(sizeof(VsPush) == 32u);

struct alignas(8) FsPush {
    uint64_t blend_desc_rt0;
};
static_assert(sizeof(FsPush) == 8u);

struct Vertex {
    float pos[4];
    float col[4];
};
static_assert(sizeof(Vertex) == 32u);

struct MaliBo {
    uint32_t handle = 0u;
    uint64_t gpu_va = 0ULL;
    uint8_t *cpu = nullptr;
    uint64_t size = 0ULL;
};

struct CompiledProg {
    uint8_t *code = nullptr;
    uint32_t code_bytes = 0u;
    struct pan_shader_info info{};
};

bool bo_alloc(io_connect_t conn, uint64_t bytes, uint32_t flags, MaliBo &out) {
    out = {};
    const uint64_t in[2] = {bytes, flags};
    uint64_t res[3] = {0, 0, 0};
    uint32_t cnt = 3;
    if (IOConnectCallScalarMethod(conn, MALUM_MALI_BO_ALLOC, in, 2, res, &cnt) != KERN_SUCCESS || cnt != 3) {
        return false;
    }
    mach_vm_address_t addr = 0;
    mach_vm_size_t msz = 0;
    const IOOptionBits opts =
        kIOMapAnywhere | ((flags & MALUM_MALI_BO_UNCACHED) ? kIOMapWriteThruCache : kIOMapCopybackCache);
    if (IOConnectMapMemory64(conn, (uint32_t)res[0], mach_task_self(), &addr, &msz, opts) != KERN_SUCCESS ||
        !addr || msz < res[2]) {
        const uint64_t h = res[0];
        IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &h, 1, nullptr, nullptr);
        return false;
    }
    out.handle = (uint32_t)res[0];
    out.gpu_va = res[1];
    out.cpu = (uint8_t *)(uintptr_t)addr;
    out.size = res[2];
    memset(out.cpu, 0, (size_t)out.size);
    return true;
}

void bo_free(io_connect_t conn, MaliBo &bo) {
    if (!bo.handle) return;
    if (bo.cpu) IOConnectUnmapMemory64(conn, bo.handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)bo.cpu);
    const uint64_t h = bo.handle;
    IOConnectCallScalarMethod(conn, MALUM_MALI_BO_FREE, &h, 1, nullptr, nullptr);
    bo = {};
}

nir_def *push_u32(nir_builder *b, uint32_t off) {
    return nir_load_push_constant(b, 1, 32, nir_imm_int(b, (int)off), .base = 0, .range = 0);
}

nir_def *push_u64(nir_builder *b, uint32_t off) {
    return nir_pack_64_2x32_split(b, push_u32(b, off), push_u32(b, off + 4u));
}

bool lower_vs_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *) {
    b->cursor = nir_before_instr(&in->instr);
    switch (in->intrinsic) {
    case nir_intrinsic_load_viewport_scale:
        nir_def_replace(&in->def,
                        nir_vec3(b, push_u32(b, offsetof(VsPush, vp_scale[0])),
                                 push_u32(b, offsetof(VsPush, vp_scale[1])),
                                 push_u32(b, offsetof(VsPush, vp_scale[2]))));
        return true;
    case nir_intrinsic_load_viewport_offset:
        nir_def_replace(&in->def,
                        nir_vec3(b, push_u32(b, offsetof(VsPush, vp_offset[0])),
                                 push_u32(b, offsetof(VsPush, vp_offset[1])),
                                 push_u32(b, offsetof(VsPush, vp_offset[2]))));
        return true;
    case nir_intrinsic_load_noperspective_varyings_pan:
    case nir_intrinsic_load_first_vertex:
    case nir_intrinsic_load_base_instance:
        nir_def_replace(&in->def, nir_imm_int(b, 0));
        return true;
    default:
        return false;
    }
}

bool lower_fs_sysvals(nir_builder *b, nir_intrinsic_instr *in, void *) {
    if (in->intrinsic != nir_intrinsic_load_blend_descriptor_pan) return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *lo = push_u32(b, offsetof(FsPush, blend_desc_rt0));
    nir_def *hi = push_u32(b, offsetof(FsPush, blend_desc_rt0) + 4u);
    if (in->def.num_components == 2 && in->def.bit_size == 32) {
        nir_def_replace(&in->def, nir_vec2(b, lo, hi));
    } else {
        nir_def_replace(&in->def, nir_pack_64_2x32_split(b, lo, hi));
    }
    return true;
}

bool compile_test_vs_fs(const struct pan_model *model, CompiledProg &vs_out, CompiledProg &fs_out,
                        struct pan_varying_layout &vlayout) {
    const nir_shader_compiler_options *vs_opts = pan_get_nir_shader_compiler_options(kArch, MESA_SHADER_VERTEX, false);
    const nir_shader_compiler_options *fs_opts =
        pan_get_nir_shader_compiler_options(kArch, MESA_SHADER_FRAGMENT, false);

    /* 1. Build VS: reads Vertex[vertex_id] from FAU vb_va -> outputs POS + VAR0(color). */
    nir_builder vb = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, vs_opts, "mali3d_vs");
    nir_variable *out_pos = nir_variable_create(vb.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    out_pos->data.location = VARYING_SLOT_POS;
    nir_variable *out_col = nir_variable_create(vb.shader, nir_var_shader_out, glsl_vec4_type(), "col");
    out_col->data.location = VARYING_SLOT_VAR0;

    nir_def *vid = nir_load_vertex_id(&vb);
    nir_def *base = push_u64(&vb, offsetof(VsPush, vb_va));
    nir_def *vaddr = nir_iadd(&vb, base, nir_u2u64(&vb, nir_imul_imm(&vb, vid, sizeof(Vertex))));
    nir_def *pos = nir_load_global(&vb, 4, 32, vaddr, .align_mul = 16);
    nir_def *col = nir_load_global(&vb, 4, 32, nir_iadd_imm(&vb, vaddr, 16), .align_mul = 16);
    nir_store_var(&vb, out_pos, pos, 0xF);
    nir_store_var(&vb, out_col, col, 0xF);
    vb.shader->info.outputs_written = BITFIELD64_BIT(VARYING_SLOT_POS) | BITFIELD64_BIT(VARYING_SLOT_VAR0);

    /* 2. Build FS: reads interpolated VAR0(color) -> outputs FRAG_RESULT_DATA0. */
    nir_builder fb = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, fs_opts, "mali3d_fs");
    nir_variable *in_col = nir_variable_create(fb.shader, nir_var_shader_in, glsl_vec4_type(), "col");
    in_col->data.location = VARYING_SLOT_VAR0;
    in_col->data.interpolation = INTERP_MODE_SMOOTH;
    nir_variable *out_rt0 = nir_variable_create(fb.shader, nir_var_shader_out, glsl_vec4_type(), "rt0");
    out_rt0->data.location = FRAG_RESULT_DATA0;
    nir_store_var(&fb, out_rt0, nir_load_var(&fb, in_col), 0xF);
    fb.shader->info.inputs_read = BITFIELD64_BIT(VARYING_SLOT_VAR0);
    fb.shader->info.outputs_written = BITFIELD64_BIT(FRAG_RESULT_DATA0);

    /* Lower shader I/O derefs to load_interpolated_input / store_output (matches panvk_lower_nir_io). */
    auto io_type_size = [](const struct glsl_type *t, bool) -> unsigned {
        return (unsigned)glsl_count_attribute_slots(t, false);
    };
    nir_shader *stages[2] = {vb.shader, fb.shader};
    for (nir_shader *s : stages) {
        nir_assign_io_var_locations(s, nir_var_shader_in);
        nir_assign_io_var_locations(s, nir_var_shader_out);
        NIR_PASS(_, s, nir_lower_var_copies);
        NIR_PASS(_, s, nir_lower_io, nir_var_shader_in | nir_var_shader_out, io_type_size,
                 nir_lower_io_use_interpolated_input_intrinsics);
        NIR_PASS(_, s, nir_opt_constant_folding);
    }

    pan_preprocess_nir(vb.shader, kArch);
    pan_preprocess_nir(fb.shader, kArch);

    memset(&vlayout, 0, sizeof(vlayout));
    pan_varying_collect_formats(&vlayout, vb.shader, kArch);
    pan_build_varying_layout_compact(&vlayout, vb.shader, kArch);

    struct pan_compile_inputs vs_in{};
    vs_in.arch = kArch;
    vs_in.model = model;
    vs_in.varying_layout = &vlayout;
    vs_in.fau.reserved = sizeof(VsPush) / 4u;
    struct util_dynarray vs_bin = UTIL_DYNARRAY_INIT;
    pan_postprocess_nir(vb.shader, &vs_in, &vs_out.info);
    NIR_PASS(_, vb.shader, nir_shader_intrinsics_pass, lower_vs_sysvals, nir_metadata_none, nullptr);
    pan_shader_compile(vb.shader, &vs_in, &vs_bin, &vs_out.info);

    struct pan_compile_inputs fs_in{};
    fs_in.arch = kArch;
    fs_in.model = model;
    fs_in.varying_layout = &vlayout;
    fs_in.fau.reserved = sizeof(FsPush) / 4u;
    struct util_dynarray fs_bin = UTIL_DYNARRAY_INIT;
    pan_postprocess_nir(fb.shader, &fs_in, &fs_out.info);
    NIR_PASS(_, fb.shader, nir_shader_intrinsics_pass, lower_fs_sysvals, nir_metadata_none, nullptr);
    pan_shader_compile(fb.shader, &fs_in, &fs_bin, &fs_out.info);

    bool ok = vs_bin.size > 0 && fs_bin.size > 0 && vs_out.info.vs.idvs;
    if (!ok) {
        fprintf(stderr, "compile_test_vs_fs: vs_bin=%u fs_bin=%u idvs=%d sec=%d\n", vs_bin.size, fs_bin.size,
                vs_out.info.vs.idvs, vs_out.info.vs.secondary_enable);
    }
    if (ok) {
        vs_out.code = (uint8_t *)malloc(vs_bin.size);
        vs_out.code_bytes = vs_bin.size;
        memcpy(vs_out.code, vs_bin.data, vs_bin.size);
        fs_out.code = (uint8_t *)malloc(fs_bin.size);
        fs_out.code_bytes = fs_bin.size;
        memcpy(fs_out.code, fs_bin.data, fs_bin.size);
    }
    util_dynarray_fini(&vs_bin);
    util_dynarray_fini(&fs_bin);
    ralloc_free(vb.shader);
    ralloc_free(fb.shader);
    return ok;
}

bool submit_csf(io_connect_t conn, const uint32_t *handles, uint32_t nhandles, uint32_t write_mask,
                const uint64_t *cmds, uint32_t ncmds, uint64_t &seq, uint32_t &us) {
    MalumMaliCsfSubmit req{};
    req.flags = MALUM_MALI_SUBMIT_F_SYNC_MASKS;
    req.timeout_us = 2000000u;
    req.bo_count = nhandles;
    req.cmd_count = ncmds;
    req.bo_write_mask = write_mask;
    for (uint32_t i = 0u; i < nhandles; ++i) req.bo_handles[i] = handles[i];
    for (uint32_t i = 0u; i < ncmds; ++i) req.cmds[i] = cmds[i];

    uint64_t out[2] = {0, 0};
    uint32_t cnt = 2;
    kern_return_t kr = IOConnectCallMethod(conn, MALUM_MALI_SUBMIT_CSF, nullptr, 0, &req, sizeof(req), out, &cnt,
                                           nullptr, nullptr);
    if (kr != KERN_SUCCESS || cnt != 2) {
        fprintf(stderr, "FAIL: MALUM_MALI_SUBMIT_CSF -> kr=0x%x\n", kr);
        return false;
    }
    seq = out[0];
    us = (uint32_t)out[1];
    return true;
}

void emit_draw(uint64_t *cmds, uint32_t &n, uint64_t vs_fau_va, uint32_t vs_fau_slots, uint64_t fs_fau_va,
               uint32_t fs_fau_slots, uint64_t vs_pos_spd, uint64_t vs_vary_spd, uint64_t fs_spd, uint64_t tsd_va,
               uint64_t tiler_ctx_va, uint64_t blend_va, uint64_t zsd_va, uint32_t vary_size, uint32_t vertex_offset,
               uint32_t vertex_count, bool secondary_en, uint32_t dcd0, uint32_t dcd2) {
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SRT_0, 0ULL);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SRT_2, 0ULL);
    const uint64_t vf = vs_fau_va | ((uint64_t)vs_fau_slots << 56);
    const uint64_t ff = fs_fau_va | ((uint64_t)fs_fau_slots << 56);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_0, (uint32_t)vf);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_0 + 1u, (uint32_t)(vf >> 32));
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_2, (uint32_t)ff);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_FAU_2 + 1u, (uint32_t)(ff >> 32));
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SPD_0, vs_pos_spd);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SPD_1, vs_vary_spd);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_SPD_2, fs_spd);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_TSD_0, tsd_va);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_GLOBAL_ATTR_OFF, 0u);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INDEX_COUNT, vertex_count);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INSTANCE_COUNT, 1u);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INDEX_OFFSET, 0u);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_VERTEX_OFFSET, vertex_offset);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INSTANCE_OFFSET, 0u);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_DCD2, dcd2);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_INDEX_BUFFER_SIZE, 0u);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_TILER_CTX, tiler_ctx_va);
    const uint64_t sc = mali_pack_scissor(0u, 0u, (uint16_t)(kFbW - 1u), (uint16_t)(kFbH - 1u));
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_SCISSOR_BOX, (uint32_t)sc);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_SCISSOR_BOX + 1u, (uint32_t)(sc >> 32));
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_LOW_DEPTH_CLAMP, mali_f32_bits(0.0f));
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_HIGH_DEPTH_CLAMP, mali_f32_bits(1.0f));
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_OQ, 0ULL);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_VARY_SIZE, vary_size);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_BLEND_DESC, blend_va | 1ULL);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_ZSD, zsd_va);
    cmds[n++] = mali_cs_move48(MALI_IDVS_SR_INDEX_BUFFER, 0ULL);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_TILER_FLAGS,
                               mali_pack_primitive_flags(MALI_DRAW_TRIANGLES, MALI_INDEX_NONE, secondary_en, true));
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_DCD0, dcd0);
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_DCD1, mali_pack_dcd1(0xFFFFu, 0x01u));
    cmds[n++] = mali_cs_move32(MALI_IDVS_SR_PRIMITIVE_SIZE, mali_f32_bits(1.0f));
    cmds[n++] = mali_cs_run_idvs(0u, true, false);
}

} // namespace

int main() {
    glsl_type_singleton_init_or_ref();
    const struct pan_model *model = pan_get_model(kMaliG610GpuId, 0u, 4u, 0ULL);
    if (!model) {
        fprintf(stderr, "FAIL: pan_get_model\n");
        return 1;
    }

    CompiledProg vs{}, fs{};
    struct pan_varying_layout vlayout{};
    if (!compile_test_vs_fs(model, vs, fs, vlayout)) {
        fprintf(stderr, "FAIL: compile_test_vs_fs\n");
        return 1;
    }
    printf("Compiled Valhall v10 3D shaders: VS=%uB (idvs=%d sec=%d off=%u vary=%uB regs=%u/%u pre=0x%04x/0x%04x) | "
           "FS=%uB (regs=%u pre=0x%04x)\n",
           vs.code_bytes, vs.info.vs.idvs, vs.info.vs.secondary_enable, vs.info.vs.secondary_offset,
           vs.info.varyings.formats.generic_size_B, vs.info.work_reg_count, vs.info.vs.secondary_work_reg_count,
           mali_preload_r48_63(vs.info.preload), mali_preload_r48_63(vs.info.vs.secondary_preload), fs.code_bytes,
           fs.info.work_reg_count, mali_preload_r48_63(fs.info.preload));

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RavynRk3588Accelerator"));
    if (!svc) {
        fprintf(stderr, "FAIL: RavynRk3588Accelerator not found\n");
        return 1;
    }
    io_connect_t conn = 0;
    if (IOServiceOpen(svc, mach_task_self(), 0, &conn) != KERN_SUCCESS) {
        fprintf(stderr, "FAIL: IOServiceOpen\n");
        return 1;
    }
    IOObjectRelease(svc);

    MaliBo shader_bo{}, desc_bo{}, tiler_bo{}, geom_bo{}, color_bo{}, depth_bo{}, vb_bo{};
    if (!bo_alloc(conn, 65536u, MALUM_MALI_BO_EXEC, shader_bo) || !bo_alloc(conn, 65536u, 0u, desc_bo) ||
        !bo_alloc(conn, kTilerChunkBytes, 0u, tiler_bo) || !bo_alloc(conn, kGeomBufBytes, 0u, geom_bo) ||
        !bo_alloc(conn, kFbBytes, 0u, color_bo) || !bo_alloc(conn, kFbBytes, 0u, depth_bo) ||
        !bo_alloc(conn, 16384u, 0u, vb_bo)) {
        fprintf(stderr, "FAIL: BO allocation failed\n");
        return 1;
    }

    /* Upload shaders (64-byte aligned inside shader_bo). */
    const uint32_t vs_off = 0u;
    const uint32_t fs_off = (vs.code_bytes + 63u) & ~63u;
    memcpy(shader_bo.cpu + vs_off, vs.code, vs.code_bytes);
    memcpy(shader_bo.cpu + fs_off, fs.code, fs.code_bytes);

    /* Descriptor layout inside desc_bo (all 64-byte aligned):
     *   0x0000: Sample positions (256 B)
     *   0x0100: Tiler Heap (32 B)
     *   0x0200: Tiler Context (128 B)
     *   0x0300: FBD (128 B) + [optional ZS 64 B] + RT0 (64 B)
     *   0x0500: SPD_0 (VS pos), 0x0540: SPD_1 (VS vary), 0x0580: SPD_2 (FS), 0x05C0: TSD_0
     *   0x0600: ZSD_none, 0x0640: ZSD_less_write
     *   0x0700: Blend_opaque, 0x0740: Blend_sover
     *   0x0800: VS FAU (32 B), 0x0840: FS FAU opaque (8 B), 0x0880: FS FAU sover (8 B) */
    const uint32_t off_samples = 0x0000u;
    const uint32_t off_heap = 0x0100u;
    const uint32_t off_tiler = 0x0200u;
    const uint32_t off_fbd = 0x0300u;
    const uint32_t off_spd0 = 0x0500u, off_spd1 = 0x0540u, off_spd2 = 0x0580u, off_tsd = 0x05C0u;
    const uint32_t off_zsd_none = 0x0600u, off_zsd_less = 0x0640u;
    const uint32_t off_blend_op = 0x0700u, off_blend_sover = 0x0740u;
    const uint32_t off_vs_fau = 0x0800u, off_fs_fau_op = 0x0840u, off_fs_fau_sover = 0x0880u;

    mali_pack_sample_positions_1x((uint32_t *)(desc_bo.cpu + off_samples));
    mali_pack_spd((uint32_t *)(desc_bo.cpu + off_spd0), MALI_STAGE_VERTEX, shader_bo.gpu_va + vs_off,
                  mali_preload_r48_63(vs.info.preload), vs.info.work_reg_count > 32u ? 1u : 0u, false);
    mali_pack_spd((uint32_t *)(desc_bo.cpu + off_spd1), MALI_STAGE_VERTEX,
                  shader_bo.gpu_va + vs_off + vs.info.vs.secondary_offset,
                  mali_preload_r48_63(vs.info.vs.secondary_preload),
                  vs.info.vs.secondary_work_reg_count > 32u ? 1u : 0u, false);
    mali_pack_spd((uint32_t *)(desc_bo.cpu + off_spd2), MALI_STAGE_FRAGMENT, shader_bo.gpu_va + fs_off,
                  mali_preload_r48_63(fs.info.preload), fs.info.work_reg_count > 32u ? 1u : 0u,
                  fs.info.contains_barrier);
    mali_pack_tsd((uint32_t *)(desc_bo.cpu + off_tsd), 0u, 0ULL);

    mali_pack_depth_stencil((uint32_t *)(desc_bo.cpu + off_zsd_none), MALI_FUNC_ALWAYS, false, true);
    mali_pack_depth_stencil((uint32_t *)(desc_bo.cpu + off_zsd_less), MALI_FUNC_LESS, true, true);

    const uint32_t bgra_conv = (MALI_PIXFMT_RGBA8_TB << 12) | 0u;
    const uint64_t blend_op_word =
        mali_pack_blend_opaque((uint32_t *)(desc_bo.cpu + off_blend_op), 0u, bgra_conv, false);
    /* SOVER: src * src_a + dst * (1 - src_a) = dst + (src - dst) * src_a
     *   RGB:   A=DEST, B=SRC_MINUS_DEST, C=SRC_ALPHA
     *   Alpha: A=SRC,  B=DEST,           C=SRC_ALPHA(inv=1) -> src_a + dst_a*(1-src_a) */
    const uint32_t sover_rgb =
        mali_pack_blend_fn(MALI_BLEND_A_DEST, false, MALI_BLEND_B_SRC_MINUS_DEST, false, MALI_BLEND_C_SRC_ALPHA, false);
    const uint32_t sover_a =
        mali_pack_blend_fn(MALI_BLEND_A_SRC, false, MALI_BLEND_B_DEST, false, MALI_BLEND_C_SRC_ALPHA, true);
    const uint64_t blend_sover_word = mali_pack_blend_ff((uint32_t *)(desc_bo.cpu + off_blend_sover), 0u, bgra_conv,
                                                         false, sover_rgb, sover_a, 0xFu, 0u, true);

    VsPush vs_push{};
    vs_push.vb_va = vb_bo.gpu_va;
    vs_push.vp_scale[0] = (float)kFbW * 0.5f;
    vs_push.vp_scale[1] = (float)kFbH * 0.5f;
    vs_push.vp_scale[2] = 1.0f;
    vs_push.vp_offset[0] = (float)kFbW * 0.5f;
    vs_push.vp_offset[1] = (float)kFbH * 0.5f;
    vs_push.vp_offset[2] = 0.0f;
    memcpy(desc_bo.cpu + off_vs_fau, &vs_push, sizeof(vs_push));

    FsPush fs_push_op{blend_op_word};
    FsPush fs_push_sover{blend_sover_word};
    memcpy(desc_bo.cpu + off_fs_fau_op, &fs_push_op, sizeof(fs_push_op));
    memcpy(desc_bo.cpu + off_fs_fau_sover, &fs_push_sover, sizeof(fs_push_sover));

    /* Vertices in vb_bo:
     *   [0..2]: Test 2 big RGB triangle (R at top-left, G at top-right, B at bottom-center), z=0.5
     *   [3..5]: Test 3 opaque red base quad/tri at z=0.5
     *   [6..8]: Test 3 green tri at z=0.8 (BEHIND -> must be rejected by LESS depth test!)
     *   [9..11]: Test 3 semi-transparent blue (a=0.5) tri at z=0.2 (IN FRONT -> must SOVER blend!) */
    Vertex *verts = (Vertex *)vb_bo.cpu;
    verts[0] = {{-0.8f, -0.8f, 0.5f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}};
    verts[1] = {{0.8f, -0.8f, 0.5f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}};
    verts[2] = {{0.0f, 0.8f, 0.5f, 1.0f}, {0.0f, 0.0f, 1.0f, 1.0f}};

    /* Test 3 vertices: all cover center (64,64) */
    verts[3] = {{-0.9f, -0.9f, 0.5f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}};
    verts[4] = {{0.9f, -0.9f, 0.5f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}};
    verts[5] = {{0.0f, 0.9f, 0.5f, 1.0f}, {1.0f, 0.0f, 0.0f, 1.0f}};

    verts[6] = {{-0.9f, -0.9f, 0.8f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}};
    verts[7] = {{0.9f, -0.9f, 0.8f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}};
    verts[8] = {{0.0f, 0.9f, 0.8f, 1.0f}, {0.0f, 1.0f, 0.0f, 1.0f}};

    verts[9] = {{-0.5f, -0.5f, 0.2f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.5f}};
    verts[10] = {{0.5f, -0.5f, 0.2f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.5f}};
    verts[11] = {{0.0f, 0.5f, 0.2f, 1.0f}, {0.0f, 0.0f, 1.0f, 0.5f}};

    const uint32_t handles[7] = {shader_bo.handle, desc_bo.handle, tiler_bo.handle, geom_bo.handle,
                                 color_bo.handle,  depth_bo.handle, vb_bo.handle};
    const uint32_t write_mask = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5);
    const uint32_t hier = mali_tiler_hierarchy_mask(kFbW, kFbH);

    /* ---- TEST 1: Hardware clear-only render pass (BGRA8: R=0x33, G=0x22, B=0x11, A=0xFF) ---- */
    {
        memset(tiler_bo.cpu, 0, 64u);
        memset(color_bo.cpu, 0xAA, kFbBytes);
        mali_pack_tiler_heap((uint32_t *)(desc_bo.cpu + off_heap), tiler_bo.gpu_va, kTilerChunkBytes);
        mali_pack_tiler_ctx((uint32_t *)(desc_bo.cpu + off_tiler), kFbW, kFbH, hier, desc_bo.gpu_va + off_heap,
                            geom_bo.gpu_va, kGeomBufBytes, true);
        MaliFbdParams fp{};
        fp.width = kFbW;
        fp.height = kFbH;
        fp.bound_max_x = kFbW - 1u;
        fp.bound_max_y = kFbH - 1u;
        fp.effective_tile_px = 256u;
        fp.rt_count = 1u;
        fp.color_buf_alloc_B = 1024u;
        fp.sample_pos_va = desc_bo.gpu_va + off_samples;
        fp.tiler_ctx_va = desc_bo.gpu_va + off_tiler;
        fp.z_internal_fmt = MALI_Z_INT_D24;
        fp.z_clear = 1.0f;
        mali_pack_fbd((uint32_t *)(desc_bo.cpu + off_fbd), &fp);

        MaliRgbRtParams rt{};
        rt.internal_fmt = MALI_CB_INT_R8G8B8A8;
        rt.writeback_fmt = MALI_WB_R8G8B8A8;
        rt.swizzle = MALI_SWIZZLE_BGRA;
        rt.write_enable = true;
        rt.clean_tile_write = true;
        rt.base_va = color_bo.gpu_va;
        rt.row_stride = kFbStride;
        rt.surface_stride = kFbBytes;
        rt.clear[0] = 0xFF112233u; /* RGBA: R=0x33, G=0x22, B=0x11, A=0xFF -> BGRA bytes: 11 22 33 FF */
        mali_pack_rgb_rt((uint32_t *)(desc_bo.cpu + off_fbd + 128u), &rt);

        uint64_t cmds[32]{};
        uint32_t n = 0u;
        cmds[n++] = mali_cs_req_resource(0xFu);
        cmds[n++] = mali_cs_set_sb_entry(0u, 0u);
        cmds[n++] = mali_cs_move48(MALI_IDVS_SR_TILER_CTX, desc_bo.gpu_va + off_tiler);
        cmds[n++] = mali_cs_finish_tiling();
        cmds[n++] = mali_cs_wait(1u << 0);
        cmds[n++] = mali_cs_set_sb_entry(1u, 0u);
        cmds[n++] = mali_cs_move48(MALI_FRAG_SR_FBD_POINTER, mali_make_fbd_pointer(desc_bo.gpu_va + off_fbd, 1u, false));
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MIN, 0u);
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MAX, (kFbW - 1u) | ((kFbH - 1u) << 16));
        cmds[n++] = mali_cs_move48(MALI_FRAG_SR_TEM_POINTER, 0ULL);
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_TEM_ROW_STRIDE, 0u);
        cmds[n++] = mali_cs_run_fragment(false, MALI_TILE_ORDER_Z);

        uint64_t seq = 0ULL;
        uint32_t us = 0u;
        if (!submit_csf(conn, handles, 7u, write_mask, cmds, n, seq, us)) return 1;
        const uint32_t want = 0xFF332211u; /* BGRA in memory: B=0x11 G=0x22 R=0x33 A=0xFF */
        const uint32_t *px = (const uint32_t *)color_bo.cpu;
        for (uint32_t i = 0u; i < kFbW * kFbH; ++i) {
            if (px[i] != want) {
                fprintf(stderr, "FAIL Test 1: px[%u]=0x%08x expected 0x%08x\n", i, px[i], want);
                return 1;
            }
        }
        printf("PASS Test 1: Hardware 3D clear-only pass (128x128 BGRA8 exact=0x%08x, %u us)\n", want, us);
    }

    /* ---- TEST 2: Interpolated RGB 3D triangle (RUN_IDVS + FINISH_TILING + RUN_FRAGMENT) ---- */
    {
        memset(tiler_bo.cpu, 0, 64u);
        memset(color_bo.cpu, 0, kFbBytes);
        mali_pack_tiler_heap((uint32_t *)(desc_bo.cpu + off_heap), tiler_bo.gpu_va, kTilerChunkBytes);
        mali_pack_tiler_ctx((uint32_t *)(desc_bo.cpu + off_tiler), kFbW, kFbH, hier, desc_bo.gpu_va + off_heap,
                            geom_bo.gpu_va, kGeomBufBytes, true);
        MaliFbdParams fp{};
        fp.width = kFbW;
        fp.height = kFbH;
        fp.bound_max_x = kFbW - 1u;
        fp.bound_max_y = kFbH - 1u;
        fp.effective_tile_px = 256u;
        fp.rt_count = 1u;
        fp.color_buf_alloc_B = 1024u;
        fp.sample_pos_va = desc_bo.gpu_va + off_samples;
        fp.tiler_ctx_va = desc_bo.gpu_va + off_tiler;
        fp.z_internal_fmt = MALI_Z_INT_D24;
        fp.z_clear = 1.0f;
        mali_pack_fbd((uint32_t *)(desc_bo.cpu + off_fbd), &fp);

        MaliRgbRtParams rt{};
        rt.internal_fmt = MALI_CB_INT_R8G8B8A8;
        rt.writeback_fmt = MALI_WB_R8G8B8A8;
        rt.swizzle = MALI_SWIZZLE_BGRA;
        rt.write_enable = true;
        rt.clean_tile_write = true;
        rt.base_va = color_bo.gpu_va;
        rt.row_stride = kFbStride;
        rt.surface_stride = kFbBytes;
        rt.clear[0] = 0xFF101010u; /* dark gray background */
        mali_pack_rgb_rt((uint32_t *)(desc_bo.cpu + off_fbd + 128u), &rt);

        uint64_t cmds[128]{};
        uint32_t n = 0u;
        cmds[n++] = mali_cs_req_resource(0xFu);
        cmds[n++] = mali_cs_set_sb_entry(0u, 0u);
        const uint32_t dcd0 = mali_pack_dcd0(MALI_PIXEL_KILL_FORCE_EARLY, MALI_PIXEL_KILL_FORCE_EARLY, true, false,
                                             false, false);
        emit_draw(cmds, n, desc_bo.gpu_va + off_vs_fau, 4u, desc_bo.gpu_va + off_fs_fau_op, 1u,
                  desc_bo.gpu_va + off_spd0, desc_bo.gpu_va + off_spd1, desc_bo.gpu_va + off_spd2,
                  desc_bo.gpu_va + off_tsd, desc_bo.gpu_va + off_tiler, desc_bo.gpu_va + off_blend_op,
                  desc_bo.gpu_va + off_zsd_none, vs.info.varyings.formats.generic_size_B, 0u, 3u,
                  vs.info.vs.secondary_enable, dcd0, mali_pack_dcd2(0u, 1u));
        cmds[n++] = mali_cs_finish_tiling();
        cmds[n++] = mali_cs_wait(1u << 0);
        cmds[n++] = mali_cs_set_sb_entry(1u, 0u);
        cmds[n++] = mali_cs_move48(MALI_FRAG_SR_FBD_POINTER, mali_make_fbd_pointer(desc_bo.gpu_va + off_fbd, 1u, false));
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MIN, 0u);
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MAX, (kFbW - 1u) | ((kFbH - 1u) << 16));
        cmds[n++] = mali_cs_move48(MALI_FRAG_SR_TEM_POINTER, 0ULL);
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_TEM_ROW_STRIDE, 0u);
        cmds[n++] = mali_cs_run_fragment(false, MALI_TILE_ORDER_Z);

        uint64_t seq = 0ULL;
        uint32_t us = 0u;
        if (!submit_csf(conn, handles, 7u, write_mask, cmds, n, seq, us)) return 1;

        auto px_at = [&](uint32_t x, uint32_t y) -> uint32_t {
            return ((const uint32_t *)color_bo.cpu)[y * kFbW + x];
        };
        const uint32_t bg = px_at(4, 4);         /* outside triangle */
        const uint32_t near_r = px_at(24, 18);   /* near red corner (-0.8,-0.8)->(12.8,12.8) */
        const uint32_t near_g = px_at(104, 18);  /* near green corner (0.8,-0.8)->(115.2,12.8) */
        const uint32_t near_b = px_at(64, 100);  /* near blue corner (0,0.8)->(64,115.2) */
        const uint32_t center = px_at(64, 48);   /* interior blend of R+G+B */
        auto R = [](uint32_t c) { return (c >> 16) & 0xFFu; };
        auto G = [](uint32_t c) { return (c >> 8) & 0xFFu; };
        auto B = [](uint32_t c) { return c & 0xFFu; };
        if (bg != 0xFF101010u || R(near_r) < 180u || G(near_g) < 180u || B(near_b) < 180u ||
            R(center) < 60u || G(center) < 60u || B(center) < 60u) {
            fprintf(stderr, "FAIL Test 2: bg=0x%08x near_r=0x%08x near_g=0x%08x near_b=0x%08x center=0x%08x\n", bg,
                    near_r, near_g, near_b, center);
            return 1;
        }
        printf("PASS Test 2: Hardware 3D RGB triangle (bg=0x%08x R=0x%08x G=0x%08x B=0x%08x mid=0x%08x, %u us)\n", bg,
               near_r, near_g, near_b, center, us);
    }

    /* ---- TEST 3: Hardware Depth Test (LESS, D32F) + SOVER Alpha Blending ---- */
    {
        memset(tiler_bo.cpu, 0, 64u);
        memset(color_bo.cpu, 0, kFbBytes);
        memset(depth_bo.cpu, 0, kFbBytes);
        mali_pack_tiler_heap((uint32_t *)(desc_bo.cpu + off_heap), tiler_bo.gpu_va, kTilerChunkBytes);
        mali_pack_tiler_ctx((uint32_t *)(desc_bo.cpu + off_tiler), kFbW, kFbH, hier, desc_bo.gpu_va + off_heap,
                            geom_bo.gpu_va, kGeomBufBytes, true);
        MaliFbdParams fp{};
        fp.width = kFbW;
        fp.height = kFbH;
        fp.bound_max_x = kFbW - 1u;
        fp.bound_max_y = kFbH - 1u;
        fp.effective_tile_px = 256u;
        fp.rt_count = 1u;
        fp.color_buf_alloc_B = 1024u;
        fp.sample_pos_va = desc_bo.gpu_va + off_samples;
        fp.tiler_ctx_va = desc_bo.gpu_va + off_tiler;
        fp.has_zs_crc_ext = true;
        fp.z_write_enable = true;
        fp.z_internal_fmt = MALI_Z_INT_D32;
        fp.z_clear = 1.0f;
        mali_pack_fbd((uint32_t *)(desc_bo.cpu + off_fbd), &fp);
        mali_pack_zs_linear((uint32_t *)(desc_bo.cpu + off_fbd + 128u), MALI_ZS_D32, depth_bo.gpu_va, kFbStride,
                            kFbBytes, true, 0u, 0ULL, 0u, 0u);

        MaliRgbRtParams rt{};
        rt.internal_fmt = MALI_CB_INT_R8G8B8A8;
        rt.writeback_fmt = MALI_WB_R8G8B8A8;
        rt.swizzle = MALI_SWIZZLE_BGRA;
        rt.write_enable = true;
        rt.clean_tile_write = true;
        rt.base_va = color_bo.gpu_va;
        rt.row_stride = kFbStride;
        rt.surface_stride = kFbBytes;
        rt.clear[0] = 0xFF000000u;
        mali_pack_rgb_rt((uint32_t *)(desc_bo.cpu + off_fbd + 192u), &rt);

        uint64_t cmds[200]{};
        uint32_t n = 0u;
        cmds[n++] = mali_cs_req_resource(0xFu);
        cmds[n++] = mali_cs_set_sb_entry(0u, 0u);
        const uint32_t dcd0_op = mali_pack_dcd0(MALI_PIXEL_KILL_FORCE_EARLY, MALI_PIXEL_KILL_FORCE_EARLY, true, false,
                                                false, false);
        const uint32_t dcd0_bl = mali_pack_dcd0(MALI_PIXEL_KILL_FORCE_EARLY, MALI_PIXEL_KILL_FORCE_EARLY, false, false,
                                                false, false);
        /* Draw 1: Opaque red at z=0.5 */
        emit_draw(cmds, n, desc_bo.gpu_va + off_vs_fau, 4u, desc_bo.gpu_va + off_fs_fau_op, 1u,
                  desc_bo.gpu_va + off_spd0, desc_bo.gpu_va + off_spd1, desc_bo.gpu_va + off_spd2,
                  desc_bo.gpu_va + off_tsd, desc_bo.gpu_va + off_tiler, desc_bo.gpu_va + off_blend_op,
                  desc_bo.gpu_va + off_zsd_less, vs.info.varyings.formats.generic_size_B, 3u, 3u,
                  vs.info.vs.secondary_enable, dcd0_op, mali_pack_dcd2(0u, 1u));
        /* Draw 2: Opaque green at z=0.8 (must FAIL depth test!) */
        emit_draw(cmds, n, desc_bo.gpu_va + off_vs_fau, 4u, desc_bo.gpu_va + off_fs_fau_op, 1u,
                  desc_bo.gpu_va + off_spd0, desc_bo.gpu_va + off_spd1, desc_bo.gpu_va + off_spd2,
                  desc_bo.gpu_va + off_tsd, desc_bo.gpu_va + off_tiler, desc_bo.gpu_va + off_blend_op,
                  desc_bo.gpu_va + off_zsd_less, vs.info.varyings.formats.generic_size_B, 6u, 3u,
                  vs.info.vs.secondary_enable, dcd0_op, mali_pack_dcd2(0u, 1u));
        /* Draw 3: SOVER blue (a=0.5) at z=0.2 (must PASS depth test & blend over red -> ~128R, 0G, 128B!) */
        emit_draw(cmds, n, desc_bo.gpu_va + off_vs_fau, 4u, desc_bo.gpu_va + off_fs_fau_sover, 1u,
                  desc_bo.gpu_va + off_spd0, desc_bo.gpu_va + off_spd1, desc_bo.gpu_va + off_spd2,
                  desc_bo.gpu_va + off_tsd, desc_bo.gpu_va + off_tiler, desc_bo.gpu_va + off_blend_sover,
                  desc_bo.gpu_va + off_zsd_less, vs.info.varyings.formats.generic_size_B, 9u, 3u,
                  vs.info.vs.secondary_enable, dcd0_bl, mali_pack_dcd2(1u, 1u));
        cmds[n++] = mali_cs_finish_tiling();
        cmds[n++] = mali_cs_wait(1u << 0);
        cmds[n++] = mali_cs_set_sb_entry(1u, 0u);
        cmds[n++] = mali_cs_move48(MALI_FRAG_SR_FBD_POINTER, mali_make_fbd_pointer(desc_bo.gpu_va + off_fbd, 1u, true));
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MIN, 0u);
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_BBOX_MAX, (kFbW - 1u) | ((kFbH - 1u) << 16));
        cmds[n++] = mali_cs_move48(MALI_FRAG_SR_TEM_POINTER, 0ULL);
        cmds[n++] = mali_cs_move32(MALI_FRAG_SR_TEM_ROW_STRIDE, 0u);
        cmds[n++] = mali_cs_run_fragment(false, MALI_TILE_ORDER_Z);

        uint64_t seq = 0ULL;
        uint32_t us = 0u;
        if (!submit_csf(conn, handles, 7u, write_mask, cmds, n, seq, us)) return 1;

        const uint32_t outer_px = ((const uint32_t *)color_bo.cpu)[20u * kFbW + 64u]; /* red only (green occluded) */
        const uint32_t inner_px = ((const uint32_t *)color_bo.cpu)[56u * kFbW + 64u]; /* 50% blue over red */
        const float outer_z = ((const float *)depth_bo.cpu)[20u * kFbW + 64u];
        const float inner_z = ((const float *)depth_bo.cpu)[56u * kFbW + 64u];
        const uint32_t ir = (inner_px >> 16) & 0xFFu, ig = (inner_px >> 8) & 0xFFu, ib = inner_px & 0xFFu;
        if (outer_px != 0xFFFF0000u || fabsf(outer_z - 0.5f) > 0.01f || fabsf(inner_z - 0.2f) > 0.01f ||
            ig > 2u || ir < 120u || ir > 136u || ib < 120u || ib > 136u) {
            fprintf(stderr, "FAIL Test 3: outer=0x%08x(z=%.3f) inner=0x%08x(z=%.3f)\n", outer_px, outer_z, inner_px,
                    inner_z);
            return 1;
        }
        printf("PASS Test 3: Depth(LESS,D32F) + SOVER Blend (outer=0x%08x z=%.2f, inner=0x%08x z=%.2f, %u us)\n",
               outer_px, outer_z, inner_px, inner_z, us);
    }

    printf("ALL 3 VALHALL GEN 10 3D HARDWARE RENDERING TESTS PASSED ON MALI-G610 SILICON!\n");
    bo_free(conn, vb_bo);
    bo_free(conn, depth_bo);
    bo_free(conn, color_bo);
    bo_free(conn, geom_bo);
    bo_free(conn, tiler_bo);
    bo_free(conn, desc_bo);
    bo_free(conn, shader_bo);
    free(vs.code);
    free(fs.code);
    IOServiceClose(conn);
    glsl_type_singleton_decref();
    return 0;
}
