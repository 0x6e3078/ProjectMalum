/* Random compositor frames for checking the ways mfws merges jobs (airfold, offreorder, copystore,
 * bigbatch): draws on a display-sized picture and on small offscreen targets that sample each other,
 * clears, passes of another engine (mf_job, folded with mfws_fold), scanout copies, kernels that write
 * a target between draws, copies of what is under a window's corners (tilesnap). The same seed gives the same operations whatever is merged.
 * The scanout copy follows WindowServer's rule: what is converted is what the plug-in's own damage record
 * (compositor/stage_damage.inc) says was written since the last time. A job copies whole tiles, the ones its draws
 * touch included, so only under that rule is the copy the same, and equal to the picture, however jobs are cut.
 * tests/pi/gpu_cost.c compares the pixels on the Pi, tests/graphics/test_merge.c the order offline. */
#ifndef MERGE_SEQUENCE_H
#define MERGE_SEQUENCE_H

#include <math.h>
#include <os/lock.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "mfv3d.h"
#include "mfws.h"
#include "../../drivers/v3d71/metal/compositor/stage_damage.inc"

extern int mfws_force_merge, mfws_force_bin_window;

enum { MS_MAIN, MS_OFF1, MS_OFF2, MS_OFF3, MS_TWIN, MS_TARGETS, MS_TEX = MS_TARGETS, MS_MASK, MS_SURFACES };
enum { MS_SEPARATE, MS_ALL, MS_AIRFOLD, MS_OFFREORDER, MS_COPYSTORE, MS_BIGBATCH, MS_AIRWIN, MS_MODES };
#define MS_MAX_OPS 1024
#define MS_MAX_PASSES 8

struct ms_scene {
    uint32_t held; /* the take of the damage record that MS_TWIN holds */
    struct mf_device *dev;
    uint32_t conn;
    struct mf_bo *bo[MS_SURFACES];
    struct mfws_surface s[MS_SURFACES];
    struct mf_render_pipeline pipe[2]; /* 0: uv as colour, 1: a texture */
    struct mf_bo *verts;
    struct mf_job_pool pool[MS_MAX_PASSES];
    struct mf_bo *copy[MS_MAX_PASSES]; /* tiled copies the passes sample */
    struct ms_pass {
        struct mf_job job;
        uint64_t fold;
    } pass[MS_MAX_PASSES];
    unsigned npass;
    uint32_t seed;
    /* what was asked for, in order, with the clip window each draw gets (dst -1: nothing to draw) */
    struct ms_op {
        int dst, reads[2], x0, y0, x1, y1;
        struct mf_rect in; /* the pixels whose centre it covers */
        bool clear;        /* of all of dst */
        struct mf_rect from[4]; /* parts of the picture it copies pixel by pixel */
        int nfrom;
        float colour[4];
    } op[MS_MAX_OPS];
    unsigned nop;
    unsigned before; /* during a pass's texture copy: the first of its own draws */
    unsigned folded, unfolded, onepass, declined, failed;
    uint32_t sid;     /* the picture in the damage record */
    bool lose_damage; /* for a control: the passes do not report what they drew */
    bool whole;       /* the frame ended with a conversion: the copy equals the picture */
    /* a kernel stand-in: writes the surface with the CPU */
    void (*wrote)(struct ms_scene *sc, int surface);
    void (*sync)(struct ms_scene *sc, struct mf_bo *bo);
    void (*step)(struct ms_scene *sc);
    bool (*submit)(struct ms_scene *sc, const struct mf_submit_cl *sub); /* a pass that was not folded */
};

static uint32_t ms_rnd(struct ms_scene *sc, uint32_t n) {
    sc->seed = sc->seed * 1664525u + 1013904223u;
    return (sc->seed >> 8) % n;
}

