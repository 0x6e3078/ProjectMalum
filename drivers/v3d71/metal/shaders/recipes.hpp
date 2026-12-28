#pragma once

// Fixed pipelines use the layouts and shading model from Cam396's graphics work.
// See LICENSE at the repository root (MIT). Compile against the pinned Mesa API.
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

#include "nir_options.h"

namespace recipes {

// A shader's driver locations are dense even if the linked pipeline only
// uses a subset of the varyings. Logical slots stay fixed between stages.
struct Stage {
    nir_builder ir;
    unsigned reads = 0, writes = 0;

    Stage(mesa_shader_stage stage, const char *name, unsigned constants = 0, unsigned buffers = 0)
        : ir(nir_builder_init_simple_shader(stage, &malum_v3d71_options, "%s", name)) {
        ir.shader->info.num_ubos = constants;
        ir.shader->info.num_ssbos = buffers;
    }

    nir_variable *input(const char *name, unsigned slot, unsigned size = 4) {
        auto *v = nir_variable_create(ir.shader, nir_var_shader_in, glsl_vec_type(size), name);
        v->data.driver_location = reads++;
        if (ir.shader->info.stage == MESA_SHADER_FRAGMENT) {
            v->data.location = VARYING_SLOT_VAR0 + slot;
            v->data.interpolation = INTERP_MODE_SMOOTH;
        } else {
            v->data.location = VERT_ATTRIB_GENERIC0 + slot;
        }
        return v;
    }

    nir_variable *output(const char *name, unsigned location) {
        auto *v = nir_variable_create(ir.shader, nir_var_shader_out, glsl_vec4_type(), name);
        v->data.location = location;
        v->data.driver_location = writes++;
        return v;
    }

    nir_def *constant(unsigned offset, unsigned size = 1) {
        const unsigned bytes = 4 * size;
        return nir_load_ubo(&ir, size, 32, nir_imm_int(&ir, 0), nir_imm_int(&ir, offset), .align_mul = bytes,
                            .range_base = offset, .range = bytes);
    }

    nir_def *load(unsigned index, nir_def *address) {
        return nir_load_ssbo(&ir, 1, 32, nir_imm_int(&ir, index), address, .align_mul = 4);
    }

