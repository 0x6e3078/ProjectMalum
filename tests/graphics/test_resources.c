#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <CommonCrypto/CommonDigest.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

// The plug-in talks to a simulated user client. The resident code and
// indirect streams are the only mappings accessed in this test.
static _Alignas(64) uint8_t shaders[65536], uniforms[1024];
static unsigned allocations, fail_create, fail_map, freed, syncs, synced[16];
static uint32_t dispatch[8];
static bool fail_dispatch, clear_mode;
static unsigned cleared, batches;
#include "../../drivers/v3d71/v3d_jobs.h"

static int scalar(unsigned method, const uint64_t *input, unsigned n, uint64_t *out, uint32_t *count) {
    assert(n == 1);
    const unsigned kib[] = {64, 2048, 256, 1024, 256, 2048, 4096};
    switch (method) {
    case 2:
        if (clear_mode) {
            assert(allocations < 3 && *input == (allocations ? 256 : 64) * 1024);
        } else {
            assert(allocations < 7 && *input == kib[allocations] * 1024);
        }
        assert(*count == 3);
        if (++allocations == fail_create) return -1;
        out[0] = allocations;
        out[1] = allocations << 24;
        out[2] = *input;
        return 0;
    case 3: freed = *input; return 0;
    case 7: assert(syncs < 16); synced[syncs++] = *input; return 0;
    case 8:
        assert(*count == 3);
        out[0] = 51;
        out[1] = 0x5000000;
        out[2] = 4096;
        return *input == 15 ? 0 : -1;
    default: assert(false); return -1;
    }
}

static int mapping(unsigned handle, mach_vm_address_t *address, unsigned flags) {
    assert(flags == (clear_mode ? kIOMapAnywhere : 0x301));
    *address = (uintptr_t)(handle == 1 ? shaders : uniforms);
    return handle == fail_map ? -1 : 0;
}

static int method(unsigned selector, const void *input, size_t size, uint64_t *time, uint32_t *count) {
    if (selector == MALUM_SUBMIT_BATCH) {
        const MalumClBatch *batch = input;
        assert(size == sizeof *batch && *count == 1);
        assert(batch->post_sync_count == 1 && batch->post_sync_handles[0] == (batches < 2 ? 10 : 11));
        assert(batch->pre_sync_count == (batches == 0 ? 28 : batches == 1 ? 5 : 6));
        *time = 17;
        ++batches;
        return fail_dispatch ? -1 : 0;
    }
    if (selector == MALUM_SUBMIT_CL) {
        assert(clear_mode && size == sizeof(MalumClJob) && *count == 1);
        const MalumClJob *job = input;
        assert(!job->bcl_start && !job->bcl_end && !job->qma && !job->qms && !job->qts);
        assert(job->rcl_start == 0x1000100 && job->rcl_end > job->rcl_start);
        assert(shaders[job->rcl_end - 0x1000000 - 1] == 13);
        assert(shaders[0] == 125 && shaders[1] == 26 && shaders[2] == 29);
        assert(shaders[256] == 121 && shaders[270] == 0x11 && shaders[273] == 0x44);
        ++cleared;
        *time = 250000;
        return fail_dispatch ? -1 : 0;
    }
    assert(selector == 6 && size == sizeof dispatch && *count == 1);
    memcpy(dispatch, input, size);
    *time = 9;
    return fail_dispatch ? -1 : 0;
}

#define IOConnectCallScalarMethod(c, s, p, n, o, count) scalar(s, p, n, o, count)
#define IOConnectMapMemory64(c, h, task, a, sz, f) ((void)(sz), mapping(h, a, f))
#define IOConnectCallMethod(c, s, a, b, p, n, t, count, ...) method(s, p, n, t, count)
#include "desktop_gpu.h"
#include "renderer/compute.h"

static void verify_upload(void) {
    unsigned end = 0;
    const unsigned count = sizeof malum_uploads / sizeof *malum_uploads;
    assert(count == 29);
    for (unsigned i = 0; i < count; ++i) {
        const MalumUpload range = malum_uploads[i];
        unsigned start = range.first_word * 8;
        assert(start == ((end + 63) & ~63u));
        for (; end < start; ++end) assert(shaders[end] == 0xcd);
        end = start + range.count * 8;
        assert(end <= sizeof shaders && end >= start + 16);
        assert(!memcmp(shaders + start, malum_code + range.first_word, end - start));
        for (unsigned j = end - 16; j < end; ++j) assert(!shaders[j]);
    }
    assert(end == sizeof malum_code);
    uint8_t before[sizeof malum_code];
    memset(before, 0xab, sizeof before);
    assert(!malum_upload_programs((MalumGpuBuffer){.cpu = before, .size = end - 1}));
    for (unsigned i = 0; i < sizeof before; i++) assert(before[i] == 0xab);
}