static struct nir_shader *ms_vs(struct mf_device *dev) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, mf_nir_options(dev), "merge_vs");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "pos_uv");
    in->data.location = VERT_ATTRIB_GENERIC0;
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "position");
    pos->data.location = VARYING_SLOT_POS;
    nir_variable *uv = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec_type(2), "uv");
    uv->data.location = VARYING_SLOT_VAR0;
    nir_def *v = nir_load_var(&b, in);
    nir_store_var(&b, pos,
                  nir_vec4(&b, nir_channel(&b, v, 0), nir_channel(&b, v, 1), nir_imm_float(&b, 0.0f),
                           nir_imm_float(&b, 1.0f)),
                  0xf);
    nir_store_var(&b, uv, nir_channels(&b, v, 0xc), 0x3);
    return b.shader;
}

static struct nir_shader *ms_fs(struct mf_device *dev, bool texture) {
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, mf_nir_options(dev), "merge_fs");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec_type(2), "uv");
    in->data.location = VARYING_SLOT_VAR0;
    in->data.interpolation = INTERP_MODE_SMOOTH;
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "color");
    out->data.location = FRAG_RESULT_DATA0;
    nir_def *uv = nir_load_var(&b, in), *c;
    if (texture) {
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->op = nir_texop_tex;
        tex->dest_type = nir_type_float32;
        tex->coord_components = 2;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        c = nir_fmul_imm(&b, &tex->def, 0.5);
    } else {
        c = nir_vec4(&b, nir_fmul_imm(&b, nir_channel(&b, uv, 0), 0.5),
                     nir_fmul_imm(&b, nir_channel(&b, uv, 1), 0.5), nir_imm_float(&b, 0.25f),
                     nir_imm_float(&b, 0.5f));
    }
    nir_store_var(&b, out, c, 0xf);
    return b.shader;
}

static bool ms_init(struct ms_scene *sc, struct mf_device *dev, uint32_t conn) {
    static const struct {
        uint16_t w, h;
        uint8_t fmt, bpp;
    } k[MS_SURFACES] = {{1920, 1080, MFWS_FMT_RGBA16F, 8}, {320, 200, MFWS_FMT_RGBA16F, 8},
                        {200, 160, MFWS_FMT_BGRA8, 4},     {128, 64, MFWS_FMT_RGBA16F, 8},
                        {1920, 1080, MFWS_FMT_BGRA8, 4},   {256, 256, MFWS_FMT_BGRA8, 4},
                        {256, 256, MFWS_FMT_R8, 1}};
    static uint32_t scenes;
    memset(sc, 0, sizeof(*sc));
    sc->sid = ++scenes;
    sc->dev = dev;
    sc->conn = conn;
    for (int i = 0; i < MS_SURFACES; i++) {
        const uint32_t pitch = (uint32_t)k[i].w * k[i].bpp;
        if (!(sc->bo[i] = mf_bo_create(dev, pitch * k[i].h, "merge_surface"))) return false;
        sc->s[i] = (struct mfws_surface){.handle = sc->bo[i]->handle,
                                         .va = sc->bo[i]->offset,
                                         .width = k[i].w,
                                         .height = k[i].h,
                                         .pitch = pitch,
                                         .len = pitch * k[i].h,
                                         .bpp = k[i].bpp,
                                         .fmt = k[i].fmt,
                                         .gpu_clean = 1,
                                         .no_post_sync = 1,
                                         .normalized = 1};
    }
    sc->verts = mf_bo_create(dev, MS_MAX_OPS * 4 * 6 * 4, "merge_vertices");
    for (int i = 0; i < MS_MAX_PASSES; i++)
        if (!(sc->copy[i] = mf_bo_create(dev, mf_surface_uif_size_fmt(320, 200, MF_FORMAT_RGBA16F), "copy")))
            return false;
    const uint8_t comps[1] = {4};
    const enum mf_format fmt[1] = {MF_FORMAT_RGBA16F};
    for (int i = 0; i < 2; i++)
        if (!mf_pipeline_compile_targets(dev, ms_vs(dev), ms_fs(dev, i), 1, comps, fmt, 1, 0, &sc->pipe[i],
                                         NULL))
            return false;
    return sc->verts != NULL;
}

static unsigned ms_tag(struct ms_scene *sc, int dst, int r0, int r1) {
    if (sc->nop == MS_MAX_OPS) abort();
    sc->op[sc->nop] = (struct ms_op){.dst = dst, .reads = {r0, r1}};
    return sc->nop++;
}

