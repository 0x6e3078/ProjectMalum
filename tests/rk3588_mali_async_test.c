/* SPDX-License-Identifier: MIT */
/* Queued passes of the Mali back end: what may run on while the GPU is busy, and what must wait for it.
 * The mock GPU stands still while `held` is set, and each stream then writes what gpu_writes() was told.
 *
 * Usage: rk3588_mali_async_test <vs.air> <fs_tex.air> [others are ignored]
 */
#include <time.h>
#include <unistd.h>

#include "mali_gallium_queue.h"
#include "mfcs.h"
#include "util/u_inlines.h"

#include "rk3588_mali_mock_drm.h"

#include "mfcs_fill_buffer_air.h"
#include "mfcs_mip_air.h"

#define H(n) (MALUM_MALI_BO_HANDLE_BASE + (n))
#define TEX_BYTES 16384u /* 64 x 64 BGRA */

/* ---- The GPU ---- */

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static bool held;
static _Atomic unsigned ran; /* streams that finished */
static struct {
    uint8_t *at, value;
} writes[64];
static unsigned write_count, write_next;

static void gpu_stream(void) {
    pthread_mutex_lock(&gate);
    while (held)
        pthread_cond_wait(&gate_cv, &gate);
    if (write_next < write_count) {
        memset(writes[write_next].at, writes[write_next].value, TEX_BYTES);
        ++write_next;
    }
    ran++;
    pthread_mutex_unlock(&gate);
}

/* The next stream that has not been told yet fills the memory. */
static uint8_t *gpu_writes(uint32_t handle, uint8_t value) {
    uint8_t *at = g_bos[alloc_mock_bo(TEX_BYTES, true, handle)].mem;
    pthread_mutex_lock(&gate);
    writes[write_count].at = at;
    writes[write_count++].value = value;
    pthread_mutex_unlock(&gate);
    return at;
}

static void hold(bool on) {
    pthread_mutex_lock(&gate);
    held = on;
    if (on) ran = write_count = write_next = 0u;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate);
}

/* Lets the GPU go on while the test's thread waits for it, and looks whether that thread sleeps with the
 * context locked. */
static _Atomic bool slept_locked;
static void *let_go(void *arg) {
    (void)arg;
    nanosleep(&(struct timespec){.tv_nsec = 40000000}, NULL);
    if (pthread_mutex_trylock(&mali_ctx_get()->lock))
        slept_locked = true;
    else
        pthread_mutex_unlock(&mali_ctx_get()->lock);
    hold(false);
    return NULL;
}
static pthread_t let_go_soon(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, let_go, NULL)) abort();
    return t;
}

/* ---- What the driver asks of the kernel ---- */

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char what;
    uint32_t id;
    unsigned ran;
    uint64_t off, len;
} events[512];
static unsigned event_count;
static _Atomic bool waited_locked;
static void note_event(char what, uint32_t id) {
    /* The mutex isn't recursive, so this fails too when the caller itself has it. */
    if (what == 'W') {
        if (pthread_mutex_trylock(&mali_ctx_get()->lock))
            waited_locked = true;
        else
            pthread_mutex_unlock(&mali_ctx_get()->lock);
    }
    pthread_mutex_lock(&log_lock);
    if (event_count < 512u) {
        events[event_count].what = what;
        events[event_count].id = id;
        events[event_count].off = last_clean_off;
        events[event_count].len = last_clean_len;
        events[event_count++].ran = ran;
    }
    pthread_mutex_unlock(&log_lock);
}
static void forget_events(void) {
    pthread_mutex_lock(&log_lock);
    event_count = 0u;
    pthread_mutex_unlock(&log_lock);
}
/* Index of the first such event from `from` on, -1 for none. */
static int event(char what, uint32_t id, unsigned from) {
    int at = -1;
    pthread_mutex_lock(&log_lock);
    for (unsigned i = from; i < event_count && at < 0; ++i)
        if (events[i].what == what && events[i].id == id) at = (int)i;
    pthread_mutex_unlock(&log_lock);
    return at;
}
static bool cleaned(uint32_t id, uint64_t off, uint64_t len) {
    const int at = event('C', id, 0u);
    return at >= 0 && events[at].off == off && events[at].len == len;
}
static unsigned ran_at(int index) {
    return index < 0 ? UINT32_MAX : events[index].ran;
}

/* ---- Work ---- */

static struct mfrp_pipeline *textured;
static struct mfcs_pipeline *mip, *fill;
static char err[256];

static struct {
    uint32_t sid, x1;
    unsigned ran;
} marks[64];
static _Atomic unsigned mark_count;
static void mark(uint32_t sid, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    (void)w, (void)h, (void)x0, (void)y0, (void)y1;
    const unsigned i = mark_count++;
    if (i < 64u) marks[i].sid = sid, marks[i].x1 = x1, marks[i].ran = ran;
}

static struct mfcs_texture texture(uint32_t handle) {
    return (struct mfcs_texture){.handle = handle,
                                 .width = 64u,
                                 .height = 64u,
                                 .pitch = 256u,
                                 .pixel_format = 80u,
                                 .kind = MFCS_TEX_2D,
                                 .layers = 1u,
                                 .levels = 1u,
                                 .gpu_clean = 1u,
                                 .no_post_sync = 1u};
}

struct target {
    uint32_t handle, sid;
    bool cpu_wrote, cpu_reads;
    const struct mfcs_texture *samples;
    const struct mfcs_buffer *tint;
    unsigned draws; /* 0: one. Each has the next texture, surface and tint buffer. */
    struct mfrp_output output;
};

