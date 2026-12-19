/* Destination reads without framebuffer fetch, offline. The iOS
 * Simulator's Core Animation binds a pass's own colour target as texture
 * 0 and reads it at the pixel (air-unit/self_read.ll). Such a slot reads
 * the target's memory directly, with no TFU copy of the target. Another
 * texture, a read of the target at another pixel, or the "selfcopy" A/B
 * still gets a copy for the TMU. Each submitted job is validated. */
#include "mfcs.c"
#include "mfv3d_offline.h"

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "%d: %s (%s)\n", __LINE__, #x, err);                                             \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static struct mf_offline gpu;
static char err[256];
static unsigned njobs;

static bool validating_submit_cl(void *ctx, const struct mf_submit_cl *s) {
    struct mf_cl_stats st;
    CHECK(!mf_validate_submit(&g_dev, s, gpu.bos, gpu.bo_count, &st, stderr));
    CHECK(st.draws == 1);
    njobs++;
    return mf_offline_ops.submit_cl(ctx, s);
}

static const uint8_t *bitcode;
static size_t bitcode_size;

static struct mfrp_pipeline *pipeline(uint32_t format, const char *fs) {
    struct mfrp_pipeline_desc d = {.vs_bitcode = bitcode,
                                   .vs_size = bitcode_size,
                                   .vs_name = "self_vertex",
                                   .fs_bitcode = bitcode,
                                   .fs_size = bitcode_size,
                                   .fs_name = fs,
                                   .color[0] = {.pixel_format = format, .write_mask = 15},
                                   .rasterization_enabled = 1,
                                   .sample_count = 1,
                                   .has_vertex_desc = 1,
                                   .layout[0] = {.stride = 16, .step_function = 1, .step_rate = 1},
                                   .attr[0] = {.format = 31}};
    err[0] = 0;
    return mfrp_pipeline_create(&d, err, sizeof(err));
}

/* One pass drawing a quad into 'target' that reads 'tex' at its pixels.
 * Returns the TFU copies the pass made; *self gets mfrp_self_read_mask. */
static unsigned draw_once(struct mfrp_pipeline *p, uint32_t format, uint32_t cpp, struct mf_bo *target,
                          struct mf_bo *tex, bool copy_self_reads, uint32_t *self) {
    const uint32_t w = 96, h = 80, pitch = (w * cpp + 63) & ~63u;
    struct mfrp_pass_desc pd = {.width = w, .height = h};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = format,
                                           .handle = target->handle,
                                           .va = target->offset,
                                           .width = w,
                                           .height = h,
                                           .pitch = pitch,
                                           .load = 1,
                                           .store = 1};
    struct mfrp_draw_state st = {.pipeline = p, .depth_compare = 7, .copy_self_reads = copy_self_reads};
    st.viewport[2] = w;
    st.viewport[3] = h;
    st.viewport[5] = 1;
    st.fs.textures[0] = (struct mfcs_texture){.handle = tex->handle,
                                              .va = tex->offset,
                                              .width = w,
                                              .height = h,
                                              .pitch = pitch,
                                              .pixel_format = format,
                                              .gen = 1 + njobs};
    static float verts[6][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1},
                                {1, -1, 0, 1},  {1, 1, 0, 1},  {-1, 1, 0, 1}};
    st.vs.buffers[0] = (struct mfcs_buffer){.bytes = verts, .bytes_len = sizeof(verts)};
    const struct mfrp_draw quad = {.primitive = 3, .vertex_count = 6, .instance_count = 1};
    const unsigned tfu0 = gpu.tfu_count, jobs0 = njobs;
    struct mfrp_pass *pass = mfrp_pass_begin(&pd, err, sizeof(err));
    CHECK(pass);
    CHECK(mfrp_draw(pass, &st, &quad, err, sizeof(err)));
    *self = mfrp_self_read_mask(pass, &st);
    CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)));
    CHECK(njobs == jobs0 + 1);
    return gpu.tfu_count - tfu0;
}

int main(void) {
    FILE *file = fopen("self_read.bc", "rb");
    CHECK(file);
    static uint8_t bytes[16384];
    bitcode_size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    bitcode = bytes;
    CHECK(bitcode_size && bitcode_size < sizeof(bytes));
    static struct mf_backend_ops ops;
    ops = mf_offline_ops;
    ops.submit_cl = validating_submit_cl;
    mf_offline_init(&gpu);
    CHECK(mfcs_init_backend(&ops, &gpu));

    /* RGBA16F (the glass shape layers), BGRA8 (the drawable), RG16F (RenderBox coverage) */
    static const struct {
        uint32_t format, cpp;
    } formats[] = {{115, 8}, {80, 4}, {65, 4}};
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        const uint32_t format = formats[i].format, cpp = formats[i].cpp;
        struct mfrp_pipeline *p = pipeline(format, "self_fragment");
        struct mfrp_pipeline *n = pipeline(format, "neighbour_fragment");
        struct mfrp_pipeline *u = pipeline(format, "ushort_fragment");
        struct mfrp_pipeline *o = pipeline(format, "nosampler_fragment");
        CHECK(p && n && u && o);
        const uint32_t size = ((96 * cpp + 63) & ~63u) * 80;
        struct mf_bo *target = mf_bo_create(&g_dev, size, "target");
        struct mf_bo *other = mf_bo_create(&g_dev, size, "texture");
        CHECK(target && other);
        uint32_t self;
        /* the pass's own target: read from its memory, nothing copied */
        CHECK(draw_once(p, format, cpp, target, target, false, &self) == 0);
        CHECK(self == 1);
        /* the same with ushort coordinates and level */
        CHECK(draw_once(u, format, cpp, target, target, false, &self) == 0);
        CHECK(self == 1);
        /* without a read sampler: the coordinate is the position, not the level */
        CHECK(draw_once(o, format, cpp, target, target, false, &self) == 0);
        CHECK(self == 1);
        /* the A/B switch keeps the copy */
        CHECK(draw_once(p, format, cpp, target, target, true, &self) == 1);
        CHECK(self == 0);
        /* another texture is copied for the TMU as before */
        CHECK(draw_once(p, format, cpp, target, other, false, &self) == 1);
        CHECK(self == 0);
        /* the target read at another pixel, which this job may have stored already: copied */
        CHECK(draw_once(n, format, cpp, target, target, false, &self) == 1);
        CHECK(self == 0);
        mfrp_pipeline_destroy(p);
        mfrp_pipeline_destroy(n);
        mfrp_pipeline_destroy(u);
        mfrp_pipeline_destroy(o);
        mf_bo_destroy(&g_dev, target);
        mf_bo_destroy(&g_dev, other);
    }
    mf_device_finish(&g_dev);
    puts("PASS a pass's own target read at the pixel is read from memory, other reads are copied");
    return 0;
}
