/* SPDX-License-Identifier: MIT */
/* Unified RK3588 Mali-G610 render pass execution implementing mfrp_pass_* / mfrp_draw()
 * Pipeline compilation lives in mali_gallium_pipeline.c.
 */
#include "mali_gallium_pipeline.h"
#include "mali_gallium_queue.h"
#include "rk3588_mali_uapi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/u_inlines.h"
#include "util/format/u_format.h"
#include "util/u_upload_mgr.h"
#include "xf86drm.h"

enum mali_rec_kind { MALI_REC_DRAW = 0, MALI_REC_BARRIER = 1 };

struct mali_rec_item {
    enum mali_rec_kind kind;
    uint32_t query_entry;
    struct mfrp_draw_state st;
    struct mfrp_draw dr;
    size_t index_bytes_off;
    size_t vs_bytes_off[MFCS_MAX_BUFFERS];
    size_t fs_bytes_off[MFCS_MAX_BUFFERS];
};

struct mfrp_pass {
    struct mali_job job;
    struct mfrp_ticket *ticket;
    struct mfrp_pass_desc desc;
    struct mfrp_output output;
    bool has_output, batch, defer_translation;

    struct mali_rec_item *items;
    unsigned item_count, item_cap;

    uint8_t *arena;
    size_t arena_used, arena_cap;

    uint32_t cur_query_entry;
    uint32_t max_query_entry;
    bool has_queries;
    uint64_t *counts_out;
    uint32_t counts_n;
};

static size_t pass_arena_copy(struct mfrp_pass *pass, const void *src, size_t len) {
    if (!src || !len || len > (64u << 20)) return SIZE_MAX;
    if (pass->arena_used > SIZE_MAX - 15u) return SIZE_MAX;
    size_t off = (pass->arena_used + 15u) & ~(size_t)15u;
    if (off > SIZE_MAX - len) return SIZE_MAX;
    const size_t need = off + len;
    if (need > pass->arena_cap) {
        size_t ncap = pass->arena_cap ? pass->arena_cap : 16384u;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2u) {
                ncap = need;
                break;
            }
            ncap *= 2u;
        }
        uint8_t *nb = realloc(pass->arena, ncap);
        if (!nb) return SIZE_MAX;
        pass->arena = nb;
        pass->arena_cap = ncap;
    }
    memcpy(pass->arena + off, src, len);
    pass->arena_used = need;
    return off;
}

static void pass_free(struct mfrp_pass *pass) {
    if (!pass) return;
    for (unsigned i = 0u; i < pass->item_count; ++i) {
        if (pass->items[i].kind == MALI_REC_DRAW) mali_pipeline_release(pass->items[i].st.pipeline);
    }
    free(pass->items);
    free(pass->arena);
    free(pass);
}

struct mfrp_pass *mfrp_pass_begin(const struct mfrp_pass_desc *d, char *err, size_t err_size) {
    if (!d || !d->width || !d->height || d->width > 16384u || d->height > 16384u || d->samples > 1u ||
        d->layers > UINT16_MAX) {
        if (err && err_size) snprintf(err, err_size, "invalid render pass dimensions");
        return NULL;
    }
    for (unsigned i = 0; i < MFRP_MAX_RTS + 2u; ++i) {
        const struct mfrp_attachment *a = i < MFRP_MAX_RTS    ? &d->color[i]
                                          : i == MFRP_MAX_RTS ? &d->depth
                                                              : &d->stencil;
        if (!a->pixel_format) continue;
        enum pipe_format pf = mali_mtl_to_pipe_format(a->pixel_format);
        if (pf == PIPE_FORMAT_NONE || (i < MFRP_MAX_RTS && util_format_is_depth_or_stencil(pf)) ||
            (i == MFRP_MAX_RTS && !util_format_has_depth(util_format_description(pf))) ||
            (i == MFRP_MAX_RTS + 1u && !util_format_has_stencil(util_format_description(pf))) ||
            a->width < d->width || a->height < d->height || a->load > 2u || a->resolve ||
            (d->layers > 1u &&
             a->layer_stride < (uint64_t)a->pitch * util_format_get_nblocksy(pf, a->height))) {
            if (err && err_size) snprintf(err, err_size, "invalid or unsupported attachment %u", i);
            return NULL;
        }
    }
    struct mfrp_pass *pass = calloc(1, sizeof(*pass));
    if (!pass) {
        if (err && err_size) snprintf(err, err_size, "out of memory");
        return NULL;
    }
    pass->desc = *d;
    pass->cur_query_entry = MFRP_NOT_COUNTED;
    return pass;
}

void mfrp_track_output(struct mfrp_pass *pass, struct mfrp_output output) {
    if (!pass) return;
    pass->output = output;
    pass->has_output = (output.mark != NULL);
}

int mfrp_pass_set_color_store(struct mfrp_pass *pass, unsigned index, uint8_t store, uint8_t resolve,
                              char *err, size_t err_size) {
    if (!pass || index >= MFRP_MAX_RTS || !pass->desc.color[index].pixel_format) {
        if (err && err_size) snprintf(err, err_size, "invalid color attachment %u", index);
        return 0;
    }
    if (resolve) {
        if (err && err_size) snprintf(err, err_size, "attachment %u cannot resolve a single sample", index);
        return 0;
    }
    pass->desc.color[index].store = store;
    pass->desc.color[index].resolve = resolve;
    return 1;
}

int mfrp_pass_set_zs_store(struct mfrp_pass *pass, uint8_t stencil, uint8_t store) {
    if (!pass) return 0;
    if (stencil)
        pass->desc.stencil.store = store;
    else
        pass->desc.depth.store = store;
    return 1;
}

