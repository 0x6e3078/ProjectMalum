/* Occlusion counting without a GPU: the stand-in below walks each submitted binning list as the hardware
 * does and adds one bit per draw, in submission order, to the counter that is switched on at that draw. A
 * result then says which draws were counted for it. What the hardware counts is not tested here.
 * Every tile of a job that counts must switch the counter off after its draws, and only of such a job. */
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
static struct mf_backend_ops ops;
static struct v3d_spec *spec;
static uint8_t bytes[65536];
static size_t size;
static char err[256];
static unsigned draws, jobs, misplaced, packets;
static bool refuse;
static struct mf_bo *rt, *vb;

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #c, err);                                        \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static uint8_t *memory(const struct mf_submit_cl *s, uint32_t address, bool listed) {
    for (uint32_t i = 0; i < gpu.bo_count; i++) {
        const struct mf_bo *bo = gpu.bos[i];
        if (address < bo->offset || address >= bo->offset + bo->size) continue;
        bool in_job = !listed;
        for (uint32_t k = 0; k < s->bo_handle_count; k++)
            if (s->bo_handles[k] == bo->handle && !(s->bo_nosync_mask >> k & 1)) in_job = true;
        return in_job && bo->map ? (uint8_t *)bo->map + (address - bo->offset) : NULL;
    }
    return NULL;
}

/* How often a tile of the job sets the counter to 0 after its draws; other counter packets there are wrong. */
static unsigned tile_offs(const struct mf_submit_cl *s) {
    unsigned offs = 0, lists = 0;
    for (uint32_t at = s->rcl_start; at < s->rcl_end;) {
        const uint8_t *p = memory(s, at, false);
        struct v3d_group *packet = p ? v3d_spec_find_instruction(spec, p) : NULL;
        CHECK(packet);
        at += v3d_group_get_length(packet);
        if (*p != V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) continue;
        uint32_t list;
        memcpy(&list, p + 1, sizeof(list));
        lists++;
        for (bool drawn = false;;) {
            const uint8_t *q = memory(s, list, false);
            struct v3d_group *item = q ? v3d_spec_find_instruction(spec, q) : NULL;
            CHECK(item);
            list += v3d_group_get_length(item);
            if (*q == V3D71_RETURN_FROM_SUB_LIST_opcode) break;
            if (*q == V3D71_BRANCH_TO_IMPLICIT_TILE_LIST_opcode) drawn = true;
            if (*q == V3D71_OCCLUSION_QUERY_COUNTER_opcode) {
                uint32_t address;
                memcpy(&address, q + 1, sizeof(address));
                CHECK(drawn && !address);
                offs++;
            }
        }
    }
    CHECK(lists && offs % lists == 0);
    return offs / lists;
}

static bool submit(void *ctx, const struct mf_submit_cl *s) {
    if (refuse) return false;
    uint32_t counter = 0;
    bool counts = false;
    jobs++;
    for (uint32_t at = s->bcl_start; at < s->bcl_end;) {
        const uint8_t *p = memory(s, at, false);
        struct v3d_group *packet = p ? v3d_spec_find_instruction(spec, p) : NULL;
        CHECK(packet);
        at += v3d_group_get_length(packet);
        if (*p == V3D71_OCCLUSION_QUERY_COUNTER_opcode) {
            memcpy(&counter, p + 1, sizeof(counter));
            counts |= counter != 0;
            packets++;
            /* 4-byte counters, 16 to a group, every group on 1024 bytes, synchronised after the job */
            if (counter && (counter % 4 || counter % 1024 >= 64 || !memory(s, counter, true))) misplaced++;
        } else if (*p == V3D71_VERTEX_ARRAY_PRIMS_opcode) {
            if (counter && !misplaced) {
                uint32_t v;
                memcpy(&v, memory(s, counter, true), sizeof(v));
                v += 1u << draws % 32;
                memcpy(memory(s, counter, true), &v, sizeof(v));
            }
            draws++;
        }
    }
    CHECK(tile_offs(s) == counts);
    return mf_offline_ops.submit_cl(ctx, s);
}

static struct mfrp_pass *begin(void) {
    struct mfrp_pass_desc pd = {.width = 64, .height = 64};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = 81,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 256,
                                           .load = 2,
                                           .store = 1};
    draws = jobs = packets = 0;
    struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
    CHECK(ps);
    return ps;
}

static struct mfrp_draw_state state;
static void draw(struct mfrp_pass *ps, unsigned n) {
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    while (n--)
        CHECK(mfrp_draw(ps, &state, &dr, err, sizeof(err)));
}

static void end(struct mfrp_pass *ps, uint64_t *counts, uint32_t n) {
    memset(counts, 0xaa, n * sizeof(*counts));
    mfrp_pass_counts(ps, counts, n);
    CHECK(mfrp_pass_end(ps, NULL, err, sizeof(err)));
    CHECK(!mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr));
    CHECK(!misplaced);
}

