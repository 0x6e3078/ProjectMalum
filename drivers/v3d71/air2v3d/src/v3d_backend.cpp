#include "v3d_backend.hpp"

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "util/ralloc.h"
#include "broadcom/common/v3d_device_info.h"
#include "broadcom/common/v3d_debug.h"
#include "broadcom/qpu/qpu_instr.h"
extern "C" {
#include "broadcom/compiler/v3d_compiler.h"
#include "broadcom/qpu/qpu_disasm.h"
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

namespace air2v3d {

namespace {

unsigned type_size_vec4(const struct glsl_type *type, bool /*bindless*/) {
    return glsl_count_attribute_slots(type, false);
}

void v3d_debug_sink(const char *msg, void *userdata) {
    if (msg && userdata) {
        auto *log = static_cast<std::string *>(userdata);
        log->append(msg);
        log->push_back('\n');
    }
}

char *dup_cstr(const std::string &s) {
    auto *p = static_cast<char *>(std::malloc(s.size() + 1));
    if (p) {
        std::memcpy(p, s.data(), s.size() + 1);
    }
    return p;
}

} // namespace

V3DBackend::V3DBackend(const Air2V3DDeviceTarget &target) {
    glsl_type_singleton_init_or_ref();

    devinfo_ = new v3d_device_info{};
    devinfo_->ver = target.ver ? target.ver : 71;
    devinfo_->rev = target.rev ? target.rev : 7;
    devinfo_->compat_rev = target.compat_rev ? target.compat_rev : 7;
    devinfo_->qpu_count = target.qpu_count ? target.qpu_count : 12;
    devinfo_->vpm_size = 16384;
    devinfo_->has_accumulators = (devinfo_->ver < 71);
    devinfo_->has_reset_counter = true;
    devinfo_->clipper_xy_granularity = 256.0f;
    devinfo_->cle_readahead = 256;
    devinfo_->page_size = target.page_size ? target.page_size : 16384;
    devinfo_->max_framebuffer_size = 4096;
    devinfo_->max_render_targets = 4;

    compiler_ = v3d_compiler_init(devinfo_, /*max_inline_uniform_buffers=*/4);
}

V3DBackend::~V3DBackend() {
    if (compiler_) {
        v3d_compiler_free(compiler_);
        compiler_ = nullptr;
    }
    delete devinfo_;
    devinfo_ = nullptr;
    glsl_type_singleton_decref();
}

const nir_shader_compiler_options *V3DBackend::nir_options() const {
    static const nir_shader_compiler_options kV3D71Options = {
        .lower_fdiv = true,
        .lower_ffract = true,
        .lower_fmod = true,
        .lower_fpow = true,
        .lower_fsqrt = true,
        .lower_flrp16 = true,
        .lower_flrp32 = true,
        .lower_bitfield_extract = true,
        .lower_bitfield_insert = true,
        .lower_bitfield_reverse = true,
        .lower_bit_count = true,
        .lower_ifind_msb = true,
        .lower_ufind_msb = true,
        .lower_find_lsb = true,
        .lower_uadd_sat = true,
        .lower_usub_sat = true,
        .lower_iadd_sat = true,
        .lower_isign = true,
        .lower_mul_high = true,
        .lower_mul_2x32_64 = true,
        .lower_extract_byte = true,
        .lower_extract_word = true,
        .lower_insert_byte = true,
        .lower_insert_word = true,
        .lower_pack_half_2x16 = true,
        .lower_unpack_half_2x16 = true,
        .lower_pack_unorm_2x16 = true,
        .lower_pack_snorm_2x16 = true,
        .lower_unpack_unorm_2x16 = true,
        .lower_unpack_snorm_2x16 = true,
        .lower_pack_unorm_4x8 = true,
        .lower_pack_snorm_4x8 = true,
        .lower_unpack_unorm_4x8 = true,
        .lower_unpack_snorm_4x8 = true,
        .lower_pack_32_2x16 = true,
        .lower_pack_32_2x16_split = true,
        .lower_unpack_32_2x16_split = true,
        .lower_cs_local_id_to_index = true,
        .lower_device_index_to_zero = true,
        .lower_fquantize2f16 = true,
        .lower_to_scalar = true,
        .lower_interpolate_at = true,
        .has_fsub = true,
        .has_isub = true,
        .has_imul24 = true,
        .has_umul24 = true,
        .has_uclz = true,
        .max_unroll_iterations = 16,
    };
    return &kV3D71Options;
}

Air2V3DStatus V3DBackend::compile(const AirEntryPoint &entry, TranslatedNir &translated,
                                  const Air2V3DCompileOptions &opts, Air2V3DProgram **out_program,
                                  std::string &error_out) {
    if (!compiler_ || !translated.shader) {
        error_out = "V3D backend or translated NIR shader is null";
        return AIR2V3D_ERR_INVALID_ARG;
    }

    nir_shader *nir = translated.shader;

    /* Run canonical NIR cleanup & lowering passes before V3D backend */
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_lower_system_values);
    nir_assign_io_var_locations(nir, nir_var_shader_in);
    nir_assign_io_var_locations(nir, nir_var_shader_out);
    NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, type_size_vec4,
             static_cast<nir_lower_io_options>(0));
    NIR_PASS(_, nir, nir_opt_algebraic);
    NIR_PASS(_, nir, nir_opt_copy_prop);
    NIR_PASS(_, nir, nir_opt_dce);
    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

    std::string nir_dump;
    if (opts.emit_nir_text) {
        char *txt = nir_shader_as_str(nir, nullptr);
        if (txt) {
            nir_dump = txt;
            ralloc_free(txt);
        }
    }

    /* Prepare stage-specific V3D compilation key */
    v3d_vs_key vs_key{};
    v3d_fs_key fs_key{};
    v3d_key cs_key{};
    v3d_key *key_ptr = nullptr;

    if (entry.stage == AIR2V3D_STAGE_VERTEX) {
        vs_key.base.is_last_geometry_stage = true;
        vs_key.base.sampler_is_32b = translated.sampler_32b_mask;
        vs_key.is_coord = false;
        uint8_t n_used = 0;
        for (uint32_t loc : translated.vs_output_locations) {
            for (uint8_t c = 0; c < 4 && n_used < V3D_MAX_ANY_STAGE_INPUTS; ++c) {
                vs_key.used_outputs[n_used++] = v3d_slot_from_slot_and_component(VARYING_SLOT_VAR0 + loc, c);
            }
        }
        vs_key.num_used_outputs = n_used;
        key_ptr = &vs_key.base;
    } else if (entry.stage == AIR2V3D_STAGE_FRAGMENT) {
        fs_key.base.sampler_is_32b = translated.sampler_32b_mask;
        fs_key.cbufs = opts.color_rt_mask ? opts.color_rt_mask : 0x1u;
        fs_key.swap_color_rb = opts.swap_color_rb ? fs_key.cbufs : 0u;
        fs_key.f32_color_rb = opts.f32_color_rt ? fs_key.cbufs : 0u;
        fs_key.logicop_func = PIPE_LOGICOP_COPY;
        key_ptr = &fs_key.base;
    } else {
        cs_key.sampler_is_32b = translated.sampler_32b_mask;
        key_ptr = &cs_key;
    }

    v3d_prog_data *prog_data = nullptr;
    uint32_t final_asm_bytes = 0;
    std::string debug_log;

    uint64_t *qpu_code = v3d_compile(compiler_, key_ptr, &prog_data, nir, v3d_debug_sink, &debug_log,
                                     /*program_id=*/1,
                                     /*variant_id=*/0, &final_asm_bytes);

    /* v3d_compile takes ownership of or frees NIR? No, caller frees nir after v3d_compile. */
    ralloc_free(nir);
    translated.shader = nullptr;

    if (!qpu_code || !prog_data || final_asm_bytes == 0) {
        if (qpu_code) std::free(qpu_code);
        if (prog_data) ralloc_free(prog_data);
        error_out = "Mesa v3d_compile() failed for entry '" + entry.name + "'";
        if (!debug_log.empty()) error_out += ": " + debug_log;
        return AIR2V3D_ERR_V3D_COMPILE;
    }

    const uint32_t inst_count = final_asm_bytes / sizeof(uint64_t);

    auto *out = static_cast<Air2V3DProgram *>(std::calloc(1, sizeof(Air2V3DProgram)));
    if (!out) {
        std::free(qpu_code);
        ralloc_free(prog_data);
        return AIR2V3D_ERR_OUT_OF_MEMORY;
    }

    out->stage = entry.stage;
    std::strncpy(out->entry_name, entry.name.c_str(), sizeof(out->entry_name) - 1);

    /* Copy QPU instructions plus mandatory V3D_QPU_PREFETCH_PAD trailing guard word */
    const size_t alloc_bytes = final_asm_bytes + V3D_QPU_PREFETCH_PAD;
    out->qpu_code = static_cast<uint64_t *>(std::calloc(1, alloc_bytes));
    if (!out->qpu_code) {
        air2v3d_program_destroy(out);
        std::free(qpu_code);
        ralloc_free(prog_data);
        return AIR2V3D_ERR_OUT_OF_MEMORY;
    }
    std::memcpy(out->qpu_code, qpu_code, final_asm_bytes);
    out->qpu_inst_count = inst_count;
    out->qpu_code_bytes = final_asm_bytes;

    out->threads = prog_data->threads;
    out->single_seg = prog_data->single_seg;
    out->tmu_dirty_rcl = prog_data->tmu_dirty_rcl;
    out->spill_size = prog_data->spill_size;
    out->tmu_count = prog_data->tmu_count;
    out->num_inputs = translated.num_inputs;

    /* Copy uniform stream table */
    out->uniform_count = prog_data->uniforms.count;
    if (out->uniform_count > 0) {
        out->uniforms =
            static_cast<Air2V3DUniformEntry *>(std::calloc(out->uniform_count, sizeof(Air2V3DUniformEntry)));
        if (!out->uniforms) {
            air2v3d_program_destroy(out);
            std::free(qpu_code);
            ralloc_free(prog_data);
            return AIR2V3D_ERR_OUT_OF_MEMORY;
        }
        for (uint32_t i = 0; i < out->uniform_count; ++i) {
            out->uniforms[i].contents = static_cast<uint32_t>(prog_data->uniforms.contents[i]);
            out->uniforms[i].data = prog_data->uniforms.data[i];
        }
    }

    /* Copy Metal <-> V3D binding reflection table */
    out->binding_count = static_cast<uint32_t>(translated.bindings.size());
    if (out->binding_count > 0) {
        out->bindings =
            static_cast<Air2V3DBinding *>(std::calloc(out->binding_count, sizeof(Air2V3DBinding)));
        if (!out->bindings) {
            air2v3d_program_destroy(out);
            std::free(qpu_code);
            ralloc_free(prog_data);
            return AIR2V3D_ERR_OUT_OF_MEMORY;
        }
        std::memcpy(out->bindings, translated.bindings.data(), out->binding_count * sizeof(Air2V3DBinding));
    }

    /* Optional V3D 7.1.7 QPU disassembly */
    if (opts.emit_disassembly) {
        std::ostringstream oss;
        char hdr[128];
        std::snprintf(
            hdr, sizeof(hdr),
            "; Broadcom V3D %u.%u.%u QPU Disassembly — %s (%u insns, %u bytes, %ux threads, %u uniforms)\n",
            devinfo_->ver / 10, devinfo_->ver % 10, devinfo_->rev, entry.name.c_str(), inst_count,
            final_asm_bytes, out->threads, out->uniform_count);
        oss << hdr;
        for (uint32_t i = 0; i < inst_count; ++i) {
            const char *line = v3d_qpu_disasm(devinfo_, out->qpu_code[i]);
            char prefix[40];
            std::snprintf(prefix, sizeof(prefix), "  %04u: %016llx  ", i,
                          static_cast<unsigned long long>(out->qpu_code[i]));
            oss << prefix << (line ? line : "<invalid>") << '\n';
            if (line) ralloc_free(const_cast<char *>(line));
        }
        out->disassembly = dup_cstr(oss.str());
    }

    if (opts.emit_nir_text && !nir_dump.empty()) {
        out->nir_text = dup_cstr(nir_dump);
    }

    std::free(qpu_code);
    ralloc_free(prog_data);

    *out_program = out;
    return AIR2V3D_OK;
}

} // namespace air2v3d