static struct mali_rec_item *pass_append(struct mfrp_pass *pass) {
    if (pass->item_count == pass->item_cap) {
        if (pass->item_cap > UINT32_MAX / 2u) return NULL;
        unsigned ncap = pass->item_cap ? pass->item_cap * 2u : 32u;
        struct mali_rec_item *ni = realloc(pass->items, ncap * sizeof(*ni));
        if (!ni) return NULL;
        pass->items = ni;
        pass->item_cap = ncap;
    }
    struct mali_rec_item *it = &pass->items[pass->item_count++];
    memset(it, 0, sizeof(*it));
    for (unsigned i = 0u; i < MFCS_MAX_BUFFERS; ++i) {
        it->vs_bytes_off[i] = SIZE_MAX;
        it->fs_bytes_off[i] = SIZE_MAX;
    }
    return it;
}

int mfrp_pass_barrier(struct mfrp_pass *pass, char *err, size_t err_size) {
    if (!pass) return 0;
    if (pass->item_count == 0u) return 1;
    struct mali_rec_item *it = pass_append(pass);
    if (!it) {
        if (err && err_size) snprintf(err, err_size, "out of memory");
        return 0;
    }
    it->kind = MALI_REC_BARRIER;
    return 1;
}

int mfrp_pass_count(struct mfrp_pass *pass, uint32_t entry) {
    if (!pass) return 0;
    pass->cur_query_entry = entry;
    if (entry != MFRP_NOT_COUNTED) {
        pass->has_queries = true;
        if (entry + 1u > pass->max_query_entry) pass->max_query_entry = entry + 1u;
    }
    return 1;
}

void mfrp_pass_counts(struct mfrp_pass *pass, uint64_t *counts, uint32_t n) {
    if (!pass) return;
    pass->counts_out = counts;
    pass->counts_n = n;
}

void mfrp_pass_abort(struct mfrp_pass *pass) {
    pass_free(pass);
}

int mfrp_draw(struct mfrp_pass *pass, const struct mfrp_draw_state *st, const struct mfrp_draw *dr, char *err,
              size_t err_size) {
    if (!pass || !st || !st->pipeline || !dr) {
        if (err && err_size) snprintf(err, err_size, "invalid mfrp_draw arguments");
        return 0;
    }
    if (dr->primitive > 4u || st->cull_mode > 2u || st->winding > 1u || st->depth_compare > 7u) {
        if (err && err_size) snprintf(err, err_size, "unsupported primitive, raster or depth state");
        return 0;
    }
    for (unsigned i = 0; st->stencil_enabled && i < 2; ++i) {
        const struct mfrp_stencil_face *f = i ? &st->stencil_back : &st->stencil_front;
        if (f->compare > 7u || f->fail > 7u || f->depth_fail > 7u || f->pass > 7u) {
            if (err && err_size) snprintf(err, err_size, "unsupported stencil state");
            return 0;
        }
    }
    if (!dr->instance_count || !dr->vertex_count) return 1;
    if (dr->instance_count - 1u > UINT32_MAX - dr->base_instance ||
        dr->vertex_count - 1u > UINT32_MAX - dr->vertex_start) {
        if (err && err_size) snprintf(err, err_size, "draw range overflow");
        return 0;
    }
    if (dr->indexed) {
        const uint64_t bytes = ((uint64_t)dr->vertex_start + dr->vertex_count) * (dr->index_type ? 4u : 2u);
        const uint32_t limit = dr->index.bytes ? dr->index.bytes_len : dr->index.size;
        if ((!dr->index.bytes && !dr->index.handle) || dr->index_type > 1u ||
            ((limit || dr->index.bytes) && bytes > limit) ||
            (!dr->index.bytes && dr->index.offset + bytes > MALUM_MALI_MAX_BO_BYTES)) {
            if (err && err_size) snprintf(err, err_size, "invalid index range");
            return 0;
        }
    }
    if (!pass->defer_translation) mali_pipeline_translate_nir(st->pipeline);
    if (st->pipeline->state < 0) {
        if (err && err_size) snprintf(err, err_size, "%s", st->pipeline->err);
        return 0;
    }

    struct mali_rec_item *it = pass_append(pass);
    if (!it) {
        if (err && err_size) snprintf(err, err_size, "out of memory recording draw");
        return 0;
    }
    it->kind = MALI_REC_DRAW;
    it->query_entry = pass->cur_query_entry;
    it->st = *st;
    it->dr = *dr;
    if (dr->indexed && dr->index.bytes) {
        it->index_bytes_off = pass_arena_copy(pass, dr->index.bytes, dr->index.bytes_len);
        if (it->index_bytes_off == SIZE_MAX) {
            pass->item_count--;
            if (err && err_size) snprintf(err, err_size, "cannot record index data");
            return 0;
        }
        it->dr.index.bytes = NULL;
    } else {
        it->index_bytes_off = SIZE_MAX;
    }
    mali_pipeline_retain(st->pipeline);

    for (unsigned i = 0u; i < MFCS_MAX_BUFFERS; ++i) {
        if (st->vs.buffers[i].bytes && st->vs.buffers[i].bytes_len) {
            size_t off = pass_arena_copy(pass, st->vs.buffers[i].bytes, st->vs.buffers[i].bytes_len);
            if (off == SIZE_MAX) {
                mali_pipeline_release(it->st.pipeline);
                pass->item_count--;
                if (err && err_size) snprintf(err, err_size, "out of memory copying VS setBytes");
                return 0;
            }
            it->vs_bytes_off[i] = off;
            it->st.vs.buffers[i].bytes = NULL;
        }
        if (st->fs.buffers[i].bytes && st->fs.buffers[i].bytes_len) {
            size_t off = pass_arena_copy(pass, st->fs.buffers[i].bytes, st->fs.buffers[i].bytes_len);
            if (off == SIZE_MAX) {
                mali_pipeline_release(it->st.pipeline);
                pass->item_count--;
                if (err && err_size) snprintf(err, err_size, "out of memory copying FS setBytes");
                return 0;
            }
            it->fs_bytes_off[i] = off;
            it->st.fs.buffers[i].bytes = NULL;
        }
    }
    return 1;
}