    nir_def *multiply(unsigned offset, nir_def *vector) {
        nir_def *columns[4];
        for (unsigned i = 0; i != 4; ++i)
            columns[i] = constant(offset + i * 16, 4);
        nir_def *sum = nullptr;
        for (unsigned i = 0; i != 4; ++i) {
            auto *term = nir_fmul(&ir, columns[i], nir_channel(&ir, vector, i));
            sum = sum ? nir_fadd(&ir, sum, term) : term;
        }
        return sum;
    }
};

// Both vertex layouts export position, one auxiliary vector and color.
// Meshes pack world Z into the normal and world XY alongside the UV.
nir_shader *vertex(bool mesh) {
    Stage stage(MESA_SHADER_VERTEX, mesh ? "p3d_vs" : "p2d_vs", mesh);
    auto *b = &stage.ir;
    auto *position = stage.input("position", 0, mesh ? 3 : 2);
    auto *aux = stage.input(mesh ? "normal" : "uv", 1, mesh ? 3 : 2);
    auto *color = stage.input("color", 2);
    auto *texture = mesh ? stage.input("uv", 3, 2) : nullptr;
    auto *clip = stage.output("gl_Position", VARYING_SLOT_POS);
    auto *first = stage.output("aux", VARYING_SLOT_VAR0);
    auto *tint = stage.output("color", VARYING_SLOT_VAR1);
    auto *last = mesh ? stage.output("uv_and_xy", VARYING_SLOT_VAR2) : nullptr;
    auto *p = nir_load_var(b, position);
    auto *a = nir_load_var(b, aux);
    auto *rgba = nir_load_var(b, color);
    auto *uv = mesh ? nir_load_var(b, texture) : nullptr;
    auto extend = [&](nir_def *v, float w) {
        return nir_vec4(b, nir_channel(b, v, 0), nir_channel(b, v, 1),
                        mesh ? nir_channel(b, v, 2) : nir_imm_float(b, 0), nir_imm_float(b, w));
    };
    auto *point = extend(p, 1);
    auto *secondary = extend(a, 0);
    nir_def *packed = nullptr;
    if (mesh) {
        auto *ndc = stage.multiply(0, point);
        auto *normal = stage.multiply(64, secondary);
        auto *world = stage.multiply(64, point);
        point = ndc;
        secondary = nir_vec4(b, nir_channel(b, normal, 0), nir_channel(b, normal, 1),
                             nir_channel(b, normal, 2), nir_channel(b, world, 2));
        packed = nir_vec4(b, nir_channel(b, uv, 0), nir_channel(b, uv, 1), nir_channel(b, world, 0),
                          nir_channel(b, world, 1));
    }
    nir_store_var(b, clip, point, 15);
    nir_store_var(b, first, secondary, 15);
    nir_store_var(b, tint, rgba, 15);
    if (mesh) nir_store_var(b, last, packed, 15);
    return b->shader;
}

// A work item is one output dword. The second constant is either the
// literal word or the scalar multiplier for x. Guard partial workgroups.
enum class Operation { Fill, Saxpy };

nir_shader *compute(Operation op) {
    const bool saxpy = op == Operation::Saxpy;
    Stage stage(MESA_SHADER_COMPUTE, saxpy ? "cs_saxpy_f32" : "cs_fill_u32", 1, saxpy ? 3 : 1);
    nir_builder *b = &stage.ir;
    auto &local = b->shader->info.workgroup_size;
    local[0] = 64;
    local[1] = local[2] = 1;
    auto *index = nir_channel(b, nir_load_global_invocation_id(b, 32), 0);
    auto *count = stage.constant(0);
    auto *value = stage.constant(4);
    nir_push_if(b, nir_ult(b, index, count));
    auto *offset = nir_ishl_imm(b, index, 2);
    if (saxpy) {
        auto *x = stage.load(1, offset);
        auto *y = stage.load(2, offset);
        value = nir_fadd(b, nir_fmul(b, value, x), y);
    }
    nir_store_ssbo(b, value, nir_imm_int(b, 0), offset, .write_mask = 1, .align_mul = 4);
    nir_pop_if(b, nullptr);
    return b->shader;
}

enum class Surface { Solid, Bgra, Half, Xr, Mask, Sampler };

// Pitches in the constant buffer are in pixels, except for the optional
// alpha plane, where the pitch is in bytes. Byte reads use aligned words.
struct Image {
    Stage &stage;
    nir_builder *b;
    nir_def *width, *height, *pitch;
    nir_def *flags = nullptr, *alphaPitch = nullptr;
    nir_def *right, *bottom;

    Image(Stage &s, Surface format, unsigned base)
        : stage(s), b(&s.ir), width(s.constant(base)), height(s.constant(base + 4)),
          pitch(s.constant(base + 8)) {
        if (format == Surface::Xr) {
            flags = s.constant(12);
            alphaPitch = s.constant(16);
        }
        right = nir_iadd_imm(b, width, -1);
        bottom = nir_iadd_imm(b, height, -1);
    }

    nir_def *byte(unsigned buffer, nir_def *offset) {
        auto *pixel = stage.load(buffer, nir_iand_imm(b, offset, ~3));
        auto *bits = nir_ishl_imm(b, nir_iand_imm(b, offset, 3), 3);
        auto *sample = nir_iand_imm(b, nir_ushr(b, pixel, bits), 255);
        return nir_fmul_imm(b, nir_u2f32(b, sample), 1.0f / 255.0f);
    }

    nir_def *clamp(nir_def *coord, nir_def *limit) {
        return nir_imax(b, nir_imm_int(b, 0), nir_imin(b, coord, limit));
    }

    nir_def *fetch(Surface surface, nir_def *x, nir_def *y) {
        auto *cx = clamp(x, right);
        auto *cy = clamp(y, bottom);
        auto *pixel = nir_iadd(b, nir_imul(b, cy, pitch), cx);
        if (surface == Surface::Mask) return byte(0, pixel);
        if (surface == Surface::Half) {
            auto *lo = nir_ishl_imm(b, pixel, 3);
            auto *hi = nir_iadd_imm(b, lo, 4);
            auto *rg = nir_unpack_half_2x16(b, stage.load(0, lo));
            auto *ba = nir_unpack_half_2x16(b, stage.load(0, hi));
            return nir_vec4(b, nir_channel(b, rg, 0), nir_channel(b, rg, 1), nir_channel(b, ba, 0),
                            nir_channel(b, ba, 1));
        }
        auto *word = stage.load(0, nir_ishl_imm(b, pixel, 2));
        auto *factor = nir_imm_float(b, 1.0f / 255.0f);
        nir_def *channels[4];
        for (unsigned i = 0; i < 4; ++i) {
            auto *field = i ? nir_ushr_imm(b, word, i * 8) : word;
            if (i != 3) field = nir_iand_imm(b, field, 255);
            channels[i] = nir_fmul(b, nir_u2f32(b, field), factor);
        }
        return nir_vec4(b, channels[2], channels[1], channels[0], channels[3]);
    }

