// Exercise the fixed-function Metal path with simulated GPU addresses.
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "desktop_gpu.h"
#include "renderer/texture.h"
#include "encoder/mesh.h"

static uint8_t commands[256];
static _Alignas(32) uint32_t data[256];
static const uint32_t constants[44] = { 0x1234, 0x5678 };

static MalumRenderer context(void) {
    memset(data, 0xcc, sizeof data);
    memset(commands, 0xcc, sizeof commands);
    return (MalumRenderer){
        .pass.active = 1,
        .programs.gpuVa = 0x10000,
        .indirect = { 1, 0x500000, sizeof data, (uint8_t *)data },
        .pass.binning = { commands, commands, 0x200000, sizeof commands },
    };
}

static void test_draw(unsigned width) {
    MalumRenderer ctx = context();
    MalumDraw draw = {
        .pipe = MALUM_MESH_SAMPLER, .layout = &malum_mesh, .vertex = 0x220000,
        .first = 5, .count = 9, .limit = 14, .index_width = width,
        .index = 0x300000, .index_bytes = 512, .blend = 1,
        .bindings = { constants, { 0x330000, 0x440000 } },
    };
    assert(malum_draw(&ctx, draw));
    assert(ctx.pass.draws == 1 && ctx.pass.indirect_bytes == 544);
    // Clockwise triangles, depth always, premultiplied alpha, four attributes.
    const uint8_t state[] = {
        0x60, 7, 0x70, 0x88, 0x53, 1, 0x54, 0x10, 7, 0x71, 1, 0x40, 0xc4, 1, 0x50, 0
    };
    assert(!memcmp(commands, state, sizeof state));
    const uint8_t *tail = commands + sizeof state;
    if (width) {
        const uint8_t indexed[] = { 0x2c, 0, 0, 0x30, 0, 0, 2, 0, 0,
                                    0x20, width == 4 ? 0x84 : 0x44, 9, 0, 0, 0, 0, 0, 0, 0 };
        assert(!memcmp(tail, indexed, sizeof indexed));
        assert(ctx.pass.binning.cur == tail + sizeof indexed);
    } else {
        const uint8_t array[] = { 0x24, 4, 9, 0, 0, 0, 5, 0, 0, 0 };
        assert(!memcmp(tail, array, sizeof array));
        assert(ctx.pass.binning.cur == tail + sizeof array);
    }
    const unsigned offsets[] = { 0, 12, 24, 40 };
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t *attribute = data + 480 / 4 + 4 * i;
        assert(attribute[0] == draw.vertex + offsets[i]);
        assert(attribute[2] == 48 && attribute[3] == draw.limit);
    }
    assert(!malum_draw(&ctx, draw)); // less than 256 bytes left in the CL
    assert(ctx.pass.draws == 1 && ctx.pass.indirect_bytes == 544);

    ctx = context();
    ctx.indirect.size = 543;
    assert(!malum_draw(&ctx, draw));
    assert(ctx.pass.indirect_bytes == 448 && ctx.pass.binning.cur == commands && !ctx.pass.draws);
    draw.index_width = 2;
    draw.index = 0;
    ctx = context();
    assert(!malum_draw(&ctx, draw) && !ctx.pass.indirect_bytes);
}

static void test_compute(void) {
    MalumRenderer ctx = context();
    const MalumBindings bindings = { constants, { 10, 11, 12 } };
    ctx.pass.indirect_bytes = 1;
    assert(malum_uniforms(&ctx, &malum_cs_saxpy_f32, &bindings) == 0x500004);
    const uint32_t expected[] = { 0xffff, 0, 26, 0x1234, 0x5678, 12, 11, 12, 10, 0 };
    assert(!memcmp(data + 1, expected, sizeof expected));
    assert(ctx.pass.indirect_bytes == 48 && data[11] == 0xcccccccc);
}