static struct mfrp_pass *record(const struct target *t) {
    struct mfrp_pass_desc d = {.width = 64u, .height = 64u, .samples = 1u};
    d.color[0] = (struct mfrp_attachment){.pixel_format = 80u,
                                          .handle = t->handle,
                                          .width = 64u,
                                          .height = 64u,
                                          .pitch = 256u,
                                          .load = 2u,
                                          .store = 1u,
                                          .alias = t->sid,
                                          .gpu_clean = !t->cpu_wrote,
                                          .no_post_sync = !t->cpu_reads};
    struct mfrp_pass *pass = mfrp_pass_begin(&d, err, sizeof(err));
    if (!pass) return NULL;
    if (t->samples) mali_batch_prepare(pass);
    if (t->output.mark) mfrp_track_output(pass, t->output);
    if (!t->samples) return pass;
    static const float verts[12] = {-1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f,
                                    1.0f,  1.0f,  0.0f, 1.0f, 0.5f, 0.0f};
    static const float tint[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    struct mfrp_draw_state ds = {
        .pipeline = textured, .viewport = {0.0, 0.0, 64.0, 64.0, 0.0, 1.0}, .depth_compare = 7u};
    ds.vs.buffers[0] = (struct mfcs_buffer){.bytes = verts, .bytes_len = sizeof(verts)};
    ds.fs.buffers[0] = t->tint ? *t->tint : (struct mfcs_buffer){.bytes = tint, .bytes_len = sizeof(tint)};
    ds.fs.textures[0] = *t->samples;
    ds.fs.samplers[0] = (struct mfcs_sampler){.valid = 1u, .normalized = 1u};
    const struct mfrp_draw dr = {.primitive = 3u, .vertex_count = 3u, .instance_count = 1u};
    for (unsigned i = 0u; i < (t->draws ? t->draws : 1u); ++i) {
        if (!mfrp_draw(pass, &ds, &dr, err, sizeof(err))) {
            mfrp_pass_abort(pass);
            return NULL;
        }
        ++ds.fs.textures[0].handle;
        if (ds.fs.textures[0].surface_id) ++ds.fs.textures[0].surface_id;
        if (ds.fs.buffers[0].handle) ++ds.fs.buffers[0].handle;
    }
    return pass;
}

static int render(const struct target *t, struct mfrp_ticket *ticket) {
    struct mfrp_pass *pass = record(t);
    if (!pass) return 0;
    mfrp_enqueue(pass, ticket);
    return mfrp_pass_end(pass, NULL, err, sizeof(err));
}

static int blur(const struct mfcs_texture *from, const struct mfcs_texture *to, struct mfrp_ticket *ticket,
                bool *queued) {
    struct mfcs_bindings *b = calloc(1, sizeof(*b));
    if (!b) return 0;
    b->textures[0] = *from;
    b->textures[1] = *to;
    b->queue_behind = 1u;
    b->ticket = ticket;
    const uint32_t groups[3] = {4u, 4u, 1u}, threads[3] = {8u, 8u, 1u};
    const int ok = mfcs_dispatch(mip, b, groups, threads, NULL, err, sizeof(err));
    *queued = b->queued;
    free(b);
    return ok;
}

static int batch_pass(const struct target *t, struct mfrp_ticket *cb) {
    struct mfrp_pass *p = record(t);
    if (!p) return 0;
    mali_batch_enqueue(p, cb);
    return mfrp_pass_end(p, NULL, err, sizeof(err));
}

// Stop replay before Mesa consumes the first constant, then change the
// caller's memory after commit. Both draws and the intervening grid must
// reach the same non-producer thread, in order, with their own data.
static void (*set_cb)(struct pipe_context *, mesa_shader_stage, unsigned,
                      const struct pipe_constant_buffer *);
static void (*launch)(struct pipe_context *, const struct pipe_grid_info *);
static pthread_t replay_thread;
static int observed[3], observations;
static uint32_t kernel_input;
static bool wrong_thread;

static void capture_cb(struct pipe_context *pipe, mesa_shader_stage stage, unsigned index,
                       const struct pipe_constant_buffer *cb) {
    if (stage == MESA_SHADER_FRAGMENT && cb && cb->user_buffer && cb->buffer_size == 16) {
        pthread_mutex_lock(&gate);
        while (held)
            pthread_cond_wait(&gate_cv, &gate);
        pthread_mutex_unlock(&gate);
        if (!pthread_equal(replay_thread, pthread_self())) wrong_thread = true;
        if (observations < 3) observed[observations++] = (int)*(const float *)cb->user_buffer;
    }
    if (stage == MESA_SHADER_COMPUTE && cb && cb->user_buffer && cb->buffer_size == 16)
        memcpy(&kernel_input, cb->user_buffer, sizeof(kernel_input));
    set_cb(pipe, stage, index, cb);
}

static void capture_grid(struct pipe_context *pipe, const struct pipe_grid_info *grid) {
    if (!pthread_equal(replay_thread, pthread_self())) wrong_thread = true;
    if (observations < 3) observed[observations++] = -1;
    launch(pipe, grid);
}

static int probe_replay(void *install) {
    struct pipe_context *pipe = mali_ctx_get()->pipe;
    if (install) {
        replay_thread = pthread_self();
        set_cb = pipe->set_constant_buffer;
        launch = pipe->launch_grid;
        pipe->set_constant_buffer = capture_cb;
        pipe->launch_grid = capture_grid;
    } else {
        pipe->set_constant_buffer = set_cb;
        pipe->launch_grid = launch;
    }
    return 1;
}

static int test_replay_order(void) {
    struct mfrp_ticket cb = {0};
    CHECK(mali_gpu_call(probe_replay, &cb) && !pthread_equal(pthread_self(), replay_thread));
    struct mfcs_texture src = texture(H(4));
    float color[4] = {2, 0, 0, 1};
    const struct mfcs_buffer tint = {.bytes = color, .bytes_len = sizeof(color)};
    const struct target draw = {.handle = H(6), .samples = &src, .tint = &tint};
    hold(true);
    CHECK(batch_pass(&draw, &cb));
    mali_batch_commit(&cb);
    color[0] = 3;
    struct mfcs_bindings *b = calloc(1, sizeof(*b));
    CHECK(b);
    uint32_t params[4] = {123u, 64u, 0u, 0u};
    b->buffers[0] = (struct mfcs_buffer){.handle = H(5), .size = 4096u};
    b->buffers[1] = (struct mfcs_buffer){.bytes = params, .bytes_len = sizeof(params)};
    b->queue_behind = MALI_QUEUE_GPU_BUFFERS;
    b->ticket = &cb;
    const uint32_t one[3] = {1, 1, 1}, threads[3] = {64, 1, 1};
    CHECK(mfcs_dispatch(fill, b, one, threads, threads, err, sizeof(err)) && b->queued);
    free(b);
    CHECK(batch_pass(&draw, &cb));
    mali_batch_commit(&cb);
    color[0] = 4;
    params[0] = 456u;
    hold(false);
    CHECK(mfrp_finish(&cb) && mali_gpu_call(probe_replay, NULL));
    CHECK(kernel_input == 123u);
    CHECK(!wrong_thread && observations == 3 && observed[0] == 2 && observed[1] == -1 && observed[2] == 3);
    return 0;
}

static int test_batch(void) {
    struct mfrp_ticket cb = {0};
    const uint32_t submits = g_st.submits;
    forget_events();
    const struct target a = {.handle = H(1), .sid = 77, .cpu_wrote = true, .cpu_reads = true};
    const struct mfcs_texture src = texture(H(1)), dst = texture(H(2));
    CHECK(batch_pass(&a, &cb));
    CHECK(batch_pass(&(struct target){.handle = H(2), .samples = &src}, &cb));
    CHECK(batch_pass(&a, &cb));
    CHECK(!cb.queued && mfrp_resource_busy(H(1)) && event('C', H(1), 0u) < 0);
    mali_batch_commit(&cb);
    CHECK(mfrp_finish(&cb) && cb.queued == 1);
    CHECK(g_st.submits > submits);
    const int clean = event('C', H(1), 0u), inv = event('I', H(1), 0u);
    CHECK(clean >= 0 && inv > clean);
    CHECK(event('C', H(1), clean + 1u) < 0 && event('I', H(1), inv + 1u) < 0);
    CHECK(batch_pass(&a, &cb));
    mfrp_wait_cpu(H(1), 0);
    CHECK(cb.queued == 2 && !mfrp_resource_busy(H(1)));
    CHECK(batch_pass(&a, &cb));
    bool queued = false;
    CHECK(blur(&src, &dst, &cb, &queued) && queued && cb.queued == 4);
    CHECK(batch_pass(&(struct target){.handle = H(3), .samples = &dst}, &cb));
    CHECK(mfrp_finish(&cb) && cb.queued == 5);
    struct mfrp_ticket lost = {0}, next = {0};
    hold(true);
    CHECK(batch_pass(&a, &lost) && batch_pass(&a, &lost));
    lose_stream = 1u;
    mali_batch_commit(&lost);
    hold(false);
    CHECK(!mfrp_finish(&lost) && lost.failed);
    CHECK(batch_pass(&a, &next) && mfrp_finish(&next));
    CHECK(!mfrp_finish(&lost));
    struct mfrp_ticket self = {0};
    CHECK(batch_pass(&a, &self));
    CHECK(batch_pass(&(struct target){.handle = H(1), .samples = &src}, &self));
    CHECK(mfrp_finish(&self) && self.queued == 1);
    struct mfrp_ticket full = {0};
    for (unsigned i = 0; i < 17; ++i)
        CHECK(batch_pass(&(struct target){.handle = H(31 + i), .sid = 100 + i}, &full));
    CHECK(mfrp_finish(&full) && full.queued == 2);
    CHECK(g_st.surf_write_begins == g_st.surf_write_ends);
    return 0;
}

/* ---- Tests ---- */

/* Observe admission and mock hardware counters after replay, without waiting for GPU completion. */
static void issued(void) {
    mali_gpu_access(0, 0, 0, UINT64_MAX, true, false);
}

/* Passes and compute of one frame go on without a wait, and the CPU waits when it wants to see the result. */
static int test_frame(void) {
    struct mfrp_ticket cb = {0};
    hold(true);
    forget_events();
    uint8_t *pixels = gpu_writes(H(1), 0x11);
    (void)gpu_writes(H(2), 0x22);
    (void)gpu_writes(H(3), 0x33);
    CHECK(render(&(struct target){.handle = H(1), .cpu_wrote = true, .cpu_reads = true}, &cb) == 1);
    const struct mfcs_texture first = texture(H(1)), blurred = texture(H(2));
    bool queued = false;
    CHECK(blur(&first, &blurred, &cb, &queued) == 1 && queued);
    CHECK(render(&(struct target){.handle = H(3), .samples = &blurred}, &cb) == 1);
    CHECK(ran == 0u && cb.queued == 3u && __atomic_load_n(&cb.outstanding, __ATOMIC_ACQUIRE) == 3u);
    CHECK(mfrp_resource_busy(H(1)) && mfrp_resource_busy(H(2)) && !mfrp_resource_busy(H(9)));
    issued();
    CHECK(event('C', H(1), 0u) >= 0 && event('I', H(1), 0u) < 0);

    const pthread_t t = let_go_soon();
    mfrp_wait_cpu(H(1), 0);
    /* The last job that samples it, not only the one that draws it. */
    CHECK(pixels[0] == 0x11 && pixels[TEX_BYTES - 1u] == 0x11 && ran >= 2u);
    CHECK(ran_at(event('I', H(1), 0u)) >= 1u && ran_at(event('I', H(1), 0u)) != UINT32_MAX);
    CHECK(mfrp_finish(&cb) == 1 && ran == 3u && !cb.outstanding && !mfrp_resource_busy(H(3)));
    CHECK(!slept_locked);
    pthread_join(t, NULL);
    return 0;
}

/* The CPU copies a texture the GPU can't use in place, cleans a buffer, and Mesa reads small constants. Not
 * before a queued pass has written them. A buffer that is only read doesn't wait. */
static int test_cpu_after_write(void) {
    // The writer SID can also be recorded separately from the BO.
    struct mali_sync_set writes_only = {0}, read = {0};
    const struct mfrp_attachment color = {.handle = H(10),
                                          .pixel_format = 80,
                                          .pitch = 256,
                                          .width = 64,
                                          .height = 64,
                                          .store = 1,
                                          .gpu_clean = 1,
                                          .no_post_sync = 1};
    mali_sync_add_attachment(&writes_only, &color, 1, false, true, true);
    mali_sync_add_write_sid(&writes_only, 77);
    struct mfcs_texture other_handle = texture(H(11));
    other_handle.surface_id = 77;
    other_handle.height = 63;
    other_handle.pitch = 260;
    mali_sync_add_texture(&read, &other_handle, false);
    bool barrier = false;
    struct mali_sync_set merged = writes_only;
    CHECK(!mali_sync_merge(&merged, &read, &barrier));
    other_handle.pitch = 256;
    read = (struct mali_sync_set){0};
    mali_sync_add_texture(&read, &other_handle, false);
    barrier = false;
    CHECK(mali_sync_merge(&writes_only, &read, &barrier) && barrier);

    // Output tracking may carry the only SID for color 0. Sample it via another BO.
    const struct target writer = {.handle = H(10), .output = {.sid = 77, .handle = H(10), .mark = mark}};
    struct mfcs_texture alias = texture(H(11));
    alias.surface_id = 77;
    const struct target reader = {.handle = H(13), .samples = &alias};
    struct mfrp_ticket pair = {0};
    CHECK(batch_pass(&writer, &pair) && batch_pass(&reader, &pair) && mfrp_finish(&pair));
    CHECK(pair.queued == 1);
    alias.pitch = 260;
    alias.height = 63;
    CHECK(batch_pass(&writer, &pair) && batch_pass(&reader, &pair) && mfrp_finish(&pair));
    CHECK(pair.queued == 3);
    struct mfcs_texture staged = texture(H(11));
    staged.height = 63u;
    staged.pitch = 260u;
    struct mfrp_ticket staged_cb = {0};
    const struct target sample = {.handle = H(13), .samples = &staged};
    CHECK(batch_pass(&sample, &staged_cb) && batch_pass(&sample, &staged_cb));
    CHECK(!staged_cb.queued && mfrp_finish(&staged_cb) && staged_cb.queued == 1);
    CHECK(batch_pass(&(struct target){.handle = H(11)}, &staged_cb));
    CHECK(batch_pass(&sample, &staged_cb) && mfrp_finish(&staged_cb) && staged_cb.queued == 3);
    const struct mfcs_texture other = texture(H(12));
    const struct mfcs_buffer tint = {.handle = H(11), .size = 256u};
    const struct target users[] = {{.handle = H(13), .samples = &staged},
                                   {.handle = H(13), .samples = &other, .tint = &tint},
                                   /* nothing says that the pass before cleaned what the CPU wrote */
                                   {.handle = H(11), .cpu_wrote = true}};
    const char needs[] = {'I', 'C', 'C'};
    for (unsigned i = 0u; i < 3u; ++i) {
        struct mfrp_ticket cb = {0};
        hold(true);
        (void)gpu_writes(H(11), 0x44);
        CHECK(render(&(struct target){.handle = H(11), .cpu_wrote = i != 2u}, &cb) == 1);
        issued();
        forget_events();
        const pthread_t t = let_go_soon();
        CHECK(render(&users[i], &cb) == 1);
        issued();
        CHECK(event(needs[i], H(11), 0u) >= 0 && ran_at(event(needs[i], H(11), 0u)) >= 1u);
        CHECK(mfrp_finish(&cb) == 1 && !slept_locked);
        pthread_join(t, NULL);
    }
    struct mfrp_ticket cb = {0};
    hold(true);
    for (unsigned i = 0u; i < 2u; ++i)
        CHECK(render(&(struct target){.handle = H(13), .cpu_wrote = true, .samples = &other, .tint = &tint},
                     &cb) == 1);
    CHECK(ran == 0u && cb.outstanding == 2u); /* also drawing again to what the pass before cleaned */
    hold(false);
    CHECK(mfrp_finish(&cb) == 1);
    return 0;
}

/* The bytes of a mirror that a queued pass reads can be told from the rest of it. */
static int test_ranges(void) {
    const struct mfcs_texture tex = texture(H(21));
    const struct mfcs_buffer tint = {.handle = H(22), .size = 256u};
    struct mfrp_ticket cb = {0};
    hold(true);
    forget_events();
    struct mfrp_pass *pass =
        record(&(struct target){.handle = H(23), .cpu_wrote = true, .samples = &tex, .tint = &tint});
    CHECK(pass != NULL);
    mfrp_enqueue(pass, &cb);
    mfrp_pass_note_range(pass, H(22), 64u, 80u);
    mfrp_pass_note_range(pass, H(22), 16u, 32u);
    mfrp_pass_note_range(pass, H(23), 0u, 0u); /* what the pass writes stays in use as a whole */
    CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)) == 1);
    CHECK(!mfrp_range_busy(H(22), 24u, 24u));
    CHECK(mfrp_range_busy(H(22), 24u, 25u) && !mfrp_range_busy(H(22), 80u, 4096u) &&
          !mfrp_range_busy(H(22), 0u, 16u));
    CHECK(mfrp_range_busy(H(23), 0u, 1u) && mfrp_resource_busy(H(21)));
    mfrp_wait_range(H(22), 80u, 4096u);
    mfrp_wait_queued_access(H(21), 0u, 0);
    CHECK(ran == 0u);
    const pthread_t t = let_go_soon();
    mfrp_wait_queued_access(H(21), 0u, 1); /* the CPU will clean it */
    CHECK(ran == 1u && mfrp_finish(&cb) == 1);
    pthread_join(t, NULL);
    CHECK(cleaned(H(22), 16u, 64u) && cleaned(H(23), 0u, 0u));
    return 0;
}

