/* SPDX-License-Identifier: MIT */
/* End-to-end host verification of Project Malum's unified RK3588 Mali-G610 Gallium Panfrost
 * Metal backend (mali_gallium_{formats,ctx,compute,pipeline,render}.c + mali_air_nir.c +
 * air2nir + libmalum_panfrost.a) against an in-process mock Panthor DRM backend. Groups, fences and
 * syncobjs are the driver's own (malum_drm_sync.c): only the kernel call under them is a mock.
 *
 * Usage: rk3588_mali_gallium_backend_test <vs.air> <fs_tex.air> <fs_fbfetch.air> <fs_builtins.air>
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "air2nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_xfb_info.h"
#include "drm-uapi/panthor_drm.h"
#include "mali_air_nir.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"
#include "mali_gallium_queue.h"
#include "mfcs.h"
#include "panfrost/pan_context.h"
#include "rk3588_mali_uapi.h"
#include "xf86drm.h"

#include "rk3588_mali_mock_drm.h"

#include "mali_gallium_pipeline.h"
#include "mfcs_fill_buffer_air.h"

/* What was recorded in the Gallium context without the plug-in's functions. */
static bool submit_and_wait(struct mali_ctx *ctx) {
    struct mali_job job = {0};
    mali_queue_submit(ctx, &job, NULL);
    const bool ok = mali_queue_wait(ctx, &job);
    return mali_queue_finish(ctx, &job) && ok;
}

/* Mesa patch 0008: a graphics shader keeps its NIR for more variants, but only serialized. */
static bool nir_is_packed(const void *cso) {
    const struct panfrost_uncompiled_shader *so = cso;
    return so->nir_data && so->nir_size && exec_list_is_empty(&so->nir->functions);
}

/* Transform feedback is the one thing that runs compute in a render batch. The plug-in never uses it, so
 * this goes to Gallium directly: `draws` triangles in one batch, each also captured. */
struct churn {
    struct mfrp_pipeline_desc desc;
    _Atomic bool stop;
    unsigned made;
    bool failed;
};
static void *churn_shaders(void *arg) {
    struct churn *c = arg;
    while (!atomic_load(&c->stop) && !c->failed) {
        char err[256];
        struct mfrp_pipeline *p = mfrp_pipeline_create(&c->desc, err, sizeof(err));
        c->failed = !p || atomic_load(&p->state) != 2;
        mfrp_pipeline_destroy(p);
        c->made++;
    }
    return NULL;
}