static bool replay_draw_locked(struct mali_ctx *ctx, struct mfrp_pass *pass, struct mali_rec_item *it,
                               char *err, size_t err_size) {
    struct mfrp_pipeline *p = it->st.pipeline;
    if (!mali_pipeline_ensure_csos_locked(ctx, p, err, err_size)) return false;

    for (unsigned i = 0u; i < MFCS_MAX_BUFFERS; ++i) {
        if (it->vs_bytes_off[i] != SIZE_MAX) it->st.vs.buffers[i].bytes = pass->arena + it->vs_bytes_off[i];
        if (it->fs_bytes_off[i] != SIZE_MAX) it->st.fs.buffers[i].bytes = pass->arena + it->fs_bytes_off[i];
    }

    struct pipe_context *pipe = ctx->pipe;
    struct cso_context *cso = ctx->cso;
    const struct mfrp_draw_state *st = &it->st;
    if (it->index_bytes_off != SIZE_MAX) it->dr.index.bytes = pass->arena + it->index_bytes_off;
    const struct mfrp_draw *dr = &it->dr;

    cso_set_vertex_shader_handle(cso, p->vs_cso);
    cso_set_fragment_shader_handle(cso, p->fs_cso);
    cso_set_blend(cso, &p->blend);
    struct pipe_blend_color bc = {0};
    if (st->has_blend_color) memcpy(bc.color, st->blend_color, sizeof(bc.color));
    pipe->set_blend_color(pipe, &bc);

    struct pipe_rasterizer_state rast;
    memset(&rast, 0, sizeof(rast));
    rast.clip_halfz = 1u;
    rast.half_pixel_center = 1u;
    rast.front_ccw = (st->winding == 1u) ? 1u : 0u;
    rast.cull_face = (st->cull_mode == 1u) ? PIPE_FACE_FRONT : (st->cull_mode == 2u) ? PIPE_FACE_BACK : 0u;
    rast.fill_front = st->fill_lines ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
    rast.fill_back = rast.fill_front;
    rast.scissor = st->has_scissor ? 1u : 0u;
    rast.depth_clip_near = st->depth_clamp ? 0u : 1u;
    rast.depth_clip_far = st->depth_clamp ? 0u : 1u;
    rast.depth_clamp = st->depth_clamp ? 1u : 0u;
    rast.multisample = (pass->desc.samples > 1u) ? 1u : 0u;
    rast.rasterizer_discard = p->desc.rasterization_enabled ? 0u : 1u;
    rast.point_size_per_vertex = p->vs_info.writes_point_size ? 1u : 0u;
    rast.point_quad_rasterization = 1u;
    rast.point_size = 1.0f;
    rast.line_width = 1.0f;
    if (p->fs_info.reads_point_coord) {
        rast.sprite_coord_mode = PIPE_SPRITE_COORD_LOWER_LEFT;
        rast.sprite_coord_enable = 1u << 8;
    }
    if (st->depth_bias != 0.0f || st->depth_slope != 0.0f) {
        rast.offset_tri = 1u;
        rast.offset_line = 1u;
        rast.offset_point = 1u;
        rast.offset_units = st->depth_bias;
        rast.offset_scale = st->depth_slope;
        rast.offset_clamp = st->depth_bias_clamp;
    }
    cso_set_rasterizer(cso, &rast);

    struct pipe_depth_stencil_alpha_state dsa;
    memset(&dsa, 0, sizeof(dsa));
    const bool has_depth = pass->desc.depth.pixel_format != 0u;
    const bool has_stencil = pass->desc.stencil.pixel_format != 0u;
    dsa.depth_enabled = has_depth && (st->depth_write || st->depth_compare != 7u);
    dsa.depth_writemask = has_depth && st->depth_write ? 1u : 0u;
    dsa.depth_func = mali_mtl_compare(st->depth_compare);
    dsa.depth_bounds_test = (has_depth && st->depth_bounds) ? 1u : 0u;
    dsa.depth_bounds_min = st->depth_bounds_min;
    dsa.depth_bounds_max = st->depth_bounds_max;
    if (has_stencil && st->stencil_enabled) {
        dsa.stencil[0].enabled = 1u;
        dsa.stencil[0].func = mali_mtl_compare(st->stencil_front.compare);
        dsa.stencil[0].fail_op = mali_mtl_stencil_op(st->stencil_front.fail);
        dsa.stencil[0].zfail_op = mali_mtl_stencil_op(st->stencil_front.depth_fail);
        dsa.stencil[0].zpass_op = mali_mtl_stencil_op(st->stencil_front.pass);
        dsa.stencil[0].valuemask = st->stencil_front.read_mask;
        dsa.stencil[0].writemask = st->stencil_front.write_mask;
        dsa.stencil[1].enabled = 1u;
        dsa.stencil[1].func = mali_mtl_compare(st->stencil_back.compare);
        dsa.stencil[1].fail_op = mali_mtl_stencil_op(st->stencil_back.fail);
        dsa.stencil[1].zfail_op = mali_mtl_stencil_op(st->stencil_back.depth_fail);
        dsa.stencil[1].zpass_op = mali_mtl_stencil_op(st->stencil_back.pass);
        dsa.stencil[1].valuemask = st->stencil_back.read_mask;
        dsa.stencil[1].writemask = st->stencil_back.write_mask;
    }
    cso_set_depth_stencil_alpha(cso, &dsa);
    if (has_stencil && st->stencil_enabled) {
        struct pipe_stencil_ref sr = {
            .ref_value = {(uint8_t)st->stencil_ref_front, (uint8_t)st->stencil_ref_back}};
        cso_set_stencil_ref(cso, sr);
    }

    struct pipe_viewport_state vp;
    memset(&vp, 0, sizeof(vp));
    const double vpw = st->viewport[2] > 0.0 ? st->viewport[2] : (double)pass->desc.width;
    const double vph = st->viewport[3] > 0.0 ? st->viewport[3] : (double)pass->desc.height;
    const double znear = st->viewport[4];
    const double zfar = (st->viewport[5] != 0.0 || st->viewport[4] != 0.0) ? st->viewport[5] : 1.0;
    vp.scale[0] = (float)(vpw * 0.5);
    vp.translate[0] = (float)(st->viewport[0] + vpw * 0.5);
    vp.scale[1] = (float)(-vph * 0.5);
    vp.translate[1] = (float)(st->viewport[1] + vph * 0.5);
    vp.scale[2] = (float)(zfar - znear);
    vp.translate[2] = (float)znear;
    cso_set_viewport(cso, &vp);

    if (st->has_scissor) {
        const uint64_t x0 = st->scissor[0] < pass->desc.width ? st->scissor[0] : pass->desc.width;
        const uint64_t y0 = st->scissor[1] < pass->desc.height ? st->scissor[1] : pass->desc.height;
        const uint64_t x1_raw = (uint64_t)st->scissor[0] + st->scissor[2];
        const uint64_t y1_raw = (uint64_t)st->scissor[1] + st->scissor[3];
        struct pipe_scissor_state sc = {
            .minx = (unsigned)x0,
            .miny = (unsigned)y0,
            .maxx = (unsigned)(x1_raw < pass->desc.width ? x1_raw : pass->desc.width),
            .maxy = (unsigned)(y1_raw < pass->desc.height ? y1_raw : pass->desc.height),
        };
        pipe->set_scissor_states(pipe, 0, 1, &sc);
    }

    struct cso_velems_state velems;
    memset(&velems, 0, sizeof(velems));
    struct pipe_vertex_buffer vbufs[MFRP_MAX_ATTRS];
    memset(vbufs, 0, sizeof(vbufs));
    uint8_t mbuf_to_vb[MFCS_MAX_BUFFERS];
    memset(mbuf_to_vb, 0xFF, sizeof(mbuf_to_vb));
    unsigned vb_count = 0u;
    struct pipe_resource *vb_refs[MFRP_MAX_ATTRS] = {0};
    unsigned vb_ref_count = 0u;

    if (p->desc.has_vertex_desc && p->vs_map.vs_attr_mask) {
        for (unsigned loc = 0u; loc < MFRP_MAX_ATTRS; ++loc) {
            if (!(p->vs_map.vs_attr_mask & (1u << loc))) continue;
            const struct mfrp_vertex_attr *a = &p->desc.attr[loc];
            enum pipe_format vf = mali_mtl_vertex_format(a->format);
            if (vf == PIPE_FORMAT_NONE || a->buffer >= MFCS_MAX_BUFFERS || a->offset > UINT16_MAX) {
                if (err && err_size)
                    snprintf(err, err_size, "unsupported vertex attr %u fmt=%u", loc, a->format);
                goto fail_vb;
            }
            uint8_t vbi = mbuf_to_vb[a->buffer];
            if (vbi == 0xFFu) {
                if (vb_count >= MFRP_MAX_ATTRS) {
                    if (err && err_size) snprintf(err, err_size, "too many distinct vertex buffers");
                    goto fail_vb;
                }
                vbi = (uint8_t)vb_count++;
                mbuf_to_vb[a->buffer] = vbi;
                const struct mfcs_buffer *mb = &st->vs.buffers[a->buffer];
                if (mb->bytes && mb->bytes_len) {
                    struct pipe_resource *up = NULL;
                    unsigned off = 0u;
                    u_upload_data_ref(pipe->stream_uploader, 0, mb->bytes_len, 16, mb->bytes, &off, &up);
                    if (!up) goto fail_vb;
                    vbufs[vbi].buffer.resource = up;
                    vbufs[vbi].buffer_offset = off;
                    vb_refs[vb_ref_count++] = up;
                } else if (mb->handle) {
                    uint64_t need = (uint64_t)mb->offset + (mb->size ? mb->size : 4096u);
                    struct pipe_resource *res = mali_wrap_buffer(ctx, mb->handle, need, true);
                    if (!res) goto fail_vb;
                    vbufs[vbi].buffer.resource = res;
                    vbufs[vbi].buffer_offset = mb->offset;
                    vb_refs[vb_ref_count++] = res;
                } else {
                    if (err && err_size) snprintf(err, err_size, "missing vertex buffer %u", a->buffer);
                    goto fail_vb;
                }
            }
            const struct mfrp_vertex_layout *lay = &p->desc.layout[a->buffer];
            uint32_t stride =
                (lay->stride == MFRP_STRIDE_DYNAMIC) ? st->vs.buffers[a->buffer].attr_stride : lay->stride;
            if (lay->step_function == 0u) stride = 0u;
            const struct mfcs_buffer *buf = &st->vs.buffers[a->buffer];
            const uint32_t available = buf->bytes ? buf->bytes_len : buf->size;
            uint64_t last = 0;
            if (lay->step_function == 1u && !dr->indexed && dr->vertex_count)
                last = (uint64_t)dr->vertex_start + dr->vertex_count - 1u;
            if (lay->step_function == 2u) {
                const uint32_t rate = lay->step_rate ? lay->step_rate : 1u;
                last = (uint64_t)dr->base_instance + (dr->instance_count - 1u) / rate;
            }
            const uint32_t first_end = a->offset + util_format_get_blocksize(vf);
            if (lay->step_function > 2u || stride > UINT16_MAX || last > UINT32_MAX ||
                (available && first_end + last * stride > available)) {
                if (err && err_size) snprintf(err, err_size, "invalid vertex range for attribute %u", loc);
                goto fail_vb;
            }
            struct pipe_vertex_element *ve = &velems.velems[velems.count++];
            ve->src_offset = (uint16_t)a->offset;
            ve->vertex_buffer_index = vbi;
            ve->src_format = (uint8_t)vf;
            ve->src_stride = stride;
            ve->instance_divisor = (lay->step_function == 2u) ? (lay->step_rate ? lay->step_rate : 1u) : 0u;
        }
    }
    cso_set_vertex_buffers_and_elements(cso, &velems, vb_count, false, vbufs);

    struct mali_stage_bound vs_bound, fs_bound;
    memset(&vs_bound, 0, sizeof(vs_bound));
    memset(&fs_bound, 0, sizeof(fs_bound));
    if (!mali_bind_stage_resources(ctx, MESA_SHADER_VERTEX, &p->vs_map, &p->vs_info, st->vs.buffers,
                                   st->vs.textures, st->vs.samplers, NULL, 0u, &vs_bound, err, err_size)) {
        goto fail_bind;
    }
    if (p->fs_cso &&
        !mali_bind_stage_resources(ctx, MESA_SHADER_FRAGMENT, &p->fs_map, &p->fs_info, st->fs.buffers,
                                   st->fs.textures, st->fs.samplers, NULL, 0u, &fs_bound, err, err_size)) {
        goto fail_bind;
    }

    struct pipe_draw_info dinfo;
    memset(&dinfo, 0, sizeof(dinfo));
    dinfo.mode = mali_mtl_primitive(dr->primitive);
    dinfo.start_instance = dr->base_instance;
    dinfo.instance_count = dr->instance_count;

    struct pipe_draw_start_count_bias dscb = {
        .start = dr->vertex_start,
        .count = dr->vertex_count,
        .index_bias = dr->base_vertex,
    };
    struct pipe_resource *ib_res = NULL;
    if (dr->indexed) {
        const uint32_t isz = (dr->index_type == 1u) ? 4u : 2u;
        dinfo.index_size = (uint16_t)isz;
        dinfo.primitive_restart = (dr->primitive == 2u || dr->primitive == 4u);
        dinfo.restart_index = (isz == 4u) ? 0xFFFFFFFFu : 0xFFFFu;
        if (dr->index.bytes && dr->index.bytes_len) {
            unsigned off = 0u;
            u_upload_data_ref(pipe->stream_uploader, 0, dr->index.bytes_len, 4, dr->index.bytes, &off,
                              &ib_res);
            if (!ib_res) goto fail_bind;
            dinfo.index.resource = ib_res;
            dscb.start = off / isz + dr->vertex_start;
        } else if (dr->index.handle) {
            if ((dr->index.offset % isz) != 0u) {
                if (err && err_size)
                    snprintf(err, err_size, "misaligned index buffer offset %u", dr->index.offset);
                goto fail_bind;
            }
            uint64_t need =
                (uint64_t)dr->index.offset + ((uint64_t)dr->vertex_start + (uint64_t)dr->vertex_count) * isz;
            ib_res = mali_wrap_buffer(ctx, dr->index.handle, need, true);
            if (!ib_res) {
                if (err && err_size) snprintf(err, err_size, "index buffer import failed");
                goto fail_bind;
            }
            dinfo.index.resource = ib_res;
            dscb.start = dr->index.offset / isz + dr->vertex_start;
        } else {
            if (err && err_size) snprintf(err, err_size, "indexed draw without index buffer");
            goto fail_bind;
        }
    }

    cso->draw_vbo(pipe, &dinfo, 0, NULL, &dscb, 1);

    pipe_resource_reference(&ib_res, NULL);
    mali_unbind_stage_resources(ctx, MESA_SHADER_VERTEX, &vs_bound);
    if (p->fs_cso) mali_unbind_stage_resources(ctx, MESA_SHADER_FRAGMENT, &fs_bound);
    cso_set_vertex_shader_handle(cso, NULL);
    cso_set_fragment_shader_handle(cso, NULL);
    pipe->set_vertex_buffers(pipe, 0, NULL);
    for (unsigned i = 0u; i < vb_ref_count; ++i)
        pipe_resource_reference(&vb_refs[i], NULL);
    return true;

fail_bind:
    mali_unbind_stage_resources(ctx, MESA_SHADER_VERTEX, &vs_bound);
    mali_unbind_stage_resources(ctx, MESA_SHADER_FRAGMENT, &fs_bound);
fail_vb:
    cso_set_vertex_shader_handle(cso, NULL);
    cso_set_fragment_shader_handle(cso, NULL);
    pipe->set_vertex_buffers(pipe, 0, NULL);
    for (unsigned i = 0u; i < vb_ref_count; ++i)
        pipe_resource_reference(&vb_refs[i], NULL);
    return false;
}