    nir_def *linear(Surface format, nir_def *uv) {
        auto centered = [&](unsigned axis, nir_def *size) {
            auto *pos = nir_fmul(b, nir_channel(b, uv, axis), nir_u2f32(b, size));
            return nir_fsub(b, pos, nir_imm_float(b, 0.5f));
        };
        auto *x = centered(0, width);
        auto *y = centered(1, height);
        auto *left = nir_ffloor(b, x);
        auto *top = nir_ffloor(b, y);
        auto *dx = nir_fsub(b, x, left);
        auto *dy = nir_fsub(b, y, top);
        auto *i = nir_f2i32(b, left);
        auto *j = nir_f2i32(b, top);
        auto *next = nir_iadd_imm(b, i, 1);
        auto *below = nir_iadd_imm(b, j, 1);
        auto *a = fetch(format, i, j);
        auto *c = fetch(format, next, j);
        auto *d = fetch(format, i, below);
        auto *e = fetch(format, next, below);
        return nir_flrp(b, nir_flrp(b, a, c, dx), nir_flrp(b, d, e, dx), dy);
    }

    nir_def *coordinate(nir_def *uv, unsigned axis) {
        auto *fraction = nir_channel(b, uv, axis);
        auto *size = nir_u2f32(b, axis ? height : width);
        return nir_f2i32(b, nir_fmul(b, fraction, size));
    }

    nir_def *unit(nir_def *value) {
        return nir_fmin(b, nir_fmax(b, value, nir_imm_float(b, 0)), nir_imm_float(b, 1));
    }

    nir_def *srgb(nir_def *rgba) {
        nir_def *out[4];
        for (unsigned k = 0; k < 3; ++k) {
            auto *value = unit(nir_channel(b, rgba, k));
            auto *toe = nir_fmul_imm(b, value, 12.92f);
            auto *positive = nir_fmax(b, value, nir_imm_float(b, 1e-6f));
            auto *gamma = nir_fpow(b, positive, nir_imm_float(b, 1.0f / 2.4f));
            auto *high = nir_fsub(b, nir_fmul_imm(b, gamma, 1.055f), nir_imm_float(b, 0.055f));
            out[k] = nir_bcsel(b, nir_flt(b, value, nir_imm_float(b, 0.0031308f)), toe, high);
        }
        out[3] = unit(nir_channel(b, rgba, 3));
        return nir_vec4(b, out[0], out[1], out[2], out[3]);
    }