static int run_xfb(struct mali_ctx *ctx, const struct mfrp_attachment *att, unsigned draws) {
    struct pipe_context *pipe = ctx->pipe;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                   ctx->screen->nir_options[MESA_SHADER_VERTEX], "xfb");
    nir_store_output(&b, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), nir_imm_int(&b, 0), .write_mask = 15u,
                     .src_type = nir_type_float32, .io_semantics.location = VARYING_SLOT_POS,
                     .io_semantics.num_slots = 1u);
    b.shader->info.io_lowered = true;
    b.shader->info.has_transform_feedback_varyings = true;
    b.shader->num_outputs = 1u;
    b.shader->xfb_info = rzalloc_size(b.shader, nir_xfb_info_size(1u));
    b.shader->xfb_info->buffers_written = b.shader->xfb_info->streams_written = 1u;
    b.shader->xfb_info->buffers[0].stride = 16u;
    b.shader->xfb_info->output_count = 1u;
    b.shader->xfb_info->outputs[0] =
        (nir_xfb_output_info){.location = VARYING_SLOT_POS, .component_mask = 15u};
    b.shader->info.xfb_stride[0] = 4u;
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));

    struct pipe_shader_state vs = {.type = PIPE_SHADER_IR_NIR, .ir.nir = b.shader};
    vs.stream_output.num_outputs = 1u;
    vs.stream_output.stride[0] = 4u;
    vs.stream_output.output[0].num_components = 4u;
    void *vs_cso = pipe->create_vs_state(pipe, &vs), *fs_cso = util_make_empty_fragment_shader(pipe);
    struct pipe_resource *out =
        pipe_buffer_create(ctx->screen, PIPE_BIND_STREAM_OUTPUT, PIPE_USAGE_DEFAULT, 65536u);
    struct pipe_resource *color = mali_wrap_attachment(ctx, att, 1u, 1u, NULL);
    CHECK(vs_cso && fs_cso && out && color);
    CHECK(nir_is_packed(vs_cso) && nir_is_packed(fs_cso));
    struct pipe_stream_output_target *target = pipe->create_stream_output_target(pipe, out, 0u, 65536u);
    CHECK(target != NULL);

    struct pipe_framebuffer_state fb = {
        .width = (uint16_t)att->width, .height = (uint16_t)att->height, .nr_cbufs = 1u};
    fb.cbufs[0].texture = color;
    fb.cbufs[0].format = color->format;
    const struct pipe_rasterizer_state rs = {.depth_clip_near = 1u, .depth_clip_far = 1u};
    const struct pipe_depth_stencil_alpha_state zsa = {0};
    const struct pipe_blend_state blend = {0};
    const struct cso_velems_state none = {0};
    cso_set_framebuffer(ctx->cso, &fb);
    cso_set_rasterizer(ctx->cso, &rs);
    cso_set_depth_stencil_alpha(ctx->cso, &zsa);
    cso_set_blend(ctx->cso, &blend);
    cso_set_vertex_elements(ctx->cso, &none);
    cso_set_vertex_shader_handle(ctx->cso, vs_cso);
    cso_set_fragment_shader_handle(ctx->cso, fs_cso);
    const unsigned offset = 0u;
    pipe->set_stream_output_targets(pipe, 1u, &target, &offset, MESA_PRIM_TRIANGLES);
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1u};
    const struct pipe_draw_start_count_bias draw = {.count = 3u};
    for (unsigned i = 0u; i < draws; ++i)
        pipe->draw_vbo(pipe, &info, 0u, NULL, &draw, 1u);
    const bool ok = submit_and_wait(ctx);

    pipe->set_stream_output_targets(pipe, 0u, NULL, NULL, MESA_PRIM_TRIANGLES);
    cso_set_vertex_shader_handle(ctx->cso, NULL);
    cso_set_fragment_shader_handle(ctx->cso, NULL);
    const struct pipe_framebuffer_state empty = {0};
    cso_set_framebuffer(ctx->cso, &empty);
    pipe->delete_vs_state(pipe, vs_cso);
    pipe->delete_fs_state(pipe, fs_cso);
    pipe->stream_output_target_destroy(pipe, target);
    pipe_resource_reference(&out, NULL);
    pipe_resource_reference(&color, NULL);
    CHECK(ok);
    return 0;
}

/* The kernel model does not rasterize. Supply a known sample count per query interval. */
static bool query_samples(struct pipe_context *pipe, struct pipe_query *q, bool wait,
                          union pipe_query_result *result) {
    result->u64 = 7u;
    return true;
}

/* A pass with one draw. False if the GPU did not do it. */
static bool draw_once(const struct mfrp_pass_desc *desc, const struct mfrp_draw_state *state,
                      const struct mfrp_draw *draw) {
    char err[256];
    uint64_t us = 0u;
    struct mfrp_pass *pass = mfrp_pass_begin(desc, err, sizeof(err));
    return pass && mfrp_draw(pass, state, draw, err, sizeof(err)) == 1 &&
           mfrp_pass_end(pass, &us, err, sizeof(err)) == 1;
}