/* Everything the pass uses, so that mali_queue_admit() knows what to wait for before the first draw. */
void mali_batch_prepare(struct mfrp_pass *pass) {
    pass->defer_translation = true;
}

static bool note_uses(struct mfrp_pass *pass, char *err, size_t err_size) {
    struct mali_sync_set *s = &pass->job.sync;
    const struct mfrp_pass_desc *d = &pass->desc;
    for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i) {
        struct mfrp_attachment color = d->color[i];
        if (!color.pixel_format) continue;
        // Output tracking can supply the IOSurface identity after pass creation.
        if (!color.alias && pass->has_output && color.handle == pass->output.handle)
            color.alias = pass->output.sid;
        mali_sync_add_attachment(s, &color, d->layers, color.load == 1u, color.store, color.no_post_sync);
    }
    const bool stencil = d->stencil.pixel_format != 0u;
    const struct mfrp_attachment *za = d->depth.pixel_format ? &d->depth : stencil ? &d->stencil : NULL;
    if (za)
        mali_sync_add_attachment(s, za, d->layers, za->load == 1u || (stencil && d->stencil.load == 1u),
                                 za->store || (stencil && d->stencil.store),
                                 za->no_post_sync && (!stencil || d->stencil.no_post_sync));
    pass->job.staged_attachment = s->staged_bytes != 0;
    if (pass->has_output) mali_sync_add_write_sid(s, pass->output.sid);

    for (unsigned i = 0u; i < pass->item_count; ++i) {
        const struct mali_rec_item *it = &pass->items[i];
        if (it->kind != MALI_REC_DRAW) continue;
        struct mfrp_pipeline *p = it->st.pipeline;
        if (pass->defer_translation) mali_pipeline_translate_nir(p);
        if (p->state < 0) {
            if (err && err_size) snprintf(err, err_size, "%s", p->err);
            return false;
        }
        for (unsigned a = 0u; p->desc.has_vertex_desc && a < MFRP_MAX_ATTRS; ++a)
            if ((p->vs_map.vs_attr_mask & (1u << a)) && p->desc.attr[a].buffer < MFCS_MAX_BUFFERS)
                mali_sync_add_buffer(s, &it->st.vs.buffers[p->desc.attr[a].buffer], false);
        if (it->dr.indexed) mali_sync_add_buffer(s, &it->dr.index, false);
        mali_sync_add_stage(s, &p->vs_map, it->st.vs.buffers, it->st.vs.textures);
        mali_sync_add_stage(s, &p->fs_map, it->st.fs.buffers, it->st.fs.textures);
    }
    pass->job.arena_bytes = pass->arena_cap + sizeof(*pass) + pass->item_cap * sizeof(*pass->items);
    return true;
}