static void test_textures(void) {
    assert(!malum_mip_count(1920, 1080));
    assert(!malum_mip_count(256, 16));
    assert(malum_mip_count(4096, 2048) == 6);
    MalumTexture t = malum_texture(512, 256, malum_mip_count(512, 256));
    MalumSurface s = malum_surface(t);
    assert(t.last_level == 4 && t.xor_rows && t.rows == 32);
    assert(s.base == 176128 && s.bytes == 704512);
    MalumTfuJob req = malum_transfer(t, 0x400000, 0x456000, 512);
    assert(req.ioc == 0x207040 && req.ios == 0x01000200);
    assert(req.icfg == 0x40000 && req.iis == 512);
    assert(req.ioa == 0x456000 && req.iia == 0x400000);

    // Narrow surface with a partial last block row and three smaller levels.
    t = malum_texture(8, 514, 3);
    s = malum_surface(t);
    assert(!t.xor_rows && t.rows == 65);
    assert(s.base == 8192 && s.bytes == 78848);
    MalumRenderer ctx = context();
    uint32_t image = 0, filter = 0;
    ctx.pass.indirect_bytes = 3;
    ctx.indirect.size = 95;
    assert(!malum_sampler(&ctx, t, 0x456000, true, true, false, &image, &filter));
    assert(ctx.pass.indirect_bytes == 32 && !image && !filter);
    ctx.indirect.size = 96;
    assert(malum_sampler(&ctx, t, 0x456000, true, true, false, &image, &filter));
    assert(ctx.pass.indirect_bytes == 96 && image == 0x500020 && filter == 0x500040);
    const uint8_t expected[] = {
        0, 0x60, 0x45, 0, 1, 0, 0, 0x20, 0, 2, 0x42, 0, 0x40, 0xa8, 0xb1, 3, 0x40
    };
    const uint8_t sampling[] = { 8, 0, 0, 0x30, 0, 0, 0x40, 0x60 };
    assert(!memcmp(data + 8, expected, sizeof expected));
    assert(!memcmp(data + 16, sampling, sizeof sampling));
}

static void test_pass(void) {
    for (unsigned x = 1; x <= 256; x++) {
        for (unsigned y = 1; y <= 256; y++) {
            for (unsigned limit = 255; limit <= 256; limit++) {
                const MalumGrid grid = malum_grid(x, y, limit);
                assert(grid.columns <= 255 && grid.rows <= 255);
                assert(grid.columns * grid.rows <= limit);
                assert(grid.width * grid.columns >= x && grid.height * grid.rows >= y);
                assert((grid.columns - 1) * grid.width < x && (grid.rows - 1) * grid.height < y);
                assert(grid.height == grid.width || grid.height == grid.width + 1);
            }
        }
    }
    assert(malum_grid(16, 16, 256).rows == 16);
    assert(malum_grid(16, 16, 255).rows == 8);
    uint8_t render[1536];
    MalumRenderer ctx = context();
    ctx.initialized = 1;
    ctx.binning = (MalumGpuBuffer){1, 0x100000, sizeof commands, commands};
    ctx.rendering = (MalumGpuBuffer){2, 0x200000, sizeof render, render};
    ctx.indirect.handle = 3;
    ctx.vertices.handle = 4;
    ctx.tiles.gpuVa = 0xa00000;
    ctx.tile_state.gpuVa = 0xc00000;
    assert(malum_begin_pass(&ctx, (MalumRenderTarget){0x700000, 0, 1024, 1024, 4096, 0, false, false}));
    uint8_t *clip = ctx.pass.binning.cur;
    malum_clip(&ctx, 1021, 1022, UINT32_MAX, UINT32_MAX);
    const uint8_t clipped[] = { 0xfd, 3, 0xfe, 3, 3, 0, 2, 0 };
    assert(!memcmp(clip + 1, clipped, sizeof clipped));
    const MalumClBatch clear = malum_batch(&ctx);
    assert(!clear.cl.bcl_start && !clear.cl.bcl_end && !clear.post_sync_count);
    assert(clear.cl.rcl_start == 0x200100 && clear.cl.rcl_end == 0x20045d);
    assert(clear.pre_sync_count == 3 && clear.pre_sync_handles[2] == 3);
    const uint8_t tile[] = {
        0x7d, 0x1a, 0x1d, 0, 0xb0, 1, 0, 0, 1, 0, 4, 0, 0, 0x70, 0, 0x19, 0x1b, 0x12
    };
    assert(!memcmp(render, tile, sizeof tile));
    assert(malum_begin_pass(&ctx, (MalumRenderTarget){0x700000, 7, 2172, 3024, 8688, 15397, true, false}));
    malum_clip(&ctx, 1, 1, 1, 1);
    ctx.pass.draws = 1;
    ctx.pass.vertex_bytes = 1;
    for (unsigned i = 0; i < 38; i++) malum_reference(&ctx, 100 + i);
    const MalumClBatch draw = malum_batch(&ctx);
    assert(draw.cl.bcl_start == 0x100000 && draw.cl.bcl_end == 0x100053);
    assert(draw.cl.rcl_start == 0x200100 && draw.cl.rcl_end == 0x20039d);
    assert(draw.pre_sync_count == 32 && draw.pre_sync_handles[31] == 126);
    assert(draw.pre_sync_handles[3] == 4 && draw.pre_sync_handles[4] == 7);
    assert(draw.post_sync_count == 1 && draw.post_sync_handles[0] == 7);
}