static void ms_corners(struct mfws_vertex v[6], float x0, float y0, float w, float h, const float c[4]) {
    const float X[6] = {x0, x0 + w, x0, x0 + w, x0 + w, x0}, Y[6] = {y0, y0, y0 + h, y0, y0 + h, y0 + h};
    for (int i = 0; i < 6; i++) {
        const float u = (X[i] - x0) / w, q = (Y[i] - y0) / h;
        v[i] = (struct mfws_vertex){X[i], Y[i], u, q, u, q, c[0], c[1], c[2], c[3]};
    }
}

/* one draw through mfws */
static void ms_draw(struct ms_scene *sc, int dst, int tex, int mask, int blend, bool small) {
    const struct mfws_surface *t = &sc->s[dst];
    struct ms_op *op = &sc->op[ms_tag(sc, dst, tex, mask)];
    float x0 = 40 + ms_rnd(sc, t->width) + ms_rnd(sc, 16) / 16.0f,
          y0 = 40 + ms_rnd(sc, t->height) + ms_rnd(sc, 16) / 16.0f;
    float w = 2.0f + ms_rnd(sc, small ? 20 : 500) + ms_rnd(sc, 16) / 16.0f,
          h = 2.0f + ms_rnd(sc, small ? 20 : 300) + ms_rnd(sc, 16) / 16.0f;
    if (dst != MS_MAIN) x0 -= 60, y0 -= 60;
    struct mfws_vertex v[6];
    static const float colour[4] = {0.25f, 0.375f, 0.5f, 0.75f};
    ms_corners(v, x0, y0, w, h, colour);
    struct mfws_draw d;
    memset(&d, 0, sizeof(d));
    d.dst = *t;
    d.op = mask >= 0 ? MFWS_OP_MUA : tex >= 0 ? MFWS_OP_IMG : MFWS_OP_COLOR;
    d.blend = blend;
    d.write_mask = 15;
    d.clip_x0 = (int)ms_rnd(sc, 2) * (int)(x0 + w / 4);
    d.clip_y0 = (int)ms_rnd(sc, 2) * (int)(y0 + h / 4);
    d.clip_x1 = (int)t->width;
    d.clip_y1 = (int)t->height;
    if (d.clip_x0 < 0) d.clip_x0 = 0;
    if (d.clip_y0 < 0) d.clip_y0 = 0;
    /* mfws clips a draw to its corners, a pixel wider */
    op->x0 = x0 - 1.0f > (float)d.clip_x0 ? (int)(x0 - 1.0f) : d.clip_x0;
    op->y0 = y0 - 1.0f > (float)d.clip_y0 ? (int)(y0 - 1.0f) : d.clip_y0;
    op->x1 = x0 + w + 2.0f < (float)d.clip_x1 ? (int)(x0 + w + 2.0f) : d.clip_x1;
    op->y1 = y0 + h + 2.0f < (float)d.clip_y1 ? (int)(y0 + h + 2.0f) : d.clip_y1;
    op->in = (struct mf_rect){(int)ceilf(x0 - 0.5f), (int)ceilf(y0 - 0.5f), (int)ceilf(x0 + w - 0.5f),
                              (int)ceilf(y0 + h - 0.5f)};
    if (op->in.x0 < op->x0) op->in.x0 = op->x0;
    if (op->in.y0 < op->y0) op->in.y0 = op->y0;
    if (op->in.x1 > op->x1) op->in.x1 = op->x1;
    if (op->in.y1 > op->y1) op->in.y1 = op->y1;
    if (op->x0 >= op->x1 || op->y0 >= op->y1) {
        op->dst = -1;
        return;
    }
    if (blend == MFWS_BLEND_VCM) {
        d.bvcm_ok = 1;
        for (int i = 0; i < 4; i++)
            d.bvcm[i * 6] = 0.75f;
    }
    if (tex >= 0) d.tex[0] = sc->s[tex], d.in[0] = MFWS_IN_TEX, d.tex[0].linear = (int)ms_rnd(sc, 2);
    if (mask >= 0) d.tex[1] = sc->s[mask], d.in[1] = MFWS_IN_AAAA;
    d.verts = v;
    d.count = 6;
    if (dst == MS_MAIN)
        rv_sd_draw(sc->sid, t->width, t->height, &v[0].x, sizeof(v[0]) / sizeof(float), NULL, 6, 0, d.clip_x0,
                   d.clip_y0, d.clip_x1, d.clip_y1);
    if (!mfws_draw(sc->conn, &d)) sc->declined++, op->dst = -1;
}