static void mark_output(const struct mfrp_pass *pass, bool ok) {
    const struct mfrp_output *o = &pass->output;
    if (pass->has_output)
        o->mark(o->sid, o->width, o->height, 0u, 0u, ok ? o->width : 0u, ok ? o->height : 0u);
}

static void pass_drop(struct mfrp_pass *pass) {
    mark_output(pass, false);
    pass_free(pass);
}

static void queued_pass_done(void *owner, bool ok) {
    mark_output(owner, ok);
}

static void queued_pass_release(void *owner) {
    pass_free(owner);
}

static bool mali_batch_replay(struct mfrp_pass *, char *, size_t);
static int execute_pass(struct mfrp_pass *, uint64_t *, char *, size_t, bool);

void mali_batch_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket) {
    if (pass && ticket) {
        pass->batch = true;
        pass->ticket = ticket;
    }
}

struct sync_pass {
    struct mfrp_pass *pass;
    uint64_t *gpu_us;
    char *err;
    size_t size;
};

static int replay_sync(void *arg) {
    struct sync_pass *s = arg;
    struct mfrp_pass *pass = s->pass;
    s->pass = NULL;
    if (!mali_queue_admit(mali_ctx_get(), &pass->job)) {
        if (s->err && s->size) snprintf(s->err, s->size, "Mali pass synchronization failed");
        pass_drop(pass);
        return 0;
    }
    return execute_pass(pass, s->gpu_us, s->err, s->size, false);
}