/* A kernel's reads of a constant argument end with its type. */
static int test_touched(void) {
    CHECK(mfcs_pipeline_buffer_reads(fill, 0u) == UINT64_MAX && mfcs_pipeline_buffer_reads(fill, 1u) == 16u);
    CHECK(mfcs_pipeline_buffer_reads(fill, 2u) == 0u && mfcs_pipeline_buffer_reads(fill, 31u) == UINT64_MAX);
    struct mfcs_bindings *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    const uint32_t one[3] = {1u, 1u, 1u}, threads[3] = {64u, 1u, 1u};
    b->buffers[0] = (struct mfcs_buffer){.handle = H(25), .size = 4096u};
    b->buffers[1] = (struct mfcs_buffer){.handle = H(26), .offset = 48u, .size = 4048u, .touch_bytes = 16u};
    forget_events();
    CHECK(mfcs_dispatch(fill, b, one, threads, threads, err, sizeof(err)) == 1);
    CHECK(cleaned(H(25), 0u, 0u) && cleaned(H(26), 48u, 16u));
    b->buffers[1].size = 8u; /* the buffer ends before the type does */
    forget_events();
    CHECK(mfcs_dispatch(fill, b, one, threads, threads, err, sizeof(err)) == 1 && cleaned(H(26), 48u, 8u));
    b->buffers[0].handle = H(26); /* written through another binding */
    b->buffers[1].size = 4048u;
    forget_events();
    CHECK(mfcs_dispatch(fill, b, one, threads, threads, err, sizeof(err)) == 1 && cleaned(H(26), 0u, 0u));
    free(b);
    return 0;
}

