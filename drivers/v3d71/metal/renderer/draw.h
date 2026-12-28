#pragma once
#include "inputs.h"
#include "context.h"
#include "programs.h"
#include "packets.h"

// Draws use two fixed vertex layouts shared by the Metal entry points.
// Keep offsets coupled to the types that actually populate the buffers.
typedef struct {
    uint8_t stride, count, offset[4], components[4];
} MalumVertexLayout;

static const MalumVertexLayout malum_quad = {
    sizeof(MalumQuadVertex),
    3,
    {offsetof(MalumQuadVertex, x), offsetof(MalumQuadVertex, u), offsetof(MalumQuadVertex, r)},
    {2, 2, 4}};
static const MalumVertexLayout malum_mesh = {sizeof(MalumMeshVertex),
                                             4,
                                             {offsetof(MalumMeshVertex, px), offsetof(MalumMeshVertex, nx),
                                              offsetof(MalumMeshVertex, r), offsetof(MalumMeshVertex, u)},
                                             {3, 3, 4, 2}};

typedef struct {
    const uint32_t *constants;
    uint32_t storage[3];
} MalumBindings;

typedef struct {
    int pipe;
    const MalumVertexLayout *layout;
    uint32_t vertex, limit, first, count;
    uint32_t index, index_bytes, index_width; // 0 for an array draw, 2 or 4 for indices
    MalumBindings bindings;
    bool cull, depth, write_depth;
    int blend; // 0 opaque, 1 premultiplied, 2 straight
} MalumDraw;

// Return the CPU view and the GPU address of the same aligned allocation.
// A failed request still consumes any alignment padding in the stream.
static inline uint8_t *malum_indirect(MalumRenderer *ctx, uint32_t alignment, uint32_t bytes,
                                      uint32_t *address) {
    const uint32_t mask = alignment - 1;
    const uint64_t start = ((uint64_t)ctx->pass.indirect_bytes + mask) & ~(uint64_t)mask;
    if (start > UINT32_MAX) return NULL;
    ctx->pass.indirect_bytes = (uint32_t)start;
    if (start + bytes > ctx->indirect.size || start + bytes > UINT32_MAX) return NULL;
    *address = ctx->indirect.gpuVa + ctx->pass.indirect_bytes;
    ctx->pass.indirect_bytes += bytes;
    return ctx->indirect.cpu + start;
}

static inline uint32_t malum_uniform_word(const MalumRenderer *ctx, const MalumBindings *b, uint32_t kind,
                                          uint32_t arg) {
    switch (kind) {
    case MALUM_VIEWPORT_X_SCALE:
        return fui(64.f * malum_half_width(ctx));
    case MALUM_VIEWPORT_Y_SCALE:
        return fui(64.f * -malum_half_height(ctx));
    case MALUM_VIEWPORT_Z_SCALE:
        return fui(1.f);
    case MALUM_VIEWPORT_Z_OFFSET:
        return fui(0.f);
    case MALUM_SSBO_OFFSET:
        return arg < 3 ? b->storage[arg] : 0;
    case MALUM_TMU_CONFIG_P0:
    case MALUM_TMU_CONFIG_P1:
        return b->storage[kind == MALUM_TMU_CONFIG_P1] | (arg & 0xffffff);
    case MALUM_WORK_GROUP_BASE:
        return 0;
    case MALUM_INLINE_UBO:
        return b->constants ? b->constants[arg] : 0;
    default:
        return arg;
    }
}

static inline uint32_t malum_uniforms(MalumRenderer *ctx, const MalumProgram *shader,
                                      const MalumBindings *bindings) {
    uint32_t gpu;
    uint32_t *words = (uint32_t *)malum_indirect(ctx, 4, 4 * (shader->uniform_count + 2), &gpu);
    if (!words) return 0;
    for (unsigned i = 0; i < shader->uniform_count; i++) {
        const MalumUniform uniform = malum_bindings[shader->first_uniform + i];
        words[i] = malum_uniform_word(ctx, bindings, uniform.kind, uniform.value);
    }
    words[shader->uniform_count] = 0; // QPU prefetch guard, followed by one padding word
    return gpu;
}