int mfrp_pass_end_mip(struct mfrp_pass *pass, const struct mfcs_texture *root, uint64_t next_gen,
                      uint64_t *gpu_us, char *err, size_t err_size) {
    (void)root, (void)next_gen;
    if (gpu_us) *gpu_us = 0u;
    if (!pass) return 0;

    const struct mfrp_attachment *za = pass->desc.depth.pixel_format
                                           ? &pass->desc.depth
                                           : (pass->desc.stencil.pixel_format ? &pass->desc.stencil : NULL);
    const struct mfrp_attachment *stencil = &pass->desc.stencil;
    const bool stencil_active = stencil->pixel_format != 0;
    const bool separate =
        stencil_active && (za->handle != stencil->handle || za->pixel_format != stencil->pixel_format ||
                           za->offset != stencil->offset || za->pitch != stencil->pitch);
    const bool invalid_zs = (za && !za->handle) || separate;
    if (invalid_zs || !note_uses(pass, err, err_size)) {
        if (invalid_zs && err && err_size)
            snprintf(err, err_size, "missing or separate depth/stencil storage");
        if (pass->ticket) __atomic_store_n(&pass->ticket->failed, 1u, __ATOMIC_RELEASE);
        pass_drop(pass);
        return 0;
    }
    pass->job.owner = pass;
    pass->job.replay = mali_batch_replay;
    pass->job.done = queued_pass_done;
    pass->job.release = queued_pass_release;
    if (!pass->has_queries && pass->desc.samples <= 1u && pass->ticket && mali_queue_async() &&
        mali_batch_record(&pass->job, pass->ticket, pass->batch))
        return 1;
    mali_batch_drain();
    struct sync_pass s = {pass, gpu_us, err, err_size};
    struct mfrp_ticket *ticket = pass->ticket;
    const int result = mali_gpu_call(replay_sync, &s);
    if (!result && ticket) __atomic_store_n(&ticket->failed, 1u, __ATOMIC_RELEASE);
    if (s.pass) pass_drop(s.pass);
    return result;
}