/* Work in flight is bounded in number, in surfaces the kernel tracks, and in memory. */
static int test_bounds(void) {
    struct mfrp_ticket cb = {0};
    mfrp_set_depth(2u);
    hold(true);
    CHECK(render(&(struct target){.handle = H(31)}, &cb) == 1 &&
          render(&(struct target){.handle = H(32)}, &cb) == 1);
    issued();
    CHECK(ran == 0u);
    pthread_t t = let_go_soon();
    CHECK(render(&(struct target){.handle = H(33)}, &cb) == 1);
    issued();
    CHECK(ran >= 1u);
    CHECK(mfrp_finish(&cb) == 1);
    pthread_join(t, NULL);

    mfrp_set_depth(100u);
    hold(true);
    for (uint32_t i = 0u; i < 8u; ++i)
        CHECK(
            render(
                &(struct target){.handle = H(31), .sid = 100u + i, .output = {.sid = 200u + i, .mark = mark}},
                &cb) == 1);
    CHECK(render(&(struct target){.handle = H(31), .sid = 100u}, &cb) == 1 && ran == 0u);
    issued();
    t = let_go_soon();
    CHECK(render(&(struct target){.handle = H(31), .sid = 300u}, &cb) == 1);
    issued();
    CHECK(ran >= 1u);
    CHECK(mfrp_finish(&cb) == 1);
    pthread_join(t, NULL);

    /* Two copies of 4096 x 4096 texels each are 128 MB. */
    struct mfcs_texture big = texture(H(34));
    big.width = big.height = 4096u;
    big.pitch = 16388u;
    hold(true);
    CHECK(render(&(struct target){.handle = H(31), .samples = &big}, &cb) == 1 && ran == 0u);
    issued();
    t = let_go_soon();
    CHECK(render(&(struct target){.handle = H(31)}, &cb) == 1);
    issued();
    CHECK(ran >= 1u);
    CHECK(mfrp_finish(&cb) == 1 && !slept_locked);
    pthread_join(t, NULL);
    /* Two jobs fit separately, but their staged copies together exceed 64 MiB. */
    big.height = 1280u;
    hold(true);
    CHECK(render(&(struct target){.handle = H(31), .samples = &big}, &cb));
    issued();
    t = let_go_soon();
    CHECK(render(&(struct target){.handle = H(32), .samples = &big}, &cb));
    issued();
    CHECK(ran >= 1u && mfrp_finish(&cb));
    pthread_join(t, NULL);
    mfrp_set_depth(9u);
    return 0;
}