/* What is under a window's corners (or two of them), copied to an offscreen target. */
static void ms_capture(struct ms_scene *sc, int dst) {
    const struct mfws_surface *t = &sc->s[dst];
    struct ms_op *op = &sc->op[ms_tag(sc, dst, MS_MAIN, -1)];
    const int size = 4 + (int)ms_rnd(sc, 28), first = 2 * (int)ms_rnd(sc, 2), linear = (int)ms_rnd(sc, 2);
    const int wx = (int)ms_rnd(sc, 1700), wy = (int)ms_rnd(sc, 900);
    const int ww = 80 + (int)ms_rnd(sc, (uint32_t)(1920 - 80 - wx + 1)),
              wh = 80 + (int)ms_rnd(sc, (uint32_t)(1080 - 80 - wy + 1));
    static const float white[4] = {1, 1, 1, 1};
    struct mfws_vertex v[24];
    struct mfws_draw d;
    memset(&d, 0, sizeof(d));
    for (int i = first; i < 4; i++) {
        struct mfws_vertex *q = &v[6 * (i - first)];
        const struct mf_rect to = {i & 1 ? 32 : 0, i & 2 ? 32 : 0, 0, 0};
        const struct mf_rect from = {i & 1 ? wx + ww - size : wx, i & 2 ? wy + wh - size : wy,
                                     i & 1 ? wx + ww : wx + size, i & 2 ? wy + wh : wy + size};
        ms_corners(q, (float)to.x0, (float)to.y0, (float)size, (float)size, white);
        for (int k = 0; k < 6; k++) {
            q[k].u0 = ((float)from.x0 + q[k].x - (float)to.x0) / 1920.0f;
            q[k].v0 = ((float)from.y0 + q[k].y - (float)to.y0) / 1080.0f;
        }
        op->from[op->nfrom++] = from;
    }
    op->y0 = first ? 31 : 0;
    op->x1 = 32 + size + 2 < (int)t->width ? 32 + size + 2 : (int)t->width;
    op->y1 = 32 + size + 2 < (int)t->height ? 32 + size + 2 : (int)t->height;
    op->in = (struct mf_rect){0, first ? 32 : 0, 32 + size, 32 + size};
    d.dst = *t;
    d.op = MFWS_OP_IMG;
    d.blend = MFWS_BLEND_NONE;
    d.write_mask = 15;
    d.clip_x1 = (int)t->width;
    d.clip_y1 = (int)t->height;
    d.tex[0] = sc->s[MS_MAIN];
    d.in[0] = MFWS_IN_TEX;
    d.tex[0].linear = linear;
    d.verts = v;
    d.count = (uint32_t)(4 - first) * 6;
    if (!mfws_draw(sc->conn, &d)) sc->declined++, op->dst = -1;
}

static void ms_finish_passes(struct ms_scene *sc) {
    for (unsigned i = 0; i < sc->npass; i++) {
        if (sc->pass[i].fold && !mfws_fold_finish(sc->pass[i].fold)) sc->failed++;
        if (sc->step) sc->step(sc);
        mf_job_destroy(&sc->pass[i].job);
    }
    sc->npass = 0;
}