static inline void malum_attributes(uint8_t *out, const MalumDraw *draw, const MalumPipeline *pipe) {
    const MalumVertexLayout *layout = draw->layout;
    for (unsigned i = 0; i < layout->count; i++) {
        const struct V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD attr = {
            .type = ATTRIBUTE_FLOAT,
            .vec_size = layout->components[i] % 4, // four floats encode as zero
            .address = draw->vertex + layout->offset[i],
            .stride = layout->stride,
            .maximum_index = draw->limit,
            .number_of_values_read_by_vertex_shader = pipe->vertex.vattr_sizes[i],
            .number_of_values_read_by_coordinate_shader = pipe->coordinate.vattr_sizes[i],
        };
        V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_pack(NULL, out, &attr);
        out += V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length;
    }
}

static inline bool malum_shader_state(MalumRenderer *ctx, const MalumDraw *draw, uint32_t *gpu) {
    const MalumPipeline *p = &malum_pipelines[draw->pipe];
    const MalumProgram *cs = &p->coordinate, *vs = &p->vertex, *fs = &p->fragment;
    const uint32_t coord = malum_uniforms(ctx, cs, &draw->bindings);
    const uint32_t vertex = malum_uniforms(ctx, vs, &draw->bindings);
    const uint32_t fragment = malum_uniforms(ctx, fs, &draw->bindings);
    if (!coord || !vertex || !fragment) return false;

    const unsigned size = V3D71_GL_SHADER_STATE_RECORD_length +
                          V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length * draw->layout->count;
    uint8_t *out = malum_indirect(ctx, 32, size, gpu);
    if (!out) return false;
    // On 7.1.10 the old implicit-varying bit inserts a primitive ID,
    // shifting each interpolated color and texture coordinate by one.
    _Static_assert(V3D71_GL_SHADER_STATE_RECORD_length == V3D71_GL_SHADER_STATE_RECORD_DRAW_INDEX_length,
                   "attribute record offset");
#define MALUM_ENCODE_STATE(type)                                                                             \
    do {                                                                                                     \
        const struct type state = {                                                                          \
            .enable_clipping = true,                                                                         \
            .fragment_shader_code_address = ctx->programs.gpuVa + fs->byte_offset,                           \
            .fragment_shader_uniforms_address = fragment,                                                    \
            .fragment_shader_4_way_threadable = fs->threads == 4,                                            \
            .fragment_shader_start_in_final_thread_section = !!fs->single_seg,                               \
            .number_of_varyings_in_fragment_shader = fs->num_inputs,                                         \
            .disable_implicit_point_line_varyings = !fs->impl_pl,                                            \
            .do_scoreboard_wait_on_first_thread_switch = !!fs->lock_sb,                                      \
            .fragment_shader_uses_real_pixel_centre_w_in_addition_to_centroid_w2 = !!fs->uses_center_w,      \
            .turn_off_early_z_test = !!fs->disable_ez,                                                       \
            .fragment_shader_does_z_writes = !!fs->writes_z,                                                 \
            .coordinate_shader_code_address = ctx->programs.gpuVa + cs->byte_offset,                         \
            .coordinate_shader_uniforms_address = coord,                                                     \
            .coordinate_shader_4_way_threadable = cs->threads == 4,                                          \
            .coordinate_shader_start_in_final_thread_section = !!cs->single_seg,                             \
            .coordinate_shader_input_vpm_segment_size = cs->vpm_in,                                          \
            .coordinate_shader_output_vpm_segment_size = cs->vpm_out,                                        \
            .min_coord_shader_input_segments_required_in_play = cs->As,                                      \
            .min_coord_shader_output_segments_required_in_play_in_addition_to_vcm_cache_size = cs->Ve,       \
            .vertex_shader_code_address = ctx->programs.gpuVa + vs->byte_offset,                             \
            .vertex_shader_uniforms_address = vertex,                                                        \
            .vertex_shader_4_way_threadable = vs->threads == 4,                                              \
            .vertex_shader_start_in_final_thread_section = !!vs->single_seg,                                 \
            .vertex_shader_input_vpm_segment_size = vs->vpm_in,                                              \
            .vertex_shader_output_vpm_segment_size = vs->vpm_out,                                            \
            .min_vertex_shader_input_segments_required_in_play = vs->As,                                     \
            .min_vertex_shader_output_segments_required_in_play_in_addition_to_vcm_cache_size = vs->Ve,      \
        };                                                                                                   \
        type##_pack(NULL, out, &state);                                                                      \
    } while (0)
    if (ctx->draw_index_record)
        MALUM_ENCODE_STATE(V3D71_GL_SHADER_STATE_RECORD_DRAW_INDEX);
    else
        MALUM_ENCODE_STATE(V3D71_GL_SHADER_STATE_RECORD);
#undef MALUM_ENCODE_STATE
    malum_attributes(out + V3D71_GL_SHADER_STATE_RECORD_length, draw, p);
    return true;
}