// Use fixed GPU addresses and nonzero padding to detect displaced code,
// stale data and accidental writes between adjacent programs.
static void fingerprint(const void *bytes, unsigned size, const char *expected) {
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes, size, hash);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (unsigned i = 0; i < sizeof hash; ++i) snprintf(hex + 2 * i, 3, "%02x", hash[i]);
    assert(!strcmp(hex, expected));
}

static void pipeline_test(MalumRenderer ctx) {
    static _Alignas(64) uint8_t streams[MALUM_PIPELINE_COUNT][2048];
    const unsigned pipelines[] = {
        MALUM_QUAD_SOLID, MALUM_QUAD_BGRA, MALUM_QUAD_HALF,
        MALUM_QUAD_XR, MALUM_QUAD_MASK, MALUM_QUAD_SAMPLER,
        MALUM_MESH_LIT, MALUM_MESH_TEXTURE, MALUM_MESH_SAMPLER,
    };
    uint32_t values[44];
    for (unsigned i = 0; i < 44; ++i) values[i] = 1001 + i;
    memset(streams, 0x55, sizeof streams);
    _Static_assert(sizeof pipelines / sizeof *pipelines == MALUM_PIPELINE_COUNT, "Missing pipeline test");
    for (unsigned i = 0; i < MALUM_PIPELINE_COUNT; ++i) {
        const bool mesh = pipelines[i] >= MALUM_MESH_LIT;
        ctx.binning = (MalumGpuBuffer){4, 0x4000000, 1024, streams[i]};
        ctx.indirect = (MalumGpuBuffer){6, 0x6000000, 1024, streams[i] + 1024};
        assert(malum_begin_pass(&ctx, (MalumRenderTarget){0x9000000, 10, 1920, 1080, 7680, 0, true, mesh}));
        const MalumDraw draw = {
            .pipe = pipelines[i], .layout = mesh ? &malum_mesh : &malum_quad,
            .vertex = 0x7000100, .limit = 6, .count = 6, .blend = i % 3,
            .cull = i & 1, .depth = mesh, .write_depth = mesh,
            .bindings = {values, {0xa000000, 0xb000000, 0xc000000}},
        };
        assert(malum_draw(&ctx, draw));
    }
    fingerprint(shaders, sizeof shaders, "694e99a8ab65de7f940e4a299fce03b227edf0b8334cae61e52e0df4a8f5a281");
    fingerprint(streams, sizeof streams, "7b37427335f1532d2767b61fee428cf7076ac3d1ee84ea68efa3d283913f3fc6");
}

static void desktop_test(MalumRenderer *ctx) {
    static _Alignas(64) uint8_t buffers[4][32768];
    MalumGpuBuffer *mapped[] = {&ctx->binning, &ctx->rendering, &ctx->indirect, &ctx->vertices};
    for (unsigned i = 0; i < 4; ++i) {
        mapped[i]->cpu = buffers[i];
        mapped[i]->size = sizeof buffers[i];
    }
    fail_dispatch = false;
    MalumDesktopPass pass = {.engine = ctx};
    MalumBitmap target = {.format = 80, .pitch = 7680, .width = 1920, .height = 1080};
    MalumLayer area = {0, 0, target.width, target.height};
    MalumClip clip = {0, 0, target.width, target.height};
    MalumDesktopInput input;
    assert(malum_desktop_input(&input, target, (MalumCoverage){0}, target, area));
    for (unsigned i = 0; i < 25; ++i) {
        assert(malum_desktop_draw(&pass, target, 0x9000000, 10, &input, 0xa000000, 20+i, area, clip));
        assert(pass.active && ctx->pass.active && !ctx->pass.target.load && batches == i / 24);
    }
    assert(ctx->pass.draws == 1 && pass.elapsed == 17);
    clip.left = 1;
    assert(malum_desktop_draw(&pass, target, 0xb000000, 11, &input, 0xa000000, 20, area, clip));
    assert(ctx->pass.target.load && batches == 2 && pass.elapsed == 34);
    fail_dispatch = true;
    malum_desktop_flush(&pass);
    assert(batches == 3 && pass.elapsed == 34 && !ctx->pass.active && !pass.active);
}