/* a pass of another engine: like mfrp, its texture copy runs between mfws_flush_air and the draws */
static void ms_air(struct ms_scene *sc) {
    if (sc->npass == MS_MAX_PASSES) ms_finish_passes(sc);
    const unsigned slot = sc->npass++;
    struct ms_pass *ps = &sc->pass[slot];
    const uint32_t kind =
        ms_rnd(sc, 5); /* colour, or a texture: an offscreen target, its own target's corner */
    const int tex = kind < 2 ? -1 : kind < 4 ? MS_OFF1 : MS_MAIN;
    const int n = 1 + (int)ms_rnd(sc, 3);
    const struct mfws_surface *t = &sc->s[MS_MAIN];
    /* done: the copy below overtakes the queue */
    const struct mfws_use target = {t->handle, 0, false}, use = {tex < 0 ? 0 : sc->s[tex].handle, 0, true};
    struct mf_rt_target rt = {.load = MF_LOAD_LOAD, .store = true};
    struct mf_bo dst = *sc->bo[MS_MAIN], src = *sc->bo[tex < 0 ? MS_OFF1 : tex];
    static struct mf_bo wrap[MS_MAX_PASSES]; /* must outlive the job, like mfrp's wrappers */
    wrap[slot] = dst;
    wrap[slot].no_sync = true;
    mf_surface_init_raster(&rt.surf, &wrap[slot], 0, t->width, t->height, t->pitch, MF_FORMAT_RGBA16F);
    ps->fold = 0;
    if (!mf_job_begin_targets(sc->dev, &ps->job, &sc->pool[slot], &rt, 1, t->width, t->height, 1)) abort();
    ps->job.render_bbox_only = true;
    ps->job.bin_window =
        (mfws_force_merge == 1 || mfws_force_merge == MS_AIRWIN) && mfws_force_bin_window != 0;
    struct mf_surface copy;
    mf_surface_init_uif(&copy, sc->copy[slot], 0, 320, 200, MF_FORMAT_RGBA16F);
    for (int i = 0; i < n; i++) {
        const unsigned tag = ms_tag(sc, MS_MAIN, tex, -1);
        float *v = (float *)sc->verts->map + tag * 24;
        const float x0 = (float)ms_rnd(sc, 1700), y0 = (float)ms_rnd(sc, 900), w = 20.0f + ms_rnd(sc, 400),
                    h = 20.0f + ms_rnd(sc, 300);
        const float cx[2] = {x0 / 960.0f - 1.0f, (x0 + w) / 960.0f - 1.0f},
                    cy[2] = {1.0f - y0 / 540.0f, 1.0f - (y0 + h) / 540.0f};
        static const uint8_t corner[6] = {0, 1, 2, 1, 3, 2};
        for (int k = 0; k < 6; k++) {
            const int cX = corner[k] & 1, cY = corner[k] >> 1;
            const float p[4] = {cx[cX], cy[cY], (float)cX, (float)cY};
            memcpy(v + k * 4, p, sizeof(p));
        }
        struct mf_draw d;
        memset(&d, 0, sizeof(d));
        d.pipeline = &sc->pipe[tex >= 0];
        d.vb.bo = sc->verts;
        d.vb.offset = tag * 96;
        d.vb.stride = 16;
        d.vertex_count = 6;
        d.vp_w = t->width;
        d.vp_h = t->height;
        d.has_scissor = true;
        struct ms_op *op = &sc->op[tag];
        op->x0 = (int)(x0 + ms_rnd(sc, 8));
        op->y0 = (int)(y0 + ms_rnd(sc, 8));
        op->x1 = (int)(x0 + w) < 1920 ? (int)(x0 + w) : 1920;
        op->y1 = (int)(y0 + h) < 1080 ? (int)(y0 + h) : 1080;
        op->in = (struct mf_rect){op->x0, op->y0, op->x1, op->y1};
        d.sc_x0 = (uint32_t)op->x0;
        d.sc_y0 = (uint32_t)op->y0;
        d.sc_x1 = (uint32_t)op->x1;
        d.sc_y1 = (uint32_t)op->y1;
        const struct mf_draw_rt blend = {.blend = true,
                                         .write_mask = 15,
                                         .src_rgb = 1 /* one */,
                                         .dst_rgb = 7 /* one minus source alpha */,
                                         .src_a = 1,
                                         .dst_a = 7};
        d.rt = &blend;
        if (tex >= 0) {
            d.num_textures = 1;
            d.textures[0].surface = &copy;
            d.textures[0].clamp_to_edge = true;
        }
        if (!mf_job_draw(&ps->job, &d)) abort();
    }
    sc->sync(sc, sc->verts);
    const struct mf_rect drawn = mf_job_touched(&ps->job);
    if (!sc->lose_damage)
        rv_sd_region(sc->sid, t->width, t->height, (uint32_t)drawn.x0, (uint32_t)drawn.y0, (uint32_t)drawn.x1,
                     (uint32_t)drawn.y1);
    const bool alone = ms_rnd(sc, 4) == 0; /* a job of its own, binned for its part of the picture (airwin) */
    const bool queued = ms_rnd(sc, 4) != 0;
    mfws_flush_air(&target, &use, tex >= 0, (alone ? 0 : MFWS_AIR_FOLDS) | (queued ? MFWS_AIR_QUEUED : 0));
    if (sc->step) sc->step(sc);
    sc->before = sc->nop - (unsigned)n;
    if (tex >= 0) {
        struct mf_surface raster;
        struct mf_submit_tfu tfu;
        src.no_sync = true;
        mf_surface_init_raster(&raster, &src, 0, 320, 200, sc->s[tex].pitch, MF_FORMAT_RGBA16F);
        if (!mf_tfu_raster_to_uif(sc->dev, &raster, &copy, &tfu) ||
            !sc->dev->ops->submit_tfu(sc->dev->backend, &tfu))
            sc->failed++;
    }
    sc->before = MS_MAX_OPS;
    if (!alone) ps->fold = mfws_fold(&ps->job, &use, tex >= 0);
    if (ps->fold) {
        sc->folded++;
        return;
    }
    sc->unfolded += !alone;
    struct mf_submit_cl sub;
    if (!mf_job_end(&ps->job, &sub) || !sc->submit(sc, &sub)) sc->failed++;
}