static void test_mesh_input(void) {
    MalumMeshInput defaults = malum_mesh_input(NULL, 176);
    assert(!defaults.has_uv);
    for (unsigned i = 0; i < 16; ++i) {
        assert(defaults.constants.model[i] == (i % 5 == 0));
        assert(defaults.constants.mvp[i] == defaults.constants.model[i]);
    }
    assert(defaults.constants.lightDir[1] == 1 && defaults.constants.lightDir[3] == .25f);
    assert(defaults.constants.camPos[2] == 5 && defaults.constants.camPos[3] == .45f);
    _Alignas(16) uint8_t bytes[192];
    for (unsigned i = 0; i < sizeof bytes; ++i) bytes[i] = (uint8_t)(i + 1);
    for (unsigned offset = 0; offset < 16; ++offset) {
        for (size_t size = 0; size <= sizeof bytes - offset; ++size) {
            const uint8_t *src = bytes + offset;
            const MalumMeshInput input = malum_mesh_input(src, size);
            assert(input.has_uv == (size >= 176));
            if (input.has_uv) {
                assert(!memcmp(&input.constants, src, 176));
            } else {
                MalumMeshUniforms expected = defaults.constants;
                if (size >= 80) {
                    memcpy(expected.mvp, src, 64);
                    memcpy(expected.lightDir, src + 64, 16);
                }
                assert(!memcmp(&input.constants, &expected, sizeof expected));
            }
        }
    }
}

static void test_geometry(void) {
    _Alignas(16) uint8_t space[1024] = {0};
    MalumRenderer ctx = context();
    ctx.pass.target.width = 128;
    ctx.pass.target.height = 64;
    ctx.vertices = (MalumGpuBuffer){4, 0x300000, sizeof space, space};
    const MalumQuad quad = {0, 0, 128, 64, 0, 0, 1, 1, 1, .5f, .25f, 1};
    assert(malum_draw_quad(&ctx, MALUM_QUAD_SOLID, quad, (MalumBindings){0}, 42, 0));
    const MalumQuadVertex *v = (const MalumQuadVertex *)space;
    assert(v[0].x == -1 && v[0].y == 1 && v[1].x == 1 && v[1].y == 1);
    assert(v[2].x == 1 && v[2].y == -1 && v[2].u == 1 && v[2].v == 1);
    assert(!memcmp(v, v + 3, sizeof *v) && !memcmp(v + 2, v + 4, sizeof *v));
    assert(v[5].x == -1 && v[5].y == -1 && v[5].g == .5f && v[5].b == .25f);
    malum_reference(&ctx, 42);
    assert(ctx.pass.dependency_count == 1 && ctx.pass.dependencies[0] == 42);

    const float narrow[3][10] = {{1}, {2}, {3}};
    const MalumMeshVertex wide[3] = { {.px = 7}, {.px = 8, .u = .5f}, {.px = 9} };
    const uint16_t order16[] = {2, 0, 1};
    const uint32_t order32[] = {1, 2, 0};
    MalumSpan full = {wide, sizeof wide, 0};
    MalumSpan compact = {narrow, sizeof narrow, 0};
    MalumSpan i16 = {order16, sizeof order16, 0}, i32 = {order32, sizeof order32, 0};
    uint32_t address;
    assert(malum_stage_mesh(&ctx, compact, false, 0, 3, i16, 2, &address) == MALUM_STAGED);
    const MalumMeshVertex *out = (const MalumMeshVertex *)(space + (address - ctx.vertices.gpuVa));
    assert(out[0].px == 3 && out[1].px == 1 && out[2].px == 2 && !out[0].u && !out[1].v);
    assert(malum_stage_mesh(&ctx, full, true, 0, 3, i32, 4, &address) == MALUM_STAGED);
    out = (const MalumMeshVertex *)(space + (address - ctx.vertices.gpuVa));
    assert(out[0].px == 8 && out[0].u == .5f && out[1].px == 9 && out[2].px == 7);
    assert(malum_stage_mesh(&ctx, full, true, 1, 2, (MalumSpan){0}, 0, &address) == MALUM_STAGED);
    assert(!memcmp(space + (address - ctx.vertices.gpuVa), wide + 1, sizeof wide[0] * 2));
    const unsigned position = ctx.pass.vertex_bytes;
    i32.bytes--;
    assert(malum_stage_mesh(&ctx, full, true, 0, 3, i32, 4, &address) == MALUM_INVALID_MESH);
    compact.bytes--;
    assert(malum_stage_mesh(&ctx, compact, false, 0, 3, i16, 2, &address) == MALUM_INVALID_MESH);
    assert(ctx.pass.vertex_bytes == position);
    assert(malum_stage_mesh(&ctx, full, true, 0, SIZE_MAX, i16, 2, &address) == MALUM_NO_SPACE);
}

