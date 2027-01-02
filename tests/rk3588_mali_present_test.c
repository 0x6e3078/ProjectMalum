// SPDX-License-Identifier: MIT
// Host-only model of the queue and scalar ABI. Exercise the real presentation code.
#include "mali_gallium_present.c"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "line %d: %s\n", __LINE__, #expr);                                               \
            abort();                                                                                         \
        }                                                                                                    \
    } while (0)
enum scenario {
    GOOD,
    BUSY,
    SHORT,
    VA_OVERFLOW,
    WRONG_SIZE,
    ADMIT,
    IMPORT,
    TARGET,
    POST,
    LOST,
    NO_WORK,
    TIMEOUT,
    REFUSED,
    LAST
};
static enum scenario scenario;
static unsigned acquired, flipped, cancelled, drained, warnings;
static uint64_t seq;
static struct mali_ctx ctx;
static struct panfrost_resource plane;
static struct pipe_resource source;
_Atomic io_connect_t g_malum_drm_conn = 7;

void mali_scanout_fallback(enum mali_fallback reason, kern_return_t status) {
    ++warnings;
}
kern_return_t malum_drm_call_scalar(io_connect_t conn, uint32_t op, const uint64_t *in, uint32_t n,
                                    uint64_t *out, uint32_t *count) {
    CHECK(conn == 7 && drained);
    if (op == MALUM_MALI_ACQUIRE_SCANOUT) {
        CHECK(n == 1 && in[0] == 91 && *count == 7 && !acquired++);
        if (scenario == BUSY) return kIOReturnBusy;
        uint64_t reply[] = {1, 42, 0x100000000ull, 1920, 1080, 7680, 8294400};
        if (scenario == SHORT) *count = 6;
        if (scenario == VA_OVERFLOW) reply[2] = UINT64_MAX - 63;
        if (scenario == WRONG_SIZE) --reply[6];
        memcpy(out, reply, *count * sizeof(*out));
        return 0;
    }
    CHECK(op == MALUM_MALI_FINISH_SCANOUT && acquired && n == 2 && in[0] == 42);
    CHECK(plane.plane.base == 0 && !plane.base.reference.count && !source.reference.count);
    if (!in[1]) {
        ++cancelled;
        return 0;
    }
    CHECK(in[1] == 9001);
    ++flipped;
    if (scenario == REFUSED) return kIOReturnBusy;
    return scenario == TIMEOUT ? kIOReturnTimeout : 0;
}
uint64_t malum_drm_stream_sequence(void) {
    return seq;
}
int mali_ctx_init(uint32_t conn) {
    return conn == 7;
}
struct mali_ctx *mali_ctx_get(void) {
    return &ctx;
}
void mali_ctx_unlock(struct mali_ctx *c) {}
int mali_gpu_call(int (*run)(void *), void *arg) {
    return run(arg);
}
void mali_queue_wait_submitted(void) {
    ++drained;
}
void mali_sync_add_texture(struct mali_sync_set *s, const struct mfcs_texture *mt, bool written) {
    CHECK(!written && mt->surface_id == 11 && mt->handle == 4096);
}
bool mali_queue_admit(struct mali_ctx *c, struct mali_job *j) {
    return scenario != ADMIT;
}
void mali_queue_cancel(struct mali_ctx *c, struct mali_job *j) {
    CHECK(scenario == IMPORT || scenario == TARGET);
}
void mali_queue_submit(struct mali_ctx *c, struct mali_job *j, struct mfrp_ticket *ticket) {
    if (scenario != NO_WORK) seq = 9001;
}
bool mali_queue_wait(struct mali_ctx *c, struct mali_job *j) {
    CHECK(plane.plane.base == 0);
    return scenario != LOST;
}
bool mali_queue_finish(struct mali_ctx *c, struct mali_job *j) {
    return scenario != POST;
}
struct pipe_resource *mali_wrap_texture_2d(struct mali_ctx *c, const struct mfcs_texture *mt, bool *direct) {
    *direct = scenario != IMPORT;
    source.screen = c->screen;
    pipe_reference_init(&source.reference, 1);
    return &source;
}
static struct pipe_resource *create(struct pipe_screen *s, const struct pipe_resource *tmpl) {
    plane.base = *tmpl;
    plane.base.screen = s;
    pipe_reference_init(&plane.base.reference, 1);
    plane.modifier_constant = scenario != TARGET;
    plane.plane.layout.slices[0].tiled_or_linear.row_stride_B = 7680;
    return &plane.base;
}
static void destroy(struct pipe_screen *s, struct pipe_resource *r) {}
static void blit(struct pipe_context *pipe, const struct pipe_blit_info *b) {
    CHECK(b->src.resource == &source && b->dst.resource == &plane.base);
    CHECK(plane.plane.base == 0x100000000ull && b->dst.box.width == 1920 && b->dst.box.height == 1080);
}
int main(void) {
    struct pipe_screen screen = {.resource_create = create, .resource_destroy = destroy};
    struct pipe_context pipe = {.blit = blit};
    ctx.screen = &screen;
    ctx.pipe = &pipe;
    ctx.conn = 7;
    struct mali_picture p = {7, 11, 4096, 1920, 1080, 7680, 81, 1};
    for (scenario = GOOD; scenario < LAST; ++scenario) {
        acquired = flipped = cancelled = drained = warnings = 0;
        seq = 9000;
        mali_picture_show(&p, 91);
        CHECK(acquired == 1 && warnings == (scenario != GOOD));
        CHECK(flipped == (scenario == GOOD || scenario == TIMEOUT || scenario == REFUSED));
        CHECK(cancelled == (scenario != GOOD && scenario != BUSY && scenario != TIMEOUT));
    }
    p.format = 0;
    acquired = warnings = 0;
    mali_picture_show(&p, 91);
    CHECK(!acquired && warnings == 1);
    puts("PASS scanout ticket, layout, sequence, loss and fallback");
}