/* Convert these parts of the picture into 'to'. */
static bool ms_convert(struct ms_scene *sc, const struct mfws_surface *to, int (*rects)[4], int n) {
    /* The copy needs an open job, which may be full or not there. A transparent draw begins one. */
    for (int tries = 0; tries < 3; tries++) {
        if (mfws_onepass(&sc->s[MS_MAIN], to->handle, rects, n)) return true;
        static const float nothing[4];
        struct mfws_vertex v[6];
        struct mfws_draw d;
        ms_corners(v, 64, 64, 8, 8, nothing);
        memset(&d, 0, sizeof(d));
        d.dst = sc->s[MS_MAIN];
        d.op = MFWS_OP_COLOR;
        d.blend = MFWS_BLEND_SOVER;
        d.write_mask = 15;
        d.clip_x1 = 1920;
        d.clip_y1 = 1080;
        d.verts = v;
        d.count = 6;
        if (!mfws_draw(sc->conn, &d)) sc->declined++;
    }
    return false;
}

static void ms_onepass(struct ms_scene *sc) {
    int rects[RV_SD_MAX_RECTS + 2][4];
    const int fresh = ms_rnd(sc, 8) == 0; /* like a display buffer that last held something else */
    int n = rv_sd_take(sc->sid, 1920, 1080, 0, fresh ? 0 : sc->held, RV_SD_AGES, rects, &sc->held);
    if (n < 0) {
        n = 1;
        rects[0][0] = rects[0][1] = 0;
        rects[0][2] = 1920;
        rects[0][3] = 1080;
    } else if (n <= RV_SD_MAX_RECTS - 2) {
        /* parts that did not change may be converted as well */
        for (uint32_t extra = ms_rnd(sc, 3); extra; extra--, n++) {
            rects[n][0] = (int)ms_rnd(sc, 1900);
            rects[n][1] = (int)ms_rnd(sc, 1060);
            rects[n][2] = rects[n][0] + 1 + (int)ms_rnd(sc, (uint32_t)(1920 - rects[n][0]));
            rects[n][3] = rects[n][1] + 1 + (int)ms_rnd(sc, (uint32_t)(1080 - rects[n][1]));
        }
    }
    if (!n) return;
    if (ms_convert(sc, &sc->s[MS_TWIN], rects, n))
        sc->onepass++;
    else
        sc->failed++;
}

