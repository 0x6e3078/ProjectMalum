/* Metal gives a [[flat]] fragment input the value of its primitive's first vertex, V3D without a bit in its
 * configuration that of the last. The stand-in below walks each submitted binning list and wants that bit at every
 * draw: triangles, lines, points and strips, indexed or not. tests/pi/flat_inputs.m checks what the GPU draws. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/cle/v3d_decoder.h"

/* the packets' opcodes */
#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#include "broadcom/common/v3d_macros.h"
#include "broadcom/cle/v3dx_pack.h"

static struct mf_offline gpu;
static struct v3d_spec *spec;
static char err[256];
static unsigned draws, first;

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #c, err);                                        \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static bool submit(void *ctx, const struct mf_submit_cl *s) {
    bool set = false;
    for (uint32_t at = s->bcl_start; at < s->bcl_end;) {
        const uint8_t *p = NULL;
        for (uint32_t i = 0; i < gpu.bo_count; i++)
            if (at >= gpu.bos[i]->offset && at < gpu.bos[i]->offset + gpu.bos[i]->size && gpu.bos[i]->map)
                p = (const uint8_t *)gpu.bos[i]->map + (at - gpu.bos[i]->offset);
        struct v3d_group *packet = p ? v3d_spec_find_instruction(spec, p) : NULL;
        CHECK(packet);
        at += v3d_group_get_length(packet);
        if (*p == V3D71_CFG_BITS_opcode) {
            struct v3d_field_iterator field;
            unsigned found = 0;
            v3d_field_iterator_init(&field, packet, p);
            while (v3d_field_iterator_next(NULL, &field))
                if (!strcmp(field.name, "Direct3D Provoking Vertex")) set = field.value[0] == '1', found++;
            CHECK(found == 1);
        } else if (*p == V3D71_VERTEX_ARRAY_PRIMS_opcode || *p == V3D71_VERTEX_ARRAY_INSTANCED_PRIMS_opcode ||
                   *p == V3D71_INDEXED_PRIM_LIST_opcode || *p == V3D71_INDEXED_INSTANCED_PRIM_LIST_opcode) {
            draws++;
            first += set;
        }
    }
    return mf_offline_ops.submit_cl(ctx, s);
}

int main(void) {
    static uint8_t bytes[65536];
    FILE *file = fopen("varyings.bc", "rb");
    if (!file) return 1;
    const size_t size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    struct mf_backend_ops ops = mf_offline_ops;
    ops.submit_cl = submit;
    CHECK(size && size < sizeof(bytes) && mfcs_init_backend(&ops, &gpu));
    spec = v3d_spec_load(g_dev.devinfo);
    struct mf_bo *rt = mf_bo_create(&g_dev, 64 * 1024, "colour"), *data = mf_bo_create(&g_dev, 4096, "data");
    CHECK(spec && rt && data);
    struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                   .vs_size = size,
                                   .vs_name = "int1_vertex",
                                   .fs_bitcode = bytes,
                                   .fs_size = size,
                                   .fs_name = "int1_fragment",
                                   .color[0] = {.pixel_format = 124, .write_mask = 15},
                                   .rasterization_enabled = 1,
                                   .sample_count = 1};
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p);
    struct mfrp_draw_state state = {.pipeline = p};
    for (unsigned i = 0; i < 4; i++)
        state.vs.buffers[i] = (struct mfcs_buffer){.handle = data->handle, .va = data->offset, .size = 4096};
    state.viewport[2] = state.viewport[3] = 64;
    state.viewport[5] = 1;
    struct mfrp_pass_desc pd = {.width = 64, .height = 64};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = 124,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 1024,
                                           .load = 2,
                                           .store = 1};
    struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
    CHECK(ps);
    unsigned wanted = 0;
    for (unsigned primitive = 0; primitive < 5; primitive++)
        for (unsigned indexed = 0; indexed < 3; indexed++) /* not, 16 bits, 32 bits */
            for (unsigned instances = 1; instances < 3; instances++, wanted++) {
                struct mfrp_draw dr = {
                    .primitive = primitive, .vertex_count = 6, .instance_count = instances};
                dr.indexed = indexed != 0;
                dr.index_type = indexed == 2;
                if (indexed) dr.index = state.vs.buffers[0];
                CHECK(mfrp_draw(ps, &state, &dr, err, sizeof(err)));
            }
    CHECK(mfrp_pass_end(ps, NULL, err, sizeof(err)));
    fprintf(stderr, "%u draws, %u with the first vertex\n", draws, first);
    CHECK(draws >= wanted && first == draws);
    puts("PASS every kind of draw takes flat values from the first vertex");
    mfrp_pipeline_destroy(p);
    return 0;
}