int main(int argc, char **argv) {
    CHECK(argc == 7);
    size_t vs_sz = 0u, fs_tex_sz = 0u, fs_fb_sz = 0u, fs_bi_sz = 0u;
    uint8_t *vs_air = read_file_all(argv[1], &vs_sz);
    uint8_t *fs_tex_air = read_file_all(argv[2], &fs_tex_sz);
    uint8_t *fs_fb_air = read_file_all(argv[3], &fs_fb_sz);
    uint8_t *fs_bi_air = read_file_all(argv[4], &fs_bi_sz);
    CHECK(fs_bi_air != NULL && fs_bi_sz > 0u);
    CHECK(vs_air != NULL && vs_sz > 0u);
    CHECK(fs_tex_air != NULL && fs_tex_sz > 0u);
    CHECK(fs_fb_air != NULL && fs_fb_sz > 0u);

    CHECK(mfcs_init(0u) == 1);
    struct mali_ctx *mc = mali_ctx_get();

    /* A compute pass that is gone must leave nothing behind for the first draw. */
    char err[256] = {0};
    struct mfcs_pipeline *fill =
        mfcs_pipeline_create(kMfcsFillAir, sizeof(kMfcsFillAir), MFCS_FILL_KERNEL, NULL, err, sizeof(err));
    CHECK(fill != NULL);
    struct mfcs_bindings cb = {0};
    const uint32_t bytes[4] = {0u, 256u, 0x12345678u, 0u};
    cb.buffers[0] = (struct mfcs_buffer){.handle = 1001u, .size = 4096u};
    cb.buffers[1] = (struct mfcs_buffer){.bytes = bytes, .bytes_len = sizeof(bytes)};
    CHECK(mfcs_dispatch(fill, &cb, (const uint32_t[3]){1u, 1u, 1u}, (const uint32_t[3]){64u, 1u, 1u}, NULL,
                        err, sizeof(err)) == 1);
    mfcs_pipeline_destroy(fill);

    /* Poison freed heap memory so any dangling Gallium CSO pointer left bound in panfrost_context
     * (e.g. uncompiled[MESA_SHADER_COMPUTE] read by panfrost_batch_adjust_stack_size) crashes
     * deterministically on the next 3D draw. */
    void *poison[64];
    for (unsigned i = 0u; i < 64u; ++i) {
        poison[i] = malloc(512u);
        if (poison[i]) memset(poison[i], 0xDD, 512u);
    }
    for (unsigned i = 0u; i < 64u; ++i)
        free(poison[i]);

    /* 4. Graphics pipelines (mfrp_*): synchronous textured_quad + deferred fbfetch_quad. */
    struct mfrp_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.vs_bitcode = vs_air;
    pd.vs_size = vs_sz;
    pd.vs_name = "vs_main";
    pd.fs_bitcode = fs_tex_air;
    pd.fs_size = fs_tex_sz;
    pd.fs_name = "fs_tex";
    pd.color[0] = (struct mfrp_color_desc){.pixel_format = 80u,
                                           .blend = 1u,
                                           .src_rgb = 4u,
                                           .dst_rgb = 5u,
                                           .op_rgb = 0u,
                                           .src_a = 1u,
                                           .dst_a = 5u,
                                           .op_a = 0u,
                                           .write_mask = 15u};
    pd.sample_count = 1u;
    pd.rasterization_enabled = 1u;
    pd.has_vertex_desc = 1u;
    pd.attr[0] = (struct mfrp_vertex_attr){.format = 29u, .buffer = 0u, .offset = 0u}; /* float2 pos */
    pd.attr[1] = (struct mfrp_vertex_attr){.format = 29u, .buffer = 0u, .offset = 8u}; /* float2 uv */
    pd.layout[0] = (struct mfrp_vertex_layout){.stride = 16u, .step_function = 1u, .step_rate = 1u};

    pd.sample_count = 4u;
    CHECK(!mfrp_pipeline_create(&pd, err, sizeof(err)));
    pd.sample_count = 1u;
    pd.vs_linked_count = 1u;
    CHECK(!mfrp_pipeline_create(&pd, err, sizeof(err)));
    pd.vs_linked_count = 0u;
    pd.color[0].op_rgb = 5u;
    err[0] = 0;
    CHECK(!mfrp_pipeline_create(&pd, err, sizeof(err)) && err[0]);
    pd.color[0].op_rgb = 0u;
    struct mfrp_pipeline *rp_tex = mfrp_pipeline_create(&pd, err, sizeof(err));
    CHECK(rp_tex != NULL);
    CHECK(!mfrp_can_join(rp_tex));

    pd.fs_bitcode = fs_bi_air;
    pd.fs_size = fs_bi_sz;
    pd.fs_name = "fs_builtins";
    struct mfrp_pipeline *rp_builtins = mfrp_pipeline_create(&pd, err, sizeof(err));
    CHECK(rp_builtins != NULL);

    /* Deferred WindowServer pipeline (background compile pool) + framebuffer fetch.
     * Pass temporary caller-owned bitcode copies and poison+free them immediately after
     * mfrp_pipeline_create() returns to prove deferred compilation owns its inputs. */
    uint8_t *tmp_vs = malloc(vs_sz), *tmp_fs = malloc(fs_fb_sz);
    CHECK(tmp_vs != NULL && tmp_fs != NULL);
    memcpy(tmp_vs, vs_air, vs_sz);
    memcpy(tmp_fs, fs_fb_air, fs_fb_sz);
    struct mfrp_pipeline_desc pd_fb = pd;
    pd_fb.vs_bitcode = tmp_vs;
    pd_fb.fs_bitcode = tmp_fs;
    pd_fb.fs_size = fs_fb_sz;
    pd_fb.fs_name = "fs_fbfetch";
    pd_fb.defer_translation = 1u;
    struct mfrp_pipeline *rp_fb = mfrp_pipeline_create(&pd_fb, err, sizeof(err));
    memset(tmp_vs, 0xAA, vs_sz);
    memset(tmp_fs, 0xAA, fs_fb_sz);
    free(tmp_vs);
    free(tmp_fs);
    CHECK(rp_fb != NULL);
    struct mfrp_draw_state probe_st;
    memset(&probe_st, 0, sizeof(probe_st));
    probe_st.pipeline = rp_fb;
    int rdy = 0;
    for (int i = 0; i < 200 && rdy == 0; ++i) {
        rdy = mfrp_draw_ready(&probe_st, err, sizeof(err));
        if (rdy == 0) usleep(5000);
    }
    CHECK(rdy == 1);
    /* A pipeline is compiled when it is made, and one that differs only in blending uses the same shaders. */
    CHECK(atomic_load(&rp_builtins->state) == 2);
    struct mfrp_pipeline_desc blended = pd;
    blended.color[0].blend = !blended.color[0].blend;
    struct mfrp_pipeline *rp_blended = mfrp_pipeline_create(&blended, err, sizeof(err));
    CHECK(rp_blended && rp_blended->fs_cso == rp_builtins->fs_cso &&
          rp_blended->vs_cso == rp_builtins->vs_cso);
    mfrp_pipeline_destroy(rp_blended);

    /* The files of these two are named after their functions, whose names have more than 127 characters. */
    size_t long_vs_size = 0u, long_fs_size = 0u;
    struct mfrp_pipeline_desc named = pd;
    uint8_t *long_vs = read_file_all(argv[5], &long_vs_size),
            *long_fs = read_file_all(argv[6], &long_fs_size);
    char vs_long[256], fs_long[256];
    snprintf(vs_long, sizeof(vs_long), "%s", strrchr(argv[5], '/') + 1);
    snprintf(fs_long, sizeof(fs_long), "%s", strrchr(argv[6], '/') + 1);
    *strrchr(vs_long, '.') = *strrchr(fs_long, '.') = 0;
    CHECK(strlen(vs_long) > 127u && strlen(fs_long) > 127u);
    named.vs_bitcode = long_vs, named.vs_size = long_vs_size, named.vs_name = vs_long;
    named.fs_bitcode = long_fs, named.fs_size = long_fs_size, named.fs_name = fs_long;
    struct mfrp_pipeline *rp_named = mfrp_pipeline_create(&named, err, sizeof(err));
    CHECK(rp_named && atomic_load(&rp_named->state) == 2);
    mfrp_pipeline_destroy(rp_named);
    free(long_vs);
    free(long_fs);

    /* Another thread compiles and drops shaders while this one draws. */
    struct churn churn = {.desc = pd_fb};
    churn.desc.vs_bitcode = vs_air;
    churn.desc.fs_bitcode = fs_fb_air;
    churn.desc.vs_name = pd.vs_name;
    churn.desc.defer_translation = 0u;
    churn.desc.has_vertex_desc = !pd_fb.has_vertex_desc;
    pthread_t churner;
    CHECK(!pthread_create(&churner, NULL, churn_shaders, &churn));

    /* Render pass with clear + textured draw + barrier + fbfetch draw + occlusion query. */
    struct mfrp_pass_desc rpd;
    memset(&rpd, 0, sizeof(rpd));
    rpd.width = 128u;
    rpd.height = 64u;
    rpd.samples = 1u;
    rpd.color[0] = (struct mfrp_attachment){
        .pixel_format = 80u,
        .handle = 2001u,
        .width = 128u,
        .height = 64u,
        .pitch = 512u,
        .load = 2u,
        .store = 1u,
        .clear = {0.1, 0.2, 0.3, 1.0},
    };
    rpd.color[0].width--;
    CHECK(!mfrp_pass_begin(&rpd, err, sizeof(err)));
    rpd.color[0].width++;
    rpd.layers = 2;
    rpd.color[0].layer_stride = 4096u;
    CHECK(!mfrp_pass_begin(&rpd, err, sizeof(err)));
    rpd.layers = 1;
    rpd.color[0].layer_stride = 0u;
    struct mfrp_ticket rejected = {0};
    rpd.stencil = (struct mfrp_attachment){.pixel_format = 253u, .width = 128u, .height = 64u, .pitch = 128u};
    struct mfrp_pass *bad = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(bad);
    mfrp_enqueue(bad, &rejected);
    CHECK(!mfrp_pass_end(bad, NULL, err, sizeof(err)) && !mfrp_finish(&rejected));
    rpd.stencil = (struct mfrp_attachment){0};
    struct mfrp_pass *pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(pass != NULL);
    /* Negative: resolve=1 without resolveTexture must fail. */
    CHECK(mfrp_pass_set_color_store(pass, 0u, 1u, 1u, err, sizeof(err)) == 0);

    uint64_t oq_counts[2] = {0, 0};
    mfrp_pass_counts(pass, oq_counts, 2u);
    CHECK(mfrp_pass_count(pass, 0u) == 1);

    const float verts[12] = {-1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 0.5f, 0.0f};
    const float tint[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    struct mfrp_draw_state ds;
    memset(&ds, 0, sizeof(ds));
    ds.pipeline = rp_tex;
    ds.viewport[2] = 128.0;
    ds.viewport[3] = 64.0;
    ds.viewport[5] = 1.0;
    ds.depth_compare = 7u;
    ds.vs.buffers[0].bytes = verts;
    ds.vs.buffers[0].bytes_len = sizeof(verts);
    ds.fs.buffers[0].bytes = tint;
    ds.fs.buffers[0].bytes_len = sizeof(tint);
    ds.fs.textures[0] = (struct mfcs_texture){.handle = 2002u,
                                              .width = 64u,
                                              .height = 64u,
                                              .pitch = 256u,
                                              .pixel_format = 80u,
                                              .kind = MFCS_TEX_2D,
                                              .layers = 1u,
                                              .levels = 1u};
    ds.fs.samplers[0] =
        (struct mfcs_sampler){.valid = 1u, .min_linear = 1u, .mag_linear = 1u, .normalized = 1u};

    struct mfrp_draw dr;
    memset(&dr, 0, sizeof(dr));
    dr.primitive = 3u;
    dr.vertex_count = 3u;
    dr.instance_count = 1u;
    uint16_t short_indices[2] = {0, 1};
    struct mfrp_draw invalid = dr;
    invalid.primitive = 5u;
    err[0] = 0;
    CHECK(!mfrp_draw(pass, &ds, &invalid, err, sizeof(err)) && err[0]);
    invalid = dr;
    invalid.base_instance = UINT32_MAX;
    invalid.instance_count = 2u;
    CHECK(!mfrp_draw(pass, &ds, &invalid, err, sizeof(err)));
    invalid = dr;
    invalid.indexed = 1u;
    invalid.index.bytes = short_indices;
    invalid.index.bytes_len = sizeof(short_indices);
    CHECK(!mfrp_draw(pass, &ds, &invalid, err, sizeof(err)));
    struct mfrp_pass *short_pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    ds.vs.buffers[0].bytes_len = sizeof(verts) - 1;
    CHECK(short_pass && mfrp_draw(short_pass, &ds, &dr, err, sizeof(err)));
    struct mfrp_ticket failed = {0};
    mfrp_set_async(0);
    mfrp_enqueue(short_pass, &failed);
    CHECK(!mfrp_pass_end(short_pass, NULL, err, sizeof(err)) && !mfrp_finish(&failed));
    ds.vs.buffers[0].bytes_len = sizeof(verts);
    ds.fs.samplers[0].mip = 3u;
    CHECK(!draw_once(&rpd, &ds, &dr));
    ds.fs.samplers[0].mip = 0u;
    struct mfrp_pipeline_desc instanced = pd;
    instanced.layout[0].step_function = 0u;
    ds.pipeline = mfrp_pipeline_create(&instanced, err, sizeof(err));
    struct mfrp_buffer_reads reads;
    CHECK(ds.pipeline && mfrp_buffer_reads(&ds, 0u, 0u, &reads) && !reads.stride && reads.fetch_hi == 16u);
    mfrp_pipeline_destroy(ds.pipeline);
    instanced.layout[0].step_function = 2u;
    ds.pipeline = mfrp_pipeline_create(&instanced, err, sizeof(err));
    CHECK(ds.pipeline);
    dr.instance_count = 2u;
    dr.base_instance = sizeof(verts) / 16u - 1u;
    CHECK(!draw_once(&rpd, &ds, &dr));
    --dr.base_instance;
    CHECK(draw_once(&rpd, &ds, &dr));
    mfrp_pipeline_destroy(ds.pipeline);
    ds.pipeline = rp_tex;
    dr.base_instance = 0u;
    const uint32_t before_empty = g_st.run_idvs;
    dr.instance_count = 0u;
    CHECK(draw_once(&rpd, &ds, &dr) && g_st.run_idvs == before_empty);
    dr.instance_count = 1u;
    const uint32_t idvs_before = g_st.run_idvs, fragments_before = g_st.run_fragment;
    const uint32_t tiling_before = g_st.finish_tiling, finished_before = g_st.finish_fragment;
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    CHECK(mfrp_pass_barrier(pass, err, sizeof(err)) == 1);

    /* The same draw with its constants in a GPU buffer: Mesa copies UBO 0 through the CPU. */
    ds.fs.buffers[0] = (struct mfcs_buffer){.handle = 2004u, .size = 256u};
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    ds.fs.buffers[0] = (struct mfcs_buffer){.bytes = tint, .bytes_len = sizeof(tint)};

    ds.pipeline = rp_builtins;
    dr.primitive = 0u;
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    dr.primitive = 3u;

    ds.pipeline = rp_fb;
    CHECK(mfrp_pass_count(pass, 1u) == 1);
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);

    CHECK(mfrp_pass_count(pass, 0u) && mfrp_draw(pass, &ds, &dr, err, sizeof(err)));
    __typeof__(mc->pipe->get_query_result) get_result = mc->pipe->get_query_result;
    mc->pipe->get_query_result = query_samples;
    uint64_t gpu_us = 0u;
    CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
    mc->pipe->get_query_result = get_result;
    CHECK(oq_counts[0] == 14u && oq_counts[1] == 7u);

    pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(pass && mfrp_pass_count(pass, 2u));
    mfrp_pass_counts(pass, oq_counts, 2u);
    CHECK(!mfrp_pass_end(pass, &gpu_us, err, sizeof(err)));
    CHECK(g_st.tables > 0u && g_st.null_tables == 0u);
    CHECK(g_st.run_idvs >= idvs_before + 4u && g_st.run_fragment > fragments_before);
    CHECK(g_st.finish_tiling > tiling_before && g_st.finish_fragment > finished_before);

    /* The GPU has one compute iterator. A draw that asks for it stops other processes' compute work. */
    CHECK(g_st.req_streams[REQ_RENDER] >= 1u);
    CHECK(g_st.req_streams[REQ_RENDER | REQ_COMPUTE] == 0u && g_st.bad_requests == 0u);

    /* 4b. Stencil8 alone: loaded, not drawn to, and stored, so the same bytes must come back. */
    atomic_store(&churn.stop, true);
    CHECK(!pthread_join(churner, NULL) && churn.made > 0u && !churn.failed);

    {
        uint8_t *bytes = g_bos[alloc_mock_bo(4096u, true, 2050u)].mem;
        for (unsigned i = 0u; i < 4096u; ++i)
            bytes[i] = (uint8_t)(i * 7u + 3u);
        struct mfrp_pass_desc sd = {.width = 60u, .height = 32u, .samples = 1u, .layers = 1u};
        sd.stencil = (struct mfrp_attachment){.pixel_format = 253u,
                                              .handle = 2050u,
                                              .width = 60u,
                                              .height = 32u,
                                              .pitch = 64u,
                                              .load = 1u,
                                              .store = 1u};
        pass = mfrp_pass_begin(&sd, err, sizeof(err));
        CHECK(pass && mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
        struct mali_ctx *ctx = mali_ctx_get();
        bool zc = true;
        struct pipe_resource *res = mali_wrap_attachment(ctx, &sd.stencil, 1u, 1u, &zc);
        CHECK(res && !zc && mali_upload_fallback_att(ctx, res, &sd.stencil, 1u));
        /* The mock GPU copies nothing. The bytes come back because Mesa takes the same staging buffer
         * from its cache again, which it can only do once the upload has finished. */
        CHECK(submit_and_wait(ctx));
        memset(bytes, 0, 4096u);
        CHECK(mali_readback_fallback_att(ctx, res, &sd.stencil, 1u));
        for (unsigned i = 0u; i < 32u * 64u; ++i)
            CHECK(bytes[i] == (i % 64u < 60u ? (uint8_t)(i * 7u + 3u) : 0u)); /* the row padding stays */
        pipe_resource_reference(&res, NULL);
        /* Two layers with a gap between them: each comes back to its place, and the gap stays. */
        const struct {
            uint32_t format, handle, texel;
        } layered[] = {{253u, 2051u, 1u}, {80u, 2052u, 4u}};
        for (unsigned f = 0u; f < 2u; ++f) {
            uint8_t *two = g_bos[alloc_mock_bo(16384u, true, layered[f].handle)].mem;
            const uint32_t pitch = 64u * layered[f].texel, row = 60u * layered[f].texel;
            const uint32_t image = pitch * 16u, stride = image + 1024u;
            for (unsigned i = 0u; i < 16384u; ++i)
                two[i] = (uint8_t)(i * 7u + i / 256u);
            const struct mfrp_attachment att = {.pixel_format = layered[f].format,
                                                .handle = layered[f].handle,
                                                .width = 60u,
                                                .height = 16u,
                                                .pitch = pitch,
                                                .layer_stride = stride};
            res = mali_wrap_attachment(ctx, &att, 1u, 2u, &zc);
            CHECK(res && !zc && mali_upload_fallback_att(ctx, res, &att, 2u));
            CHECK(submit_and_wait(ctx));
            memset(two, 0, 16384u);
            CHECK(mali_readback_fallback_att(ctx, res, &att, 2u));
            for (unsigned i = 0u; i < 16384u; ++i) {
                const bool texel = i / stride < 2u && i % stride < image && i % stride % pitch < row;
                CHECK(two[i] == (texel ? (uint8_t)(i * 7u + i / 256u) : 0u));
            }
            pipe_resource_reference(&res, NULL);
        }
        /* Cleared and thrown away, the way RenderBox clips. */
        sd.color[0] = rpd.color[0];
        sd.width = rpd.width, sd.height = rpd.height;
        sd.stencil.width = rpd.width, sd.stencil.height = rpd.height, sd.stencil.pitch = 128u;
        sd.stencil.load = 2u, sd.stencil.store = 0u;
        pass = mfrp_pass_begin(&sd, err, sizeof(err));
        CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);

        /* Clip shapes go into the stencil from a pipeline without a fragment function. It draws first in the
         * pass and again after a pipeline that has one, whose shader must not run in its place. */
        struct mfrp_pipeline_desc cd = pd;
        cd.fs_bitcode = NULL, cd.fs_size = 0u, cd.fs_name = "-";
        struct mfrp_pipeline *clip = mfrp_pipeline_create(&cd, err, sizeof(err));
        CHECK(clip != NULL);
        struct mfrp_draw_state cs = ds;
        cs.pipeline = clip;
        cs.stencil_enabled = 1u;
        cs.stencil_front.compare = 7u, cs.stencil_front.pass = 2u;
        cs.stencil_front.read_mask = cs.stencil_front.write_mask = 0xFFu;
        cs.stencil_back = cs.stencil_front;
        cs.stencil_ref_front = cs.stencil_ref_back = 1u;
        const uint32_t drawn = g_st.run_idvs;
        pass = mfrp_pass_begin(&sd, err, sizeof(err));
        CHECK(pass && mfrp_draw(pass, &cs, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_draw(pass, &cs, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
        CHECK(g_st.run_idvs == drawn + 3u && g_st.null_tables == 0u);
        mfrp_pipeline_destroy(clip);
    }

    /* 4c. Transform feedback does need compute, also when the stream goes on in another chunk (4096 words). */
    for (unsigned draws = 1u; draws <= 300u; draws += 299u) {
        const uint32_t ran = g_st.run_compute, drawn = g_st.run_idvs, insns = g_st.total_insns;
        const uint32_t all = g_st.req_streams[REQ_RENDER | REQ_COMPUTE];
        CHECK(run_xfb(mc, &rpd.color[0], draws) == 0);
        CHECK(g_st.run_compute == ran + draws && g_st.run_idvs == drawn + draws &&
              (draws == 1u || g_st.total_insns > insns + 4096u));
        CHECK(g_st.req_streams[REQ_RENDER | REQ_COMPUTE] == all + 1u && g_st.bad_requests == 0u);
    }

    /* 5. Incremental mali_sync_pre_submit across multiple draws balances
     * surface_writing BEGIN/END 1:1 and cleans each BO at most once. */
    {
        struct mali_ctx *ctx = mali_ctx_get();
        struct mali_sync_set ss;
        memset(&ss, 0, sizeof(ss));
        g_st.surf_write_begins = g_st.surf_write_ends = g_st.bo_syncs = 0u;
        mali_sync_add_write_sid(&ss, 55u);
        mali_sync_add_clean(&ss, MALUM_MALI_BO_HANDLE_BASE + 1u, 0u);
        CHECK(mali_sync_pre_submit(ctx, &ss));
        /* Second draw adds a new BO and repeats the same output sid. */
        mali_sync_add_write_sid(&ss, 55u);
        mali_sync_add_clean(&ss, MALUM_MALI_BO_HANDLE_BASE + 1u, 0u);
        mali_sync_add_clean(&ss, MALUM_MALI_BO_HANDLE_BASE + 2u, 0u);
        CHECK(mali_sync_pre_submit(ctx, &ss));
        CHECK(mali_sync_post_finish(ctx, &ss));
        CHECK(g_st.surf_write_begins == 1u && g_st.surf_write_ends == 1u && g_st.bo_syncs == 2u);
    }

    lose_stream = 1u;
    CHECK(!draw_once(&rpd, &ds, &dr));
    /* The lost frame reports failure, its group is replaced, and the next frame works.
     * Mesa replaces it as well when it submits after the loss, so there may be two new groups. */
    const uint32_t replaced = groups_made;
    CHECK(replaced >= 2u && groups_gone == replaced - 1u);
    CHECK(draw_once(&rpd, &ds, &dr));
    pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
    CHECK(groups_made == replaced && g_st.null_tables == 0u);

    /* The kernel loses one stream of a pass, the first or the last. The passes after it use the same
     * target, buffers and VM timeline as the lost one: each must reach the kernel and succeed. */
    for (uint32_t lost = 1u; lost <= 2u; ++lost) {
        const uint32_t before = streams, made = groups_made;
        pass = mfrp_pass_begin(&rpd, err, sizeof(err));
        CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_pass_barrier(pass, err, sizeof(err)) == 1 &&
              mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        lose_stream = lost;
        CHECK(!mfrp_pass_end(pass, &gpu_us, err, sizeof(err)));
        CHECK(lose_stream == 0u && streams >= before + lost && groups_made > made);
        const uint32_t recovered = groups_made;
        for (unsigned i = 0u; i < 4u; ++i) {
            const uint32_t ran = streams;
            pass = mfrp_pass_begin(&rpd, err, sizeof(err));
            CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
            CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
            CHECK(streams > ran && groups_made == recovered);
        }
    }
    const uint32_t made = groups_made;

    struct mali_sync_set crowded = {0};
    for (unsigned sid = 1; sid <= MALI_MAX_TRACKED_SURFS + 1u; ++sid)
        mali_sync_add_wait_sid(&crowded, sid);
    CHECK(!mali_sync_pre_submit(mc, &crowded));

    /* Work the kernel never gave back keeps the context failed and the old group alive. */
    never_drains = true;
    lose_stream = 1u; /* of one: a second one would make Mesa replace the group */
    CHECK(!draw_once(&rpd, &ds, &dr));
    never_drains = false;
    CHECK(!draw_once(&rpd, &ds, &dr));
    CHECK(groups_made == made && groups_gone == made - 1u);

    /* Every other render stream went without compute. */
    CHECK(g_st.req_streams[REQ_RENDER | REQ_COMPUTE] == 2u && g_st.bad_requests == 0u);

    /* 6. Cache invalidation & reclaim. */
    mfcs_invalidate_bo(2001u);
    CHECK(mfrp_reclaim() == 1);

    mfrp_pipeline_destroy(rp_tex);
    mfrp_pipeline_destroy(rp_fb);
    mfrp_pipeline_destroy(rp_builtins);
    free(vs_air);
    free(fs_tex_air);
    free(fs_fb_air);
    free(fs_bi_air);

    printf("ALL PASS: submits=%u insns=%u compute=%u idvs=%u frag=%u ft=%u ff=%u ext_wraps=%u\n",
           g_st.submits, g_st.total_insns, g_st.run_compute, g_st.run_idvs, g_st.run_fragment,
           g_st.finish_tiling, g_st.finish_fragment, g_st.external_wraps);
    return 0;
}