static inline void malum_raster_state(MalumCommandStream *commands, const MalumDraw *draw) {
    MALUM_PACKET(commands, CFG_BITS, .enable_forward_facing_primitive = true,
                 .enable_reverse_facing_primitive = !draw->cull,
                 .clockwise_primitives = true, // screen Y points down
                 .z_clipping_mode = V3D_Z_CLIP_MODE_ZERO_TO_ONE, .z_updates_enable = draw->write_depth,
                 .depth_test_function = draw->depth ? V3D_COMPARE_FUNC_LESS : V3D_COMPARE_FUNC_ALWAYS,
                 .blend_enable = draw->blend != 0);
    MALUM_PACKET(commands, BLEND_ENABLES, .mask = draw->blend != 0);
    if (!draw->blend) return;
    MALUM_PACKET(
        commands, BLEND_CFG, .render_target_mask = 1, .alpha_blend_mode = V3D_BLEND_MODE_ADD,
        .color_blend_mode = V3D_BLEND_MODE_ADD, .alpha_blend_dst_factor = V3D_BLEND_FACTOR_INV_SRC_ALPHA,
        .color_blend_dst_factor = V3D_BLEND_FACTOR_INV_SRC_ALPHA,
        .alpha_blend_src_factor = V3D_BLEND_FACTOR_ONE,
        .color_blend_src_factor = draw->blend == 1 ? V3D_BLEND_FACTOR_ONE : V3D_BLEND_FACTOR_SRC_ALPHA);
}

static inline int malum_draw(MalumRenderer *ctx, MalumDraw draw) {
    if (!ctx || !ctx->pass.active || (unsigned)draw.pipe >= MALUM_PIPELINE_COUNT || draw.count < 3) return 0;
    if (draw.index_width && (!draw.index || (draw.index_width != 2 && draw.index_width != 4))) return 0;
    MalumCommandStream *commands = &ctx->pass.binning;
    if ((size_t)(commands->cur - commands->base) + 256 > commands->cap) return 0;
    uint32_t state;
    if (!malum_shader_state(ctx, &draw, &state)) return 0;

    malum_raster_state(commands, &draw);
    MALUM_PACKET(commands, GL_SHADER_STATE, .address = state,
                 .number_of_attribute_arrays = draw.layout->count);
    if (draw.index_width) {
        MALUM_PACKET(commands, INDEX_BUFFER_SETUP, .address = draw.index, .size = draw.index_bytes);
        MALUM_PACKET(commands, INDEXED_PRIM_LIST, .mode = V3D_PRIM_TRIANGLES, .length = draw.count,
                     .index_type = draw.index_width == 4 ? INDEX_TYPE_32_BIT : INDEX_TYPE_16_BIT);
    } else {
        MALUM_PACKET(commands, VERTEX_ARRAY_PRIMS, .mode = V3D_PRIM_TRIANGLES, .length = draw.count,
                     .index_of_first_vertex = draw.first);
    }
    ctx->pass.draws++;
    return 1;
}
