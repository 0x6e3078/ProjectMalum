// Compile the fixed V3D programs independently of the application shader compiler.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "bindings.h"
#include "recipes.hpp"
extern "C" {
#include "broadcom/common/v3d_device_info.h"
#include "broadcom/compiler/v3d_compiler.h"
}

namespace {

// Mesa's enum is compiler-private. Translate names at the boundary, so an
// enum renumbering can never silently bind the wrong buffer in the driver.
unsigned binding(quniform_contents kind) {
    switch (kind) {
    case QUNIFORM_CONSTANT:
        return MALUM_LITERAL;
    case QUNIFORM_VIEWPORT_X_SCALE:
        return MALUM_VIEWPORT_X_SCALE;
    case QUNIFORM_VIEWPORT_Y_SCALE:
        return MALUM_VIEWPORT_Y_SCALE;
    case QUNIFORM_VIEWPORT_Z_SCALE:
        return MALUM_VIEWPORT_Z_SCALE;
    case QUNIFORM_VIEWPORT_Z_OFFSET:
        return MALUM_VIEWPORT_Z_OFFSET;
    case QUNIFORM_SSBO_OFFSET:
        return MALUM_SSBO_OFFSET;
    case QUNIFORM_TMU_CONFIG_P0:
        return MALUM_TMU_CONFIG_P0;
    case QUNIFORM_TMU_CONFIG_P1:
        return MALUM_TMU_CONFIG_P1;
    case QUNIFORM_WORK_GROUP_BASE:
        return MALUM_WORK_GROUP_BASE;
    case QUNIFORM_INLINE_UBO_0:
        return MALUM_INLINE_UBO;
    default:
        std::fprintf(stderr, "Unsupported built-in uniform %d\n", int(kind));
        std::exit(1);
    }
}

struct Program {
    std::string name;
    v3d_prog_data *info = nullptr;
    uint64_t *words = nullptr;
    uint32_t bytes = 0;
    unsigned input = 0, output = 0, as = 1, ve = 1;
    unsigned inputs = 0, writes_z = 0, disable_ez = 0, center_w = 0, wait = 0, implicit = 0;
    unsigned attributes[4]{};

    Program(const v3d_compiler *compiler, std::string label, nir_shader *nir, v3d_key *key, unsigned id = 1)
        : name(label) {
        NIR_PASS(_, nir, nir_lower_vars_to_ssa);
        NIR_PASS(_, nir, nir_lower_system_values);
        if (nir->info.stage == MESA_SHADER_FRAGMENT) {
            const auto slots = [](const glsl_type *type, bool) -> unsigned {
                return glsl_count_attribute_slots(type, false);
            };
            NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out, slots,
                     static_cast<nir_lower_io_options>(0));
        }
        NIR_PASS(_, nir, nir_opt_copy_prop);
        NIR_PASS(_, nir, nir_opt_dce);
        nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
        const auto log = [](const char *message, void *) { std::fprintf(stderr, "%s\n", message); };
        words = v3d_compile(compiler, key, &info, nir, log, nullptr, id, 0, &bytes);
        ralloc_free(nir);
        if (!words || !info || !bytes || bytes % 8) {
            std::fprintf(stderr, "Could not compile %s\n", name.c_str());
            std::exit(1);
        }
    }

    Program(const Program &) = delete;
    Program &operator=(const Program &) = delete;
    ~Program() {
        std::free(words);
        ralloc_free(info);
    }

    void vertex(const v3d_vs_prog_data *vs, const vpm_config &config) {
        input = vs->separate_segments ? vs->vpm_input_size : 0;
        output = vs->vpm_output_size;
        as = config.As;
        ve = config.Ve;
        for (unsigned i = 0; i < 4; ++i)
            attributes[i] = vs->vattr_sizes[i];
    }

    void emit(const char *role) const {
        // Keep the prefetch word in the program checksum.
        std::printf(",\"%s\":{\"name\":\"%s\",\"code\":[", role, name.c_str());
        for (unsigned i = 0; i < bytes / 8; i++)
            std::printf("\"%016llx\",", (unsigned long long)words[i]);
        std::printf("\"0000000000000000\"],\"uniforms\":[");
        const auto &u = info->uniforms;
        for (unsigned i = 0; i < u.count; i++)
            std::printf("%s[%u,%u]", i ? "," : "", binding(u.contents[i]), unsigned(u.data[i]));
        std::printf("],\"state\":[%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u]}", unsigned(info->threads),
                    unsigned(info->single_seg), input, output, as, ve, inputs, writes_z, disable_ez, center_w,
                    wait, implicit, attributes[0], attributes[1], attributes[2], attributes[3]);
    }
};