/* A buffer that goes away while the GPU uses it: nobody waits, and the GPU keeps it until the pass is done. */
static int test_free(void) {
    struct mfrp_ticket cb = {0};
    hold(true);
    CHECK(render(&(struct target){.handle = H(41)}, &cb) == 1 &&
          render(&(struct target){.handle = H(42)}, &cb) == 1);
    mfcs_invalidate_bo(H(41));
    CHECK(ran == 0u && mock_mapped(H(41)));
    CHECK(render(&(struct target){.handle = H(43)}, &cb) == 1); /* goes behind the unmap */
    CHECK(ran == 0u && mock_mapped(H(41)));
    pthread_t t = let_go_soon();
    CHECK(mfrp_reclaim() == 1 && ran == 3u); /* memory pressure: all of it is free when this returns */
    CHECK(!mock_mapped(H(41)) && !mock_mapped(H(42)) && !mock_mapped(H(43)));
    CHECK(mfrp_finish(&cb) == 1 && unmapped_streams == 0u);
    pthread_join(t, NULL);
    return 0;
}

static struct pipe_resource *import(const struct mfcs_texture *t) {
    struct mali_ctx *ctx = mali_ctx_get();
    bool in_place = false;
    mali_ctx_lock(ctx);
    struct pipe_resource *res = mali_wrap_texture_2d(ctx, t, &in_place);
    mali_ctx_unlock(ctx);
    return res;
}
static _Atomic bool released;
static void *release(void *arg) {
    mfcs_invalidate_bo(*(const uint32_t *)arg);
    released = true;
    return NULL;
}

/* A release waits until the work that names the handle is encoded, and for nothing else. The kernel may give the
 * number to other memory at once, which must not get the old import. */