    nir_def *xr(nir_def *uv) {
        auto *x = clamp(coordinate(uv, 0), right);
        auto *y = clamp(coordinate(uv, 1), bottom);
        auto *index = nir_iadd(b, nir_imul(b, y, pitch), x);
        auto *packed = stage.load(0, nir_ishl_imm(b, index, 2));
        nir_def *bgr[3];
        for (unsigned k = 0; k < 3; ++k) {
            auto *shifted = k ? nir_ushr_imm(b, packed, k * 10) : packed;
            auto *sample = nir_u2f32(b, nir_iand_imm(b, shifted, 1023));
            auto *linear = nir_fsub(b, sample, nir_imm_float(b, 384));
            bgr[k] = unit(nir_fmul_imm(b, linear, 1.0f / 510.0f));
        }
        auto *coverage = byte(1, nir_iadd(b, nir_imul(b, y, alphaPitch), x));
        auto *hasAlpha = nir_ine_imm(b, nir_iand_imm(b, flags, 1), 0);
        auto *alpha = nir_bcsel(b, hasAlpha, coverage, nir_imm_float(b, 1));
        auto *clear = nir_feq(b, alpha, nir_imm_float(b, 0));
        return nir_bcsel(b, clear, nir_imm_vec4(b, 0, 0, 0, 0), nir_vec4(b, bgr[2], bgr[1], bgr[0], alpha));
    }
};

nir_def *sample(nir_builder *b, nir_def *uv) {
    auto *coord = nir_vec2(b, nir_channel(b, uv, 0), nir_channel(b, uv, 1));
    auto *op = nir_tex_instr_create(b->shader, 1);
    op->op = nir_texop_tex;
    op->sampler_dim = GLSL_SAMPLER_DIM_2D;
    op->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
    op->coord_components = 2;
    op->dest_type = nir_type_float32;
    nir_def_init(&op->instr, &op->def, 4, 32);
    nir_builder_instr_insert(b, &op->instr);
    return &op->def;
}

nir_shader *composite(Surface format) {
    const bool solid = format == Surface::Solid;
    const bool inMemory = !solid && format != Surface::Sampler;
    Stage stage(MESA_SHADER_FRAGMENT, "composite", inMemory, format == Surface::Xr ? 2 : inMemory);
    nir_builder *b = &stage.ir;
    auto *coords = solid ? nullptr : stage.input("uv", 0);
    auto *color = stage.input("color", 1);
    auto *target = stage.output("pixel", FRAG_RESULT_DATA0);
    auto *uv = solid ? nullptr : nir_load_var(b, coords);
    auto *rgba = nir_load_var(b, color);
    if (format == Surface::Sampler) {
        rgba = nir_fmul(b, sample(b, uv), rgba);
    } else if (inMemory) {
        Image image(stage, format, 0);
        auto *texel = format == Surface::Xr ? image.xr(uv) : image.linear(format, uv);
        if (format == Surface::Half) texel = image.srgb(texel);
        if (format == Surface::Mask) texel = nir_vec4(b, texel, texel, texel, texel);
        rgba = nir_fmul(b, texel, rgba);
    }
    nir_store_var(b, target, rgba, 15);
    return b->shader;
}

// Blinn-Phong shading. The mesh UBO has two matrices, a light vector
// (ambient in W), the camera (specular strength in W), then texture geometry.
nir_shader *shade(Surface source) {
    Stage stage(MESA_SHADER_FRAGMENT, "shade", 1, source == Surface::Bgra);
    auto *b = &stage.ir;
    auto *aux = stage.input("normal_and_z", 0);
    auto *color = stage.input("color", 1);
    auto *coords = stage.input("uv_and_xy", 2);
    auto *pixel = stage.output("pixel", FRAG_RESULT_DATA0);
    auto *normal = nir_load_var(b, aux);
    auto *albedo = nir_load_var(b, color);
    auto *uv = nir_load_var(b, coords);
    auto xyz = [&](nir_def *v) {
        return nir_vec3(b, nir_channel(b, v, 0), nir_channel(b, v, 1), nir_channel(b, v, 2));
    };
    auto normalize = [&](nir_def *v) {
        auto *length2 = nir_fmax(b, nir_fdot3(b, v, v), nir_imm_float(b, 1e-6f));
        return nir_fmul(b, v, nir_frsq(b, length2));
    };
    auto *direction = normalize(xyz(normal));
    auto *light = stage.constant(128, 4);
    auto *camera = stage.constant(144, 4);
    auto *sun = xyz(light);
    auto *ambient = nir_channel(b, light, 3);
    auto *intensity = nir_channel(b, camera, 3);
    auto cosine = [&](nir_def *v) { return nir_fmax(b, nir_fdot3(b, direction, v), nir_imm_float(b, 0)); };
    auto *diffuse = cosine(sun);
    auto *point = nir_vec3(b, nir_channel(b, uv, 2), nir_channel(b, uv, 3), nir_channel(b, normal, 3));
    auto *eye = normalize(nir_fsub(b, xyz(camera), point));
    auto *shine = cosine(normalize(nir_fadd(b, sun, eye)));
    for (unsigned i = 0; i != 5; ++i)
        shine = nir_fmul(b, shine, shine);
    auto *specular = nir_fmul(b, shine, intensity);
    if (source == Surface::Bgra) {
        Image image(stage, source, 160);
        albedo = nir_fmul(b, albedo, image.linear(source, uv));
    } else if (source == Surface::Sampler) {
        albedo = nir_fmul(b, albedo, sample(b, uv));
    }
    auto *lighting = nir_fadd(b, ambient, nir_fmul_imm(b, diffuse, 0.85f));
    nir_def *rgb[3];
    for (unsigned i = 0; i < 3; ++i) {
        auto *base = nir_fmul(b, nir_channel(b, albedo, i), lighting);
        rgb[i] = nir_fsat(b, nir_fadd(b, base, specular));
    }
    auto *out = nir_vec4(b, rgb[0], rgb[1], rgb[2], nir_channel(b, albedo, 3));
    nir_store_var(b, pixel, out, 15);
    return b->shader;
}

} // namespace recipes