int main(void) {
    FILE *file = fopen("indirect.bc", "rb");
    if (!file) return 1;
    size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    ops = mf_offline_ops;
    ops.submit_cl = submit;
    CHECK(size && size < sizeof(bytes) && mfcs_init_backend(&ops, &gpu));
    spec = v3d_spec_load(g_dev.devinfo);
    rt = mf_bo_create(&g_dev, 64 * 1024, "colour");
    vb = mf_bo_create(&g_dev, 4096, "vertices");
    CHECK(spec && rt && vb);
    struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                   .vs_size = size,
                                   .vs_name = "indirect_vertex",
                                   .fs_bitcode = bytes,
                                   .fs_size = size,
                                   .fs_name = "samples_fragment",
                                   .color[0] = {.pixel_format = 81, .write_mask = 15},
                                   .rasterization_enabled = 1,
                                   .sample_count = 1,
                                   .has_vertex_desc = 1,
                                   .attr[0] = {.format = 31}};
    d.layout[0] = (struct mfrp_vertex_layout){.stride = 16, .step_function = 1, .step_rate = 1};
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p);
    state = (struct mfrp_draw_state){.pipeline = p, .indirect_bound = 1};
    unsigned slot, buffer, id;
    for (unsigned i = 0; mfrp_pipeline_indirect(p, 0, i, &slot, &buffer, &id); i++)
        state.vs.buffers[slot] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 32};
    state.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
    state.viewport[2] = state.viewport[3] = 64;
    state.viewport[5] = 1;

    static uint64_t got[66];
    struct mfrp_pass *ps = begin();
    draw(ps, 1); /* 0: before any query */
    CHECK(mfrp_pass_count(ps, 0));
    draw(ps, 2); /* 1 2 */
    CHECK(mfrp_pass_count(ps, MFRP_NOT_COUNTED));
    draw(ps, 1);                   /* 3 */
    CHECK(mfrp_pass_count(ps, 1)); /* no draw */
    CHECK(mfrp_pass_count(ps, 2));
    draw(ps, 1); /* 4 */
    CHECK(mfrp_pass_count(ps, 0));
    draw(ps, 1); /* 5: entry 0 again */
    end(ps, got, 4);
    CHECK(jobs == 1 && draws == 6);
    CHECK(got[0] == 0x26 && got[1] == 0 && got[2] == 0x10 && got[3] == 0);
    /* the job's own reset, then 0, off, 2, 0; none for the entry nothing was drawn for */
    CHECK(packets == 5);
    puts("PASS each draw is counted for the entry that was set, and only for that one");

    ps = begin();
    CHECK(mfrp_pass_count(ps, 0));
    state.has_scissor = 1;
    draw(ps, 1);
    state.has_scissor = 0;
    end(ps, got, 1);
    CHECK(draws == 0 && got[0] == 0);
    puts("PASS an empty scissor rectangle counts nothing");

    ps = begin();
    CHECK(mfrp_pass_count(ps, 1));
    draw(ps, 1); /* 0 */
    CHECK(mfrp_pass_barrier(ps, err, sizeof(err)));
    draw(ps, 1); /* 1: the entry goes on in the next job */
    CHECK(mfrp_pass_count(ps, 0));
    draw(ps, 1); /* 2 */
    CHECK(mfrp_pass_barrier(ps, err, sizeof(err)));
    CHECK(mfrp_pass_count(ps, MFRP_NOT_COUNTED));
    draw(ps, 1); /* 3 */
    end(ps, got, 2);
    CHECK(jobs == 3 && got[0] == 4 && got[1] == 3);
    puts("PASS an entry adds up over the jobs of a pass");

    /* more than one block of counters */
    ps = begin();
    for (unsigned i = 0; i < 66; i++) {
        CHECK(mfrp_pass_count(ps, i));
        draw(ps, 1);
    }
    end(ps, got, 66);
    for (unsigned i = 0; i < 66; i++)
        CHECK(got[i] == 1u << i % 32);
    puts("PASS 66 entries in one pass");

    /* a pass that fails leaves the caller's results alone, and the next one starts from 0 */
    ps = begin();
    CHECK(mfrp_pass_count(ps, 0));
    draw(ps, 1);
    got[0] = 77;
    mfrp_pass_counts(ps, got, 1);
    refuse = true;
    CHECK(!mfrp_pass_end(ps, NULL, err, sizeof(err)) && got[0] == 77);
    refuse = false;
    ps = begin();
    draw(ps, 1);
    CHECK(mfrp_pass_count(ps, 0));
    draw(ps, 1);
    end(ps, got, 1);
    CHECK(got[0] == 2);
    ps = begin();
    draw(ps, 2);
    CHECK(mfrp_pass_end(ps, NULL, err, sizeof(err)) && packets == 1);
    puts("PASS a failed pass gives no counts, and a pass without queries is as before");
    mfrp_pipeline_destroy(p);
    return 0;
}