static int test_release(void) {
    const struct mfcs_texture gone = texture(H(45)), later = texture(H(46)), other = texture(H(49));
    const struct mfcs_buffer unread = {.handle = H(46), .size = 256u};
    struct pipe_resource *old = import(&gone), *old_later = import(&later);
    struct mfrp_ticket cb = {0};
    mfrp_set_depth(1u);
    hold(true);
    CHECK(old && old_later && render(&(struct target){.handle = H(47)}, &cb) == 1);
    /* Behind the pass that the GPU has, and in the recording. Both say that they read nothing of the buffer. */
    for (unsigned i = 0u; i < 2u; ++i) {
        struct mfrp_pass *pass =
            record(&(struct target){.handle = H(48), .samples = &other, .tint = &unread});
        CHECK(pass != NULL);
        if (i)
            mali_batch_enqueue(pass, &cb);
        else
            mfrp_enqueue(pass, &cb);
        mfrp_pass_note_range(pass, H(46), 0u, 0u);
        CHECK(mfrp_pass_end(pass, NULL, err, sizeof(err)) == 1);
    }
    CHECK(cb.queued == 2u);
    pthread_t t;
    uint32_t handle = gone.handle;
    released = false;
    CHECK(!pthread_create(&t, NULL, release, &handle));
    for (unsigned i = 0u; i < 2000u && !released; ++i)
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    CHECK(released && ran == 0u && cb.queued == 2u); /* the recording is still open */
    pthread_join(t, NULL);
    struct pipe_resource *fresh = import(&gone);
    CHECK(fresh && fresh != old);

    t = let_go_soon();
    mfcs_invalidate_bo(later.handle);
    CHECK(ran >= 1u && cb.queued == 3u);
    pthread_join(t, NULL);
    CHECK(mfrp_finish(&cb) == 1);
    struct pipe_resource *fresh_later = import(&later);
    CHECK(fresh_later && fresh_later != old_later);
    pipe_resource_reference(&old, NULL);
    pipe_resource_reference(&old_later, NULL);
    pipe_resource_reference(&fresh, NULL);
    pipe_resource_reference(&fresh_later, NULL);
    mfrp_set_depth(9u);
    return 0;
}

/* The kernel loses the second of four passes. The first one's command buffer is fine. The passes behind go down
 * with the group, and each tells its own command buffer. The next one works. */
static int test_loss(void) {
    struct mfrp_ticket cb[5];
    memset(cb, 0, sizeof(cb));
    const uint32_t groups = groups_made;
    hold(true);
    mark_count = 0u;
    for (uint32_t i = 0u; i < 4u; ++i)
        CHECK(render(&(struct target){.handle = H(51u + i),
                                      .output = {.sid = 51u + i, .width = 64u, .height = 64u, .mark = mark}},
                     &cb[i]) == 1);
    issued();
    CHECK(mark_count == 4u); /* the pictures change from now on */
    mfcs_invalidate_bo(H(52));
    lose_stream = 2u;
    hold(false);
    for (unsigned i = 0u; i < 4u; ++i)
        CHECK(mfrp_finish(&cb[i]) == (i == 0u));
    CHECK(mark_count == 8u && marks[4].sid == 51u && marks[4].x1 == 64u);
    for (unsigned i = 1u; i < 4u; ++i)
        CHECK(marks[4u + i].sid == 51u + i && marks[4u + i].x1 == 0u);
    CHECK(ran == 2u && malum_drm_idle() == 0 && !mock_mapped(H(52))); /* its memory comes back all the same */

    CHECK(render(&(struct target){.handle = H(55)}, &cb[4]) == 1 && mfrp_finish(&cb[4]) == 1);
    CHECK(groups_made > groups && !mali_ctx_get()->failed &&
          ran > 2u); /* a new group starts with a stream of its own */
    CHECK(!mfrp_finish(&cb[1]) && mfrp_finish(&cb[0]) == 1);

    /* One that is waited for, behind a queued one that is lost. */
    struct mfrp_ticket lost = {0};
    hold(true);
    CHECK(render(&(struct target){.handle = H(51)}, &lost) == 1);
    lose_stream = 1u;
    pthread_t t = let_go_soon();
    CHECK(render(&(struct target){.handle = H(52)}, NULL) == 0 && !mfrp_finish(&lost));
    CHECK(render(&(struct target){.handle = H(52)}, NULL) == 1);
    pthread_join(t, NULL);
    return 0;
}

/* Another process sees "written" when the picture is finished, not when it is queued, and we don't draw over or
 * read what it draws. */
static int test_shared_surface(void) {
    struct mfrp_ticket cb = {0};
    hold(true);
    forget_events();
    CHECK(render(&(struct target){.handle = H(61), .sid = 61u, .cpu_reads = true}, &cb) == 1);
    issued();
    CHECK(event('?', 61u, 0u) >= 0 && event('B', 61u, 0u) >= 0 && event('E', 61u, 0u) < 0 &&
          event('W', 61u, 0u) < 0);
    /* Reading our own unfinished picture takes no wait, and asking the kernel would be one. */
    struct mfcs_texture own = texture(H(61));
    own.surface_id = 61u;
    const unsigned from = event_count;
    CHECK(render(&(struct target){.handle = H(62), .samples = &own}, &cb) == 1 && ran == 0u);
    issued();
    CHECK(event('?', 61u, from) < 0 && event('W', 61u, from) < 0);
    const pthread_t t = let_go_soon();
    CHECK(mfrp_finish(&cb) == 1);
    const int inv = event('I', H(61), 0u), end = event('E', 61u, 0u);
    CHECK(inv >= 0 && end > inv && ran_at(inv) >= 1u);
    pthread_join(t, NULL);

    /* The other process is drawing: we wait, but not with the context locked. */
    forget_events();
    surfaces_busy = 1;
    CHECK(render(&(struct target){.handle = H(62), .samples = &own}, &cb) == 1);
    issued();
    CHECK(event('W', 61u, 0u) >= 0 && !waited_locked && event('?', 61u, 0u) >= 0);
    /* It never finishes: the pass fails, and leaves nothing marked as written. */
    CHECK(mfrp_finish(&cb));
    reject_wait = true;
    const uint32_t before = g_st.run_fragment;
    struct mfrp_ticket rejected = {0};
    CHECK(render(&(struct target){.handle = H(61), .sid = 61u}, &rejected));
    CHECK(!mfrp_finish(&rejected) && g_st.run_fragment == before);
    mark_count = 0u;
    CHECK(!render(&(struct target){.handle = H(61),
                                   .sid = 61u,
                                   .output = {.sid = 61u, .width = 64u, .height = 64u, .mark = mark}},
                  NULL));
    CHECK(mark_count == 1u && marks[0].sid == 61u && !marks[0].x1);
    reject_wait = false;
    CHECK(mfrp_finish(&cb) == 1 && g_st.surf_write_begins == g_st.surf_write_ends);
    return 0;
}