static void desktop_inputs(void) {
    MalumBitmap target = {.pitch=7680, .width=1920, .height=1080, .format=80};
    MalumLayer area = {0, 0, target.width, target.height};
    MalumCoverage alpha = {(const uint8_t *)0x18000, 256, 16384};
    MalumDesktopInput input;
    for (unsigned f = 0; f < 600; ++f) {
        for (unsigned pitch = 1024; pitch < 1032; ++pitch) {
            MalumBitmap source = {(uint8_t *)0x10000, pitch, 65536, 128, 64, f};
            bool byte = f == 1 || f == 10 || f == 11;
            bool xr = f == 550 || f == 551 || f == 554 || f == 555;
            bool half = f == 115;
            bool supported = byte || (half && !(pitch % 8)) || ((xr || f == 80 || f == 81) && !(pitch % 4));
            assert(malum_desktop_input(&input, source, alpha, target, area) == supported);
            if (!supported) continue;
            const bool planar = f == 550 || f == 551;
            assert(input.alpha_offset == (planar ? 32768u : 0u));
            assert(input.constants.flags == planar && input.constants.pitch1Bytes == 256);
            assert(input.constants.pitchU32 == pitch / (byte ? 1 : half ? 8 : 4));
            assert(input.pipeline == (byte ? MALUM_QUAD_MASK : half ? MALUM_QUAD_HALF :
                                      xr ? MALUM_QUAD_XR : MALUM_QUAD_BGRA));
            assert(malum_desktop_input(&input, source, (MalumCoverage){0}, target, area) == !planar);
        }
    }
    MalumBitmap xr = {(uint8_t *)0x10000, 512, 65536, 128, 64, 551};
    alpha.base = (const uint8_t *)0x4010000;
    assert(malum_desktop_input(&input, xr, alpha, target, area) && !input.alpha_offset);
    area.width = 3;
    assert(!malum_desktop_input(&input, xr, alpha, target, area));
}

static void test_output(void) {
    MalumRenderTarget t = {0xffffff00, 0, 16, 4, 64, 0, false, false};
    assert(malum_valid_target(t));
    MalumRenderTarget next = t;
    next.handle++;
    assert(!malum_same_storage(t, next));
    next = t;
    next.pitch += 4;
    assert(!malum_same_storage(t, next) && !malum_valid_target(next));
    next = t;
    next.width--;
    assert(!malum_same_storage(t, next));
    next = t;
    next.height--;
    assert(!malum_same_storage(t, next));
    t.pitch = 60;
    assert(!malum_valid_target(t));
    t.pitch = 1u << 20;
    t.height = 1;
    assert(!malum_valid_target(t));
    t.pitch = 64;
    t.width = ((size_t)1 << 32) + 1;
    assert(!malum_valid_target(t));
    MalumDesktopPass pass = {0};
    MalumBitmap bitmap = {.width=32, .height=32};
    assert(malum_desktop_draw(&pass, bitmap, 1, 2, NULL, 3, 4,
                               (MalumLayer){0}, (MalumClip){32, 0, 64, 32}));
    assert(!pass.active);
}

static void test_record_revision(void) {
    for (unsigned d0 = 0; d0 <= 1; ++d0) {
        MalumRenderer ctx = context();
        ctx.draw_index_record = d0;
        ctx.pass.target.width = ctx.pass.target.height = 64;
        MalumDraw draw = {.pipe = MALUM_QUAD_BGRA, .layout = &malum_quad,
                           .vertex = 0x300000, .bindings = {constants, {10,11,12}}};
        uint32_t address;
        assert(malum_shader_state(&ctx, &draw, &address));
        uint32_t *record = data + (address - ctx.indirect.gpuVa) / 4;
        // The two records have different Z, W, primitive ID and varying flags.
        assert(record[0] & (1u << (d0 ? 12 : 8)));
        assert(record[0] & (1u << (d0 ? 15 : 12)));
        assert(record[0] & (1u << (d0 ? 21 : 18)));
        assert(!(record[0] & (1u << (d0 ? 18 : 15))));
        assert(record[0] >> 24 == 8 && record[8] == draw.vertex);
    }
}

int main(void) {
    test_record_revision();
    test_output();
    desktop_inputs();
    test_mesh_input();
    test_geometry();
    test_pass();
    test_textures();
    test_compute();
    test_draw(0);
    test_draw(2);
    test_draw(4);
    puts("PASS V3D render passes, arrays, indices, shader records, compute uniforms, UIF textures and capacity checks");
}