static void clear_test(void) {
    MalumClearState state = {0};
    clear_mode = true;
    fail_dispatch = false;
    allocations = syncs = cleared = 0;
    fail_create = 2;
    const MalumRenderTarget output = {0x700000, 42, 640, 480, 2560, 0x44332211, false, false};
    double seconds = 1;
    assert(!malum_clear(&state, 1, output, &seconds));
    assert(!cleared && !syncs && seconds == 1);
    assert(malum_clear(&state, 1, output, &seconds));
    assert(syncs == 2 && synced[0] == 1 && synced[1] == 42 && seconds == 1.25);
    assert(allocations == 3 && state.tiles.handle == 3 && cleared == 1);
    fail_dispatch = true;
    assert(!malum_clear(&state, 1, output, &seconds));
    assert(state.disabled && seconds == 1.25 && syncs == 3 && synced[2] == 1);
    assert(!malum_clear(&state, 1, output, &seconds));
    assert(syncs == 3 && cleared == 2 && allocations == 3);
}

int main(void) {
    MalumRenderer ctx;
    MalumGpuInfo info = {.ver = 71};
    assert(!malum_initialize(&ctx, 1, &info) && !allocations);
    info.iprev = 7;
    assert(!malum_initialize(&ctx, 0, &info) && !ctx.initialized && !allocations);
    for (unsigned i = 1; i <= 7; ++i) {
        allocations = freed = fail_map = 0;
        fail_create = i;
        assert(!malum_initialize(&ctx, 1, &info) && !ctx.initialized);
        assert(allocations == i && freed == 0);
        fail_create = allocations = 0;
        fail_map = i;
        assert(!malum_initialize(&ctx, 1, &info) && !ctx.initialized);
        assert(allocations == i && freed == i);
    }
    fail_map = allocations = 0;
    memset(shaders, 0xcd, sizeof shaders);
    assert(malum_initialize(&ctx, 1, &info) && allocations == 7 && ctx.initialized);
    assert(syncs == 1 && synced[0] == 1);
    pipeline_test(ctx);
    verify_upload();
    uint32_t handle = 0, address = 0;
    assert(!malum_import(1, 16, &handle, &address) && !handle && !address);
    assert(malum_import(1, 15, &handle, &address) && handle == 51 && address == 0x5000000);
    ctx.indirect.size = sizeof uniforms;
    ctx.pass.indirect_bytes = 900;
    const uint32_t constants[] = {13, 17}, handles[] = {11, 12, 13};
    const MalumBindings bindings = {constants, {0x3000, 0x4000, 0x5000}};
    uint64_t time = 0;
    assert(malum_compute(&ctx, true, bindings, 8, handles, &time));
    assert(time == 9 && ctx.stats.dispatches == 1 && ctx.stats.microseconds == 9 && ctx.pass.indirect_bytes == 900);
    const unsigned order[] = {1, 6, 11, 12, 13, 11};
    assert(syncs == 6 && !memcmp(synced, order, sizeof order));
    assert(dispatch[0] == 0x80000 && dispatch[1] == 0x10000 && dispatch[2] == 0x10000);
    assert(dispatch[3] == 0x04f03140 && dispatch[4] == 32);
    assert(dispatch[5] == 0x1002a01 && dispatch[6] == 0x6000000 && !dispatch[7]);
    ctx.pass.indirect_bytes = 128;
    fail_dispatch = true;
    time = 0;
    assert(!malum_compute(&ctx, false, bindings, 1, handles, &time));
    assert(syncs == 8 && synced[6] == 6 && synced[7] == 11);
    assert(dispatch[5] == 0x1002b41);
    assert(dispatch[6] == 0x6000080 && ctx.pass.indirect_bytes == 128);
    assert(!time && ctx.stats.dispatches == 1 && ctx.stats.microseconds == 9);
    desktop_test(&ctx);
    clear_test();
    puts("PASS V3D clears, mappings, shader uploads, imports, compute dispatch and synchronization");
}