/* One frame. merge: MS_SEPARATE nothing is merged, MS_ALL everything, or one of the ways. */
static void ms_run(struct ms_scene *sc, uint32_t seed, int merge) {
    static const int blends[] = {MFWS_BLEND_NONE,  MFWS_BLEND_SOVER,       MFWS_BLEND_SOVER,
                                 MFWS_BLEND_SOVER, MFWS_BLEND_PLUS_DARKER, MFWS_BLEND_CDG,
                                 MFWS_BLEND_DRK,   MFWS_BLEND_ADC,         MFWS_BLEND_VCM};
    sc->seed = seed;
    sc->nop = 0;
    sc->before = MS_MAX_OPS;
    sc->folded = sc->unfolded = sc->onepass = sc->declined = sc->failed = 0;
    mfws_force_merge = merge;
    mfws_onepass_pair(&sc->s[MS_MAIN], &sc->s[MS_TWIN]);
    const int steps = 10 + (int)ms_rnd(sc, 60);
    for (int i = 0; i < steps; i++) {
        const uint32_t r = ms_rnd(sc, 100);
        const int off = MS_OFF1 + (int)ms_rnd(sc, 3);
        if (r < 45) {
            const int kind = (int)ms_rnd(sc, 4);
            const int tex = kind == 0 ? -1 : kind == 1 ? MS_TEX : off;
            const int mask = kind && ms_rnd(sc, 3) == 0 ? MS_MASK : -1;
            const int blend = blends[ms_rnd(sc, sizeof(blends) / sizeof(blends[0]))];
            ms_draw(sc, MS_MAIN, tex, mask, blend, false);
        } else if (r < 60) {
            const int kind = (int)ms_rnd(sc, 6);
            const int other = MS_OFF1 + (off - MS_OFF1 + 1) % 3;
            if (ms_rnd(sc, 3) == 0) {
                ms_capture(sc, off);
                if (sc->step) sc->step(sc);
                continue;
            }
            const int tex = kind < 2 ? -1 : kind < 4 ? MS_TEX : kind == 4 ? other : MS_MAIN;
            ms_draw(sc, off, tex, -1, ms_rnd(sc, 2) ? MFWS_BLEND_SOVER : MFWS_BLEND_NONE, false);
        } else if (r < 66) {
            /* A clear has its own colour, exact in the target's format. On a half-float target mfws draws
             * it as a rectangle, except to zero, which has nothing to find it by. */
            const struct mfws_surface *t = &sc->s[off];
            struct ms_op *op = &sc->op[ms_tag(sc, off, -1, -1)];
            const unsigned tag = sc->nop - 1;
            const bool half = t->bpp == 8, zero = half && ms_rnd(sc, 2);
            const float c[4] = {(float)(1 + tag % 250) / 255, (float)(1 + tag / 250) / 255, 64.0f / 255,
                                128.0f / 255},
                        none[4] = {0};
            op->clear = !half;
            op->x1 = (int)t->width;
            op->y1 = (int)t->height;
            memcpy(op->colour, c, sizeof(c));
            if (!mfws_clear(sc->conn, t, zero ? none : c)) sc->declined++;
            if (zero) op->dst = -1;
        } else if (r < 82) {
            ms_air(sc);
        } else if (r < 87) {
            ms_onepass(sc);
        } else if (r < 90) {
            mfws_flush();
        } else if (r < 96) {
            const struct mfws_use use = {sc->s[off].handle, 0, true};
            mfws_flush_for(&use, 1);
            if (sc->step) sc->step(sc);
            sc->wrote(sc, off);
        } else {
            const int n = 100 + (int)ms_rnd(sc, 120);
            for (int k = 0; k < n && sc->nop < MS_MAX_OPS - 400; k++)
                ms_draw(sc, MS_MAIN, k % 5 ? -1 : MS_TEX, -1, k % 3 ? MFWS_BLEND_SOVER : MFWS_BLEND_NONE,
                        true);
        }
        if (sc->step) sc->step(sc);
    }
    sc->whole = seed & 1;
    if (sc->whole) ms_onepass(sc);
    mfws_flush();
    ms_finish_passes(sc);
    mfws_onepass_forget(sc->s[MS_TWIN].handle);
    if (sc->step) sc->step(sc);
    mfws_force_merge = -1;
}

#endif