/* A query starts from 0 each time, so an entry that is taken up again needs one more. */
struct count {
    struct pipe_query *query;
    uint32_t entry;
};

static unsigned count_changes(const struct mfrp_pass *pass) {
    unsigned n = 0u;
    uint32_t entry = MFRP_NOT_COUNTED;
    for (unsigned i = 0u; i < pass->item_count; ++i) {
        if (pass->items[i].kind == MALI_REC_BARRIER) continue;
        n += pass->items[i].query_entry != entry;
        entry = pass->items[i].query_entry;
    }
    return n;
}

static bool mali_batch_replay(struct mfrp_pass *pass, char *err, size_t err_size) {
    return execute_pass(pass, NULL, err, err_size, true);
}

static int execute_pass(struct mfrp_pass *pass, uint64_t *gpu_us, char *err, size_t err_size, bool batch) {
    struct mali_ctx *ctx = mali_ctx_get();
    const struct mfrp_attachment *stencil = &pass->desc.stencil;
    const bool stencil_active = stencil->pixel_format != 0;
    const struct mfrp_attachment *za = pass->desc.depth.pixel_format ? &pass->desc.depth
                                       : stencil_active              ? stencil
                                                                     : NULL;
    const bool zs_load = (za && za->load == 1u) || (stencil_active && stencil->load == 1u);
    const bool zs_store = (za && za->store) || (stencil_active && stencil->store);
    const uint64_t t0 = mali_now_us();
    struct pipe_context *pipe = ctx->pipe;
    struct pipe_framebuffer_state fb;
    memset(&fb, 0, sizeof(fb));
    fb.width = pass->desc.width;
    fb.height = pass->desc.height;
    fb.layers = pass->desc.layers > 1u ? (uint16_t)pass->desc.layers : 0u;
    fb.samples = pass->desc.samples > 1u ? (uint8_t)pass->desc.samples : 1u;

    struct pipe_resource *color_res[MFRP_MAX_RTS] = {0};
    bool color_zc[MFRP_MAX_RTS] = {0};
    struct pipe_resource *zs_res = NULL;
    bool zs_zc = false;

    for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i) {
        const struct mfrp_attachment *ca = &pass->desc.color[i];
        if (!ca->pixel_format) continue;
        color_res[i] = mali_wrap_attachment(ctx, ca, pass->desc.samples, pass->desc.layers, &color_zc[i]);
        if (!color_res[i] || (batch && !color_zc[i])) {
            if (err && err_size)
                snprintf(err, err_size, "color attachment %u pf=%u unsupported", i, ca->pixel_format);
            goto fail;
        }
        fb.cbufs[i].texture = color_res[i];
        fb.cbufs[i].format = color_res[i]->format;
        fb.cbufs[i].level = 0u;
        fb.cbufs[i].first_layer = 0u;
        fb.cbufs[i].last_layer = (pass->desc.layers > 1u) ? (uint16_t)(pass->desc.layers - 1u) : 0u;
        fb.nr_cbufs = (uint8_t)(i + 1u);
    }

    if (za) {
        zs_res = mali_wrap_attachment(ctx, za, pass->desc.samples, pass->desc.layers, &zs_zc);
        if (!zs_res || (batch && !zs_zc)) {
            if (err && err_size) snprintf(err, err_size, "depth/stencil pf=%u unsupported", za->pixel_format);
            goto fail;
        }
        fb.zsbuf.texture = zs_res;
        fb.zsbuf.format = zs_res->format;
        fb.zsbuf.last_layer = (pass->desc.layers > 1u) ? (uint16_t)(pass->desc.layers - 1u) : 0u;
    }

    for (unsigned i = 0; i < fb.nr_cbufs; ++i) {
        const struct mfrp_attachment *ca = &pass->desc.color[i];
        if (color_res[i] && ca->load == 1u && !color_zc[i] &&
            !mali_upload_fallback_att(ctx, color_res[i], ca, pass->desc.layers))
            goto fail;
    }
    if (zs_load && !zs_zc && !mali_upload_fallback_att(ctx, zs_res, za, pass->desc.layers)) goto fail;

    cso_set_framebuffer(ctx->cso, &fb);
    cso_set_sample_mask(ctx->cso, ~0u);

    for (unsigned i = 0u; i < fb.nr_cbufs; ++i) {
        const struct mfrp_attachment *ca = &pass->desc.color[i];
        if (!color_res[i]) continue;
        if (ca->load == 2u) {
            union pipe_color_union col;
            for (unsigned k = 0; k < 4; ++k) {
                const double x = ca->clear[k];
                if (util_format_is_pure_uint(color_res[i]->format))
                    col.ui[k] = !(x > 0) ? 0 : x >= UINT32_MAX ? UINT32_MAX : (uint32_t)x;
                else if (util_format_is_pure_sint(color_res[i]->format))
                    col.i[k] = x != x           ? 0
                               : x <= INT32_MIN ? INT32_MIN
                               : x >= INT32_MAX ? INT32_MAX
                                                : (int32_t)x;
                else
                    col.f[k] = (float)x;
            }
            pipe->clear(pipe, PIPE_CLEAR_COLOR0 << i, 0xFFFFFFFFu, 0xFFu, NULL, &col, 0.0, 0);
        } else if (ca->load == 0u && pipe->invalidate_resource) {
            pipe->invalidate_resource(pipe, color_res[i]);
        }
    }
    unsigned zs_clear_mask = 0u;
    if (pass->desc.depth.pixel_format && pass->desc.depth.load == 2u) zs_clear_mask |= PIPE_CLEAR_DEPTH;
    if (pass->desc.stencil.pixel_format && pass->desc.stencil.load == 2u) zs_clear_mask |= PIPE_CLEAR_STENCIL;
    if (zs_clear_mask && zs_res) {
        union pipe_color_union zero = {0};
        pipe->clear(pipe, zs_clear_mask, 0u, 0xFFu, NULL, &zero, pass->desc.depth.clear[0],
                    (unsigned)pass->desc.stencil.clear[1]);
    } else if (zs_res && !zs_load && pipe->invalidate_resource) {
        pipe->invalidate_resource(pipe, zs_res);
    }

    struct count *counts = NULL;
    unsigned count_n = 0u;
    const uint32_t qcount = pass->has_queries ? pass->max_query_entry : 0u;
    if (qcount && qcount <= pass->counts_n && pass->counts_out)
        counts = calloc(count_changes(pass) + 1u, sizeof(*counts));
    struct pipe_query *active = NULL;
    uint32_t entry = MFRP_NOT_COUNTED;

    bool ok = !qcount || counts;
    if (!ok && err && err_size) snprintf(err, err_size, "missing occlusion result storage");
    for (unsigned i = 0u; i < pass->item_count && ok; ++i) {
        struct mali_rec_item *it = &pass->items[i];
        if (it->kind == MALI_REC_BARRIER) {
            if (pipe->texture_barrier) pipe->texture_barrier(pipe, PIPE_TEXTURE_BARRIER_FRAMEBUFFER);
            if (pipe->memory_barrier) pipe->memory_barrier(pipe, PIPE_BARRIER_ALL);
            continue;
        }
        if (counts && it->query_entry != entry) {
            if (active && !pipe->end_query(pipe, active)) ok = false;
            active = NULL;
            entry = it->query_entry;
            if (ok && entry != MFRP_NOT_COUNTED) {
                struct pipe_query *q = pipe->create_query(pipe, PIPE_QUERY_OCCLUSION_COUNTER, 0);
                counts[count_n++] = (struct count){q, entry};
                if (q && pipe->begin_query(pipe, q))
                    active = q;
                else
                    ok = false;
            }
            if (!ok) break;
        }
        ok = replay_draw_locked(ctx, pass, it, err, err_size);
    }
    if (active) ok &= pipe->end_query(pipe, active);

    if (batch && ok) mark_output(pass, true);
    if (!batch) mali_queue_submit(ctx, &pass->job, NULL);
    struct pipe_framebuffer_state empty_fb;
    memset(&empty_fb, 0, sizeof(empty_fb));
    cso_set_framebuffer(ctx->cso, &empty_fb);
    ctx->mfrp_us += mali_now_us() - t0;
    ctx->mfrp_passes++;
    if (batch) {
        for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i)
            pipe_resource_reference(&color_res[i], NULL);
        pipe_resource_reference(&zs_res, NULL);
        return ok;
    }
    mali_ctx_unlock(ctx);

    const uint64_t t1 = mali_now_us();
    if (!mali_queue_wait(ctx, &pass->job)) {
        ok = false;
        if (err && err_size) snprintf(err, err_size, "Mali render pass GPU execution failed");
    }
    mali_ctx_lock(ctx);

    if (ok && counts) {
        memset(pass->counts_out, 0, pass->counts_n * sizeof(*pass->counts_out));
        for (unsigned i = 0u; i < count_n && ok; ++i) {
            union pipe_query_result qr = {0};
            ok = pipe->get_query_result(pipe, counts[i].query, false, &qr);
            if (ok) pass->counts_out[counts[i].entry] += qr.u64;
        }
    }
    for (unsigned i = 0u; i < count_n; ++i)
        if (counts[i].query) pipe->destroy_query(pipe, counts[i].query);
    free(counts);

    if (ok) {
        for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i) {
            const struct mfrp_attachment *ca = &pass->desc.color[i];
            if (color_res[i] && ca->store && !color_zc[i])
                ok &= mali_readback_fallback_att(ctx, color_res[i], ca, pass->desc.layers);
        }
        if (zs_res && zs_store && !zs_zc)
            ok &= mali_readback_fallback_att(ctx, zs_res, za, pass->desc.layers);
    }

    for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i)
        pipe_resource_reference(&color_res[i], NULL);
    pipe_resource_reference(&zs_res, NULL);
    ctx->mfrp_us += mali_now_us() - t1;
    mali_ctx_unlock(ctx);
    ok &= mali_queue_finish(ctx, &pass->job);
    if (gpu_us) *gpu_us = mali_now_us() - t0;
    mark_output(pass, ok);
    pass_free(pass);
    return ok ? 1 : 0;

fail:
    if (!batch) mali_queue_cancel(ctx, &pass->job);
    for (unsigned i = 0u; i < MFRP_MAX_RTS; ++i)
        pipe_resource_reference(&color_res[i], NULL);
    pipe_resource_reference(&zs_res, NULL);
    if (!batch) {
        mali_ctx_unlock(ctx);
        pass_drop(pass);
    }
    return 0;
}

int mfrp_pass_end(struct mfrp_pass *pass, uint64_t *gpu_us, char *err, size_t err_size) {
    return mfrp_pass_end_mip(pass, NULL, 0u, gpu_us, err, err_size);
}

void mfrp_enqueue(struct mfrp_pass *pass, struct mfrp_ticket *ticket) {
    if (pass) pass->ticket = ticket;
}
void mfrp_pass_note_range(struct mfrp_pass *pass, uint32_t handle, uint64_t lo, uint64_t hi) {
    if (pass) mali_sync_note_range(&pass->job.sync, handle, lo, hi);
}