/* A picture made of many layers. The kernel looks at no more than 32 surfaces per call. */
static int test_crowded(void) {
    struct mfrp_ticket cb = {0};
    struct mfcs_texture layer = texture(H(300));
    layer.surface_id = 300u;
    const struct target layers = {.handle = H(61), .sid = 61u, .samples = &layer, .draws = 40u};
    forget_events();
    surfaces_busy = 1;
    CHECK(batch_pass(&layers, &cb) == 1 && mfrp_finish(&cb) == 1 && cb.queued == 1u && !waited_locked);
    for (uint32_t sid = 300u; sid < 340u; ++sid)
        CHECK(event('?', sid, 0u) >= 0 && event('W', sid, 0u) >= 0);

    layer = texture(H(300));
    const struct mfcs_buffer tint = {.handle = H(400), .size = 256u};
    const struct target buffers = {.handle = H(61), .samples = &layer, .tint = &tint, .draws = 140u};
    forget_events();
    CHECK(batch_pass(&buffers, &cb) == 1 && mfrp_finish(&cb) == 1 && cb.queued == 2u);
    for (uint32_t i = 0u; i < 140u; ++i)
        CHECK(event('C', H(400u + i), 0u) >= 0);
    CHECK(g_st.surf_write_begins == g_st.surf_write_ends);
    return 0;
}

/* A texture with levels as the plug-in allocates it (newTextureWithDescriptor:). */
static struct mfcs_texture chain(uint32_t handle, uint32_t format, uint32_t w, uint32_t h, uint32_t levels) {
    const enum pipe_format pf = mali_mtl_to_pipe_format(format);
    struct mfcs_texture t = texture(handle);
    t.pixel_format = format;
    t.width = w;
    t.height = h;
    t.levels = levels;
    uint32_t at = t.offset;
    for (uint32_t l = 0u; l < levels; ++l) {
        t.level_offset[l] = at;
        t.level_pitch[l] = (util_format_get_stride(pf, u_minify(w, l)) + 63u) & ~63u;
        at += t.level_pitch[l] * util_format_get_nblocksy(pf, u_minify(h, l));
    }
    t.pitch = t.level_pitch[0];
    return t;
}

/* QuartzCore's blur draws into the levels of a texture and then samples all of them. The GPU has to see each
 * level where the plug-in put it, and then no copy and no wait are needed. */
static int test_mip_chain(void) {
    static const struct {
        uint32_t format, w, h, levels;
    } shapes[] = {{80u, 64u, 64u, 7u},
                  {115u, 333u, 187u, 9u},
                  {10u, 1u, 37u, 6u},
                  {25u, 130u, 3u, 8u},
                  {204u, 70u, 50u, 7u}};
    struct mali_ctx *ctx = mali_ctx_get();
    for (unsigned i = 0u; i < sizeof(shapes) / sizeof(shapes[0]); ++i) {
        struct mfcs_texture t =
            chain(H(90u + i), shapes[i].format, shapes[i].w, shapes[i].h, shapes[i].levels);
        uint64_t bytes = 0u;
        bool in_place = false;
        CHECK(!mali_texture_staged(&t, &bytes));
        mali_ctx_lock(ctx);
        struct pipe_resource *res = mali_wrap_texture_2d(ctx, &t, &in_place);
        CHECK(res && in_place && res->last_level == t.levels - 1u);
        for (uint32_t l = 0u; l < t.levels; ++l) {
            uint64_t at = 0u, pitch = 0u;
            CHECK(ctx->screen->resource_get_param(ctx->screen, ctx->pipe, res, 0u, 0u, l,
                                                  PIPE_RESOURCE_PARAM_OFFSET, 0u, &at) &&
                  at == t.level_offset[l]);
            CHECK(ctx->screen->resource_get_param(ctx->screen, ctx->pipe, res, 0u, 0u, l,
                                                  PIPE_RESOURCE_PARAM_STRIDE, 0u, &pitch) &&
                  pitch == t.level_pitch[l]);
        }
        pipe_resource_reference(&res, NULL);
        /* Level 0 of the same memory is another texture. */
        const struct mfcs_texture base = chain(t.handle, t.pixel_format, t.width, t.height, 1u);
        res = mali_wrap_texture_2d(ctx, &base, &in_place);
        CHECK(res && in_place && res->last_level == 0u);
        pipe_resource_reference(&res, NULL);
        mali_ctx_unlock(ctx);
        t.level_offset[t.levels - 1u] += 64u;
        CHECK(mali_texture_staged(&t, &bytes) && bytes);
    }

    struct mfrp_ticket cb = {0};
    const struct mfcs_texture all = chain(H(96), 80u, 128u, 128u, 3u);
    struct mfcs_texture one = texture(H(96)); /* level 1, as a view of it */
    one.offset = all.level_offset[1];
    const struct mfcs_texture from = texture(H(97));
    hold(true);
    bool queued = false;
    CHECK(blur(&from, &one, &cb, &queued) == 1 && queued);
    CHECK(render(&(struct target){.handle = H(98), .samples = &all}, &cb) == 1);
    const struct mfcs_texture to = texture(H(99));
    CHECK(blur(&all, &to, &cb, &queued) == 1 && queued && ran == 0u && cb.queued == 3u);
    hold(false);
    CHECK(mfrp_finish(&cb) == 1);
    return 0;
}

/* What the caller reads as soon as the call returns is there. */
static int test_synchronous(void) {
    struct mfrp_ticket cb = {0};
    uint64_t samples = 0u, us = 0u;
    hold(false);
    struct mfrp_pass *pass = record(&(struct target){.handle = H(81)});
    CHECK(pass && mfrp_pass_count(pass, 0u));
    mfrp_pass_counts(pass, &samples, 1u);
    mfrp_enqueue(pass, &cb);
    CHECK(mfrp_pass_end(pass, &us, err, sizeof(err)) == 1 && !cb.queued);

    struct mfcs_bindings *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    uint32_t params[4] = {0x12345678u, 64u, 0u, 0u};
    b->buffers[0] = (struct mfcs_buffer){.handle = H(82), .size = 4096u};
    b->buffers[1] = (struct mfcs_buffer){.bytes = params, .bytes_len = sizeof(params)};
    b->queue_behind = 1u;
    b->ticket = &cb;
    const uint32_t one[3] = {1u, 1u, 1u}, threads[3] = {64u, 1u, 1u};
    CHECK(mfcs_dispatch(fill, b, one, threads, threads, err, sizeof(err)) == 1 && !b->queued && !cb.queued);
    free(b);

    struct mfcs_texture from = texture(H(83)), to = texture(H(84));
    to.pitch = 260u; /* staged: the result is copied back */
    to.height = 63u;
    bool queued = true;
    CHECK(blur(&from, &to, &cb, &queued) == 1 && !queued);
    mfrp_set_async(0);
    CHECK(render(&(struct target){.handle = H(81)}, &cb) == 1 && !cb.queued);
    mfrp_set_async(1);
    return 0;
}

