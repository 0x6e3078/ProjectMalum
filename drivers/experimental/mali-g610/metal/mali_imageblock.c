/* SPDX-License-Identifier: MIT */
/* Imageblock memory and writes of Metal kernels on the Mali-G610. QuartzCore's blurs return their result this
 * way. The GPU's own tile memory can't be used from compute, so the imageblock is workgroup memory, and the
 * threads of the group copy it to the texture together (imageblock_flush.h). */
#include "mali_air_nir.h"

#include <stdio.h>

#include "imageblock_flush.h"
#include "mfcs.h"

struct copy {
    unsigned slot, count, bits;
    bool is_float;
    uint32_t width, base, pixel_bytes;
    nir_def *dst, *size, *origin, *member, *lod, *extent;
};

static void copy_pixel(nir_builder *b, const struct copy *c, nir_def *index) {
    nir_def *sx = nir_channel(b, c->size, 0);
    nir_def *row = nir_udiv(b, index, sx);
    nir_def *at = nir_vec2(b, nir_isub(b, index, nir_imul(b, row, sx)), row);
    nir_def *to = nir_iadd(b, c->dst, at);
    nir_push_if(b, nir_ball(b, nir_ult(b, to, c->extent)));
    nir_def *from = nir_iadd(b, c->origin, at);
    nir_def *pixel = nir_iadd(b, nir_imul_imm(b, nir_channel(b, from, 1), c->width), nir_channel(b, from, 0));
    nir_def *offset =
        nir_iadd(b, nir_iadd_imm(b, nir_imul_imm(b, pixel, c->pixel_bytes), c->base), c->member);
    nir_def *v = nir_load_shared(b, c->count, c->bits, offset, .align_mul = c->bits / 8u);
    if (c->bits == 16u) v = c->is_float ? nir_f2f32(b, v) : nir_u2u32(b, v);
    nir_image_store(b, nir_imm_int(b, (int)c->slot), nir_pad_vec4(b, to), nir_imm_int(b, 0),
                    nir_pad_vec4(b, v), c->lod, .image_dim = GLSL_SAMPLER_DIM_2D,
                    .format = c->is_float ? PIPE_FORMAT_R32G32B32A32_FLOAT : PIPE_FORMAT_R32G32B32A32_UINT,
                    .src_type = c->is_float ? nir_type_float32 : nir_type_uint32);
    nir_pop_if(b, NULL);
}

static bool lower_write(nir_function_impl *impl, nir_intrinsic_instr *in,
                        const struct mali_air_cs_config *cfg, uint32_t threads) {
    if (!nir_src_is_const(in->src[0])) return false;
    struct copy c = {
        .slot = nir_src_as_uint(in->src[0]),
        .width = cfg->imageblock[0],
        .base = cfg->imageblock_base,
        .pixel_bytes = cfg->imageblock_pixel_bytes,
    };
    if (!decode_ib_flush_fmt(nir_intrinsic_format(in), &c.count, &c.bits, &c.is_float)) return false;

    nir_builder b = nir_builder_at(nir_before_instr(&in->instr));
    c.dst = nir_channels(&b, in->src[1].ssa, 0x3);
    c.size = nir_channels(&b, in->src[1].ssa, 0xc);
    c.member = in->src[2].ssa;
    c.origin = nir_channels(&b, in->src[3].ssa, 0x3);
    c.lod = in->src[4].ssa;
    c.extent = nir_image_size(&b, 2, 32, in->src[0].ssa, c.lod, .image_dim = GLSL_SAMPLER_DIM_2D);

    nir_def *total = nir_imul(&b, nir_channel(&b, c.size, 0), nir_channel(&b, c.size, 1));
    /* A write that stayed inside an `if` belongs to the threads that reach it, and each copies all of it. */
    const bool shared = is_parallel_ib_flush(&in->instr) && threads > 1u;
    nir_def *first = shared ? nir_load_local_invocation_index(&b) : nir_imm_int(&b, 0);
    uint32_t sx = 0u, sy = 0u;
    if (shared && extract_const_u32(in->src[1].ssa, 2u, &sx, 0) &&
        extract_const_u32(in->src[1].ssa, 3u, &sy, 0) && (uint64_t)sx * sy <= threads) {
        nir_push_if(&b, nir_ult(&b, first, total));
        copy_pixel(&b, &c, first);
        nir_pop_if(&b, NULL);
    } else {
        nir_variable *var = nir_local_variable_create(impl, glsl_uint_type(), "imageblock_pixel");
        nir_store_var(&b, var, first, 1);
        nir_push_loop(&b);
        nir_def *i = nir_load_var(&b, var);
        nir_break_if(&b, nir_uge(&b, i, total));
        copy_pixel(&b, &c, i);
        nir_store_var(&b, var, nir_iadd_imm(&b, i, shared ? threads : 1u), 1);
        nir_pop_loop(&b, NULL);
    }
    nir_instr_remove(&in->instr);
    return true;
}

bool mali_lower_imageblock(nir_shader *nir, const struct mali_air_cs_config *cfg, char *err,
                           size_t err_size) {
    if (!cfg->imageblock_pixel_bytes) return true;
    const uint64_t bytes = (uint64_t)cfg->imageblock[0] * cfg->imageblock[1] * cfg->imageblock_pixel_bytes;
    if (!bytes || cfg->imageblock_base + bytes > MFCS_MAX_THREADGROUP_MEMORY) {
        if (err && err_size)
            snprintf(err, err_size, "imageblock of %ux%u pixels with %u bytes doesn't fit",
                     cfg->imageblock[0], cfg->imageblock[1], cfg->imageblock_pixel_bytes);
        return false;
    }
    nir->info.shared_size = cfg->imageblock_base + (((uint32_t)bytes + 15u) & ~15u);

    /* Threads outside the grid don't run, so they can't take part in a write of the whole group. */
    if (!cfg->bounded_grid) {
        bool progress;
        do { /* what goto lowering leaves hides the `if (tid == 0)` */
            progress = false;
            NIR_PASS(progress, nir, nir_opt_remove_phis);
            NIR_PASS(progress, nir, nir_opt_constant_folding);
            NIR_PASS(progress, nir, nir_opt_dead_cf);
            NIR_PASS(progress, nir, nir_opt_dce);
        } while (progress);
        hoist_imageblock_flushes(nir, cfg->local_size);
    }

    nir_function_impl *impl = nir_shader_get_entrypoint(nir);
    const uint32_t threads = cfg->local_size[0] * cfg->local_size[1] * cfg->local_size[2];
    for (bool found = true; found;) {
        found = false;
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (!is_ib_flush(instr)) continue;
                if (!lower_write(impl, nir_instr_as_intrinsic(instr), cfg, threads)) {
                    if (err && err_size) snprintf(err, err_size, "unsupported imageblock write");
                    return false;
                }
                found = true;
                break; /* the blocks have changed */
            }
            if (found) break;
        }
    }
    nir_progress(true, impl, nir_metadata_none);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
    NIR_PASS(_, nir, nir_opt_constant_folding);
    return true;
}
