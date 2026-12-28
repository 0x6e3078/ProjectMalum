#include "air2v3d/air2v3d.h"

#include "air_module.hpp"
#include "air_to_nir.hpp"
#include "v3d_backend.hpp"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

struct Air2V3DContext {
    std::mutex mutex;
    std::unique_ptr<air2v3d::V3DBackend> backend;
};

namespace {

void write_error(char *buf, size_t buf_size, const std::string &msg) {
    if (!buf || buf_size == 0) return;
    size_t n = msg.size();
    if (n >= buf_size) n = buf_size - 1;
    std::memcpy(buf, msg.data(), n);
    buf[n] = '\0';
}

} // namespace

extern "C" {

Air2V3DDeviceTarget air2v3d_default_pi5_target(void) {
    Air2V3DDeviceTarget t{};
    t.ver = 71; /* Broadcom VideoCore VII V3D 7.1 */
    t.rev = 7;  /* BCM2712 C1/D0 stepping (V3D 7.1.7) */
    t.compat_rev = 7;
    t.qpu_count = 12;    /* 3 slices x 4 QPUs */
    t.page_size = 16384; /* macOS ARM64 16 KiB pages */
    return t;
}

Air2V3DCompileOptions air2v3d_default_options(void) {
    Air2V3DCompileOptions opts{};
    opts.stage = AIR2V3D_STAGE_AUTO;
    opts.entry_name = nullptr;
    opts.workgroup_size[0] = 16;
    opts.workgroup_size[1] = 1;
    opts.workgroup_size[2] = 1;
    opts.color_rt_mask = 0x1u;
    opts.swap_color_rb = false;
    opts.f32_color_rt = false;
    opts.emit_disassembly = false;
    opts.emit_nir_text = false;
    return opts;
}

Air2V3DContext *air2v3d_context_create(const Air2V3DDeviceTarget *target) {
    Air2V3DDeviceTarget resolved = target ? *target : air2v3d_default_pi5_target();
    auto *ctx = new Air2V3DContext();
    ctx->backend = std::make_unique<air2v3d::V3DBackend>(resolved);
    if (!ctx->backend->valid()) {
        delete ctx;
        return nullptr;
    }
    return ctx;
}

void air2v3d_context_destroy(Air2V3DContext *ctx) {
    delete ctx;
}

Air2V3DStatus air2v3d_compile(Air2V3DContext *ctx, const void *air_bytes, size_t air_size,
                              const Air2V3DCompileOptions *opts, Air2V3DProgram **out_program, char *err_buf,
                              size_t err_buf_size) {
    if (!ctx || !air_bytes || air_size == 0 || !out_program) {
        write_error(err_buf, err_buf_size, "Invalid null argument passed to air2v3d_compile");
        return AIR2V3D_ERR_INVALID_ARG;
    }
    *out_program = nullptr;
    Air2V3DCompileOptions resolved_opts = opts ? *opts : air2v3d_default_options();

    std::lock_guard<std::mutex> lock(ctx->mutex);
    std::string err;

    air2v3d::ParsedAirModule parsed;
    Air2V3DStatus st = air2v3d::parse_air_module(air_bytes, air_size, resolved_opts.entry_name, parsed, err);
    if (st != AIR2V3D_OK) {
        write_error(err_buf, err_buf_size, err);
        return st;
    }

    const air2v3d::AirEntryPoint *entry =
        air2v3d::select_entry_point(parsed, resolved_opts.stage, resolved_opts.entry_name);
    if (!entry) {
        write_error(err_buf, err_buf_size, "No matching Metal AIR entry point found in module");
        return AIR2V3D_ERR_ENTRY_NOT_FOUND;
    }

    air2v3d::specialize_air_module(*parsed.module, *entry->function, resolved_opts);

    air2v3d::TranslatedNir translated;
    st = air2v3d::translate_air_to_nir(*entry, resolved_opts, ctx->backend->nir_options(), translated, err);
    if (st != AIR2V3D_OK) {
        write_error(err_buf, err_buf_size, err);
        return st;
    }

    st = ctx->backend->compile(*entry, translated, resolved_opts, out_program, err);
    if (st != AIR2V3D_OK) {
        write_error(err_buf, err_buf_size, err);
        return st;
    }

    write_error(err_buf, err_buf_size, {});
    return AIR2V3D_OK;
}

void air2v3d_program_destroy(Air2V3DProgram *program) {
    if (!program) return;
    std::free(program->qpu_code);
    std::free(program->uniforms);
    std::free(program->bindings);
    std::free(program->disassembly);
    std::free(program->nir_text);
    std::free(program);
}

const char *air2v3d_status_string(Air2V3DStatus status) {
    switch (status) {
    case AIR2V3D_OK:
        return "OK";
    case AIR2V3D_ERR_INVALID_ARG:
        return "INVALID_ARG";
    case AIR2V3D_ERR_PARSE_FAILED:
        return "PARSE_FAILED";
    case AIR2V3D_ERR_ENTRY_NOT_FOUND:
        return "ENTRY_NOT_FOUND";
    case AIR2V3D_ERR_UNSUPPORTED_IR:
        return "UNSUPPORTED_IR";
    case AIR2V3D_ERR_NIR_VALIDATION:
        return "NIR_VALIDATION";
    case AIR2V3D_ERR_V3D_COMPILE:
        return "V3D_COMPILE";
    case AIR2V3D_ERR_OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    default:
        return "UNKNOWN";
    }
}

} // extern "C"