struct Pipeline {
    const char *name, *vertex, *fragment;
    recipes::Surface surface;
    bool mesh = false;
};

void compile_pipeline(const v3d_compiler *compiler, v3d_device_info &device, const Pipeline &p) {
    v3d_fs_key color{};
    color.logicop_func = PIPE_LOGICOP_COPY;
    color.cbufs = color.swap_color_rb = 1;
    // The zero sampler mask selects the packed half return for RGBA8.
    auto *shader = p.mesh ? recipes::shade(p.surface) : recipes::composite(p.surface);
    Program fragment(compiler, std::string(p.fragment) + "_fs", shader, &color.base);
    const auto *fs = reinterpret_cast<const v3d_fs_prog_data *>(fragment.info);
    fragment.inputs = fs->num_inputs;
    fragment.writes_z = fs->writes_z;
    fragment.disable_ez = fs->disable_ez;
    fragment.center_w = fs->uses_center_w;
    fragment.wait = fs->lock_scoreboard_on_first_thrsw;
    fragment.implicit = fs->uses_implicit_point_line_varyings;

    // Compile the coordinate shader with no varyings. The render shader
    // exports exactly the slots read by the linked fragment stage.
    const std::string base(p.vertex);
    v3d_vs_key geometry{};
    geometry.base.is_last_geometry_stage = true;
    geometry.is_coord = true;
    Program coord(compiler, base + "_cs", recipes::vertex(p.mesh), &geometry.base);
    v3d_vs_key linked{};
    linked.base.is_last_geometry_stage = true;
    linked.num_used_outputs = fs->num_inputs;
    for (unsigned i = 0; i < fs->num_inputs; i++)
        linked.used_outputs[i] = fs->input_slots[i];
    Program vertex(compiler, base + "_vs", recipes::vertex(p.mesh), &linked.base, 2);
    auto *cs = reinterpret_cast<v3d_vs_prog_data *>(coord.info);
    auto *vs = reinterpret_cast<v3d_vs_prog_data *>(vertex.info);
    vpm_config bin{}, render{};
    if (!v3d_compute_vpm_config(&device, cs, vs, nullptr, nullptr, &bin, &render)) {
        std::fprintf(stderr, "No VPM layout for %s\n", p.vertex);
        std::exit(1);
    }
    coord.vertex(cs, bin);
    vertex.vertex(vs, render);
    std::printf("{\"pipeline\":\"%s\"", p.name);
    coord.emit("coordinate");
    vertex.emit("vertex");
    fragment.emit("fragment");
    std::puts("}");
}

void compile_kernel(const v3d_compiler *compiler, const char *name, recipes::Operation operation) {
    v3d_key key{};
    Program program(compiler, name, recipes::compute(operation), &key);
    std::printf("{\"kernel\":\"%s\"", name);
    program.emit("compute");
    std::puts("}");
}

} // namespace

int main() {
    using namespace recipes;
    const Pipeline pipelines[] = {
        {"quad_solid", "p2d_solid", "p2d_solid", Surface::Solid},
        {"quad_bgra", "p2d_tex", "p2d_tex_bgra", Surface::Bgra},
        {"quad_half", "p2d_r16f", "p2d_tex_rgba16f", Surface::Half},
        {"quad_xr", "p2d_xr10", "p2d_tex_xr10_2p", Surface::Xr},
        {"quad_mask", "p2d_a8", "p2d_tex_a8", Surface::Mask},
        {"quad_sampler", "p2d_tmu", "p2d_tmu", Surface::Sampler},
        {"mesh_lit", "p3d_lit", "p3d_lit", Surface::Solid, true},
        {"mesh_texture", "p3d_tex", "p3d_tex", Surface::Bgra, true},
        {"mesh_sampler", "p3d_tmu", "p3d_tmu", Surface::Sampler, true},
    };
    v3d_device_info device{};
    device.ver = 71;
    device.rev = device.compat_rev = 7;
    device.qpu_count = 16;
    device.vpm_size = 16384;
    device.clipper_xy_granularity = 64;
    device.cle_readahead = 1024;
    glsl_type_singleton_init_or_ref();
    const auto *compiler = v3d_compiler_init(&device, 4);
    if (!compiler) return 1;
    for (const auto &p : pipelines)
        compile_pipeline(compiler, device, p);
    compile_kernel(compiler, "cs_saxpy_f32", Operation::Saxpy);
    compile_kernel(compiler, "cs_fill_u32", Operation::Fill);
    v3d_compiler_free(compiler);
    glsl_type_singleton_decref();
    return std::ferror(stdout) ? 1 : 0;
}