static void *worker(void *arg) {
    const uint32_t base = (uint32_t)(uintptr_t)arg;
    for (uint32_t i = 0u; i < 60u; ++i) {
        struct mfrp_ticket cb = {0};
        const struct mfcs_texture a = texture(H(base)), b = texture(H(base + 1u + i % 3u));
        struct target t = {
            .handle = H(base), .sid = base, .cpu_wrote = i % 4u == 0u, .cpu_reads = i % 2u == 0u};
        bool queued;
        if ((i % 2 ? batch_pass(&t, &cb) : render(&t, &cb)) != 1 || blur(&a, &b, &cb, &queued) != 1)
            return "encode";
        t = (struct target){.handle = H(base + 5u), .samples = &b};
        if (render(&t, &cb) != 1) return "encode";
        if (i % 5u == 0u) mfrp_wait_cpu(H(base), 0);
        if (i % 7u == 0u) mfcs_invalidate_bo(H(base + 1u + i % 3u));
        if (i % 11u == 0u) (void)mfrp_reclaim();
        if (i % 13u == 0u && render(&t, NULL) != 1) return "synchronous";
        if (!mfrp_finish(&cb) || cb.outstanding) return "finish";
    }
    return NULL;
}
static int test_threads(void) {
    pthread_t t[2];
    void *why[2] = {"start", "start"};
    for (uintptr_t i = 0u; i < 2u; ++i)
        CHECK(!pthread_create(&t[i], NULL, worker, (void *)(100u + 20u * i)));
    for (unsigned i = 0u; i < 2u; ++i)
        pthread_join(t[i], &why[i]);
    for (unsigned i = 0u; i < 2u; ++i)
        if (why[i]) fprintf(stderr, "thread %u: %s: %s\n", i, (const char *)why[i], err);
    CHECK(!why[0] && !why[1] && g_st.surf_write_begins == g_st.surf_write_ends && unmapped_streams == 0u);
    return 0;
}

static uint8_t *load(const char *path, size_t *size) {
    uint8_t *data = read_file_all(path, size);
    if (!data) fprintf(stderr, "cannot read %s\n", path);
    return data;
}

int main(int argc, char **argv) {
    CHECK(argc >= 3);
    size_t vs_size = 0u, fs_size = 0u;
    uint8_t *vs = load(argv[1], &vs_size), *fs = load(argv[2], &fs_size);
    CHECK(vs && fs);
    CHECK(mfcs_init(0u) == 1);

    struct mfrp_pipeline_desc pd = {.vs_bitcode = vs,
                                    .vs_size = vs_size,
                                    .vs_name = "vs_main",
                                    .fs_bitcode = fs,
                                    .fs_size = fs_size,
                                    .fs_name = "fs_tex",
                                    .sample_count = 1u,
                                    .rasterization_enabled = 1u,
                                    .has_vertex_desc = 1u};
    pd.color[0] = (struct mfrp_color_desc){.pixel_format = 80u, .write_mask = 15u};
    pd.attr[0] = (struct mfrp_vertex_attr){.format = 29u};
    pd.attr[1] = (struct mfrp_vertex_attr){.format = 29u, .offset = 8u};
    pd.layout[0] = (struct mfrp_vertex_layout){.stride = 16u, .step_function = 1u, .step_rate = 1u};
    textured = mfrp_pipeline_create(&pd, err, sizeof(err));
    mip = mfcs_pipeline_create(kMfcsMipAir, sizeof(kMfcsMipAir), MFCS_MIP_KERNEL, NULL, err, sizeof(err));
    fill = mfcs_pipeline_create(kMfcsFillAir, sizeof(kMfcsFillAir), MFCS_FILL_KERNEL, NULL, err, sizeof(err));
    CHECK(textured && mip && fill);
    /* Compiles everything while the GPU still answers at once. */
    const struct mfcs_texture warm = texture(H(1));
    CHECK(render(&(struct target){.handle = H(2), .samples = &warm}, NULL) == 1);

    gpu_runs = gpu_stream;
    on_kernel_sync = note_event;
    mfrp_set_async(1);
    mfrp_set_depth(9u);
    static const struct {
        const char *name;
        int (*run)(void);
    } tests[] = {
        {"replay order", test_replay_order},
        {"frame", test_frame},
        {"cpu after write", test_cpu_after_write},
        {"ranges", test_ranges},
        {"touched", test_touched},
        {"bounds", test_bounds},
        {"free", test_free},
        {"release", test_release},
        {"loss", test_loss},
        {"shared surface", test_shared_surface},
        {"crowded", test_crowded},
        {"synchronous", test_synchronous},
        {"mip chain", test_mip_chain},
        {"threads", test_threads},
        {"batch", test_batch},
    };
    for (unsigned i = 0u; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        const int bad = tests[i].run();
        printf("%-16s %s%s%s\n", tests[i].name, bad ? "FAILED" : "ok", bad && err[0] ? ": " : "",
               bad ? err : "");
        fflush(stdout);
        if (bad) return 1; /* the GPU may still be held */
        err[0] = 0;
    }
    mfrp_pipeline_destroy(textured);
    mfcs_pipeline_destroy(mip);
    mfcs_pipeline_destroy(fill);
    free(vs);
    free(fs);
    printf("ALL PASS: async\n");
    return 0;
}
