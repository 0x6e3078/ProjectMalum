// Render every resident pipeline through the Pi's public IOKit connection.
// Optional stdout capture contains tightly packed BGRA frames in pipeline order.
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <math.h>
#include "renderer/geometry.h"
#include "renderer/pass.h"
#include "renderer/texture.h"

enum { side = 64, pixels = side * side };
typedef struct {
    MalumRenderer gpu;
    MalumGpuBuffer raster, coverage, tiled, target;
} Scene;

static bool mesh(MalumRenderer *gpu, unsigned pipe, MalumBindings bindings) {
    uint32_t address;
    MalumMeshVertex *v = malum_vertices(gpu, 6, sizeof *v, &address);
    if (!v) return false;
    const unsigned corners[] = {0, 1, 3, 0, 3, 2};
    for (unsigned i = 0; i < 6; ++i) {
        float u = corners[i] & 1, t = corners[i] >> 1;
        v[i] = (MalumMeshVertex){2*u-1, 1-2*t, .5f, 0, 0, 1, 1, .75f, .5f, 1, u, t};
    }
    return malum_draw(gpu, (MalumDraw){
        .pipe = pipe, .layout = &malum_mesh, .vertex = address, .count = 6, .limit = 6,
        .bindings = bindings, .depth = true, .write_depth = true,
    });
}

static float srgb(float x) {
    return 255 * (x < .0031308f ? 12.92f*x : 1.055f*powf(x, 1.f/2.4f) - .055f);
}

// Evaluate the chosen fixture independently of the NIR graph. The identity
// transform and head-on light let the quad and mesh share expected colors.
static bool check_frame(unsigned pipe, const uint8_t *bytes) {
    for (unsigned i = 0; i < pixels; ++i) {
        unsigned x = i % side, y = i / side, a = (x ^ y)*4 + 3;
        float expected[4] = {63.5f, 3*y, 4*x, 255};
        switch (pipe) {
        case MALUM_QUAD_SOLID:
        case MALUM_MESH_LIT:
            expected[0] = 127.5f; expected[1] = 191.25f; expected[2] = 255;
            break;
        case MALUM_QUAD_XR:
            expected[0] = 63.75f; expected[3] = a;
            break;
        case MALUM_QUAD_HALF:
            expected[0] = srgb(.25f)*.5f;
            expected[1] = srgb(y/(float)side)*.75f;
            expected[2] = srgb(x/(float)side);
            break;
        case MALUM_QUAD_MASK:
            expected[0] = a*.5f; expected[1] = a*.75f; expected[2] = expected[3] = a;
            break;
        }
        for (unsigned c = 0; c < 4; ++c) {
            if (fabsf(bytes[4*i+c] - expected[c]) <= 1) continue;
            fprintf(stderr, "pipeline %u (%u,%u) channel %u got %u expected %.2f\n",
                    pipe, x, y, c, bytes[4*i+c], expected[c]);
            return false;
        }
    }
    return true;
}

static bool render(Scene *scene, unsigned pipe) {
    MalumRenderer *gpu = &scene->gpu;
    MalumGpuBuffer target = scene->target, src = scene->raster, mask = scene->coverage;
    bool mesh_pass = pipe >= MALUM_MESH_LIT;
    bool sampler = pipe == MALUM_QUAD_SAMPLER || pipe == MALUM_MESH_SAMPLER;
    uint32_t *bgra = (uint32_t *)src.cpu;
    for (unsigned i = 0; i < pixels; ++i) {
        unsigned x = i % side, y = i / side;
        mask.cpu[i] = (x ^ y) * 4 + 3;
        bgra[i] = 0xff000000u | ((4*x) << 16) | (4*y << 8) | 127;
        if (pipe == MALUM_QUAD_XR)
            bgra[i] = (384 + 8*x) << 20 | (384 + 8*y) << 10 | 639;
        if (pipe == MALUM_QUAD_MASK) src.cpu[i] = mask.cpu[i];
    }
    if (pipe == MALUM_QUAD_HALF) {
        _Float16 *rgba = (_Float16 *)src.cpu;
        for (unsigned i = 0; i < pixels; ++i) {
            rgba[i*4] = (i % side) / (float)side;
            rgba[i*4+1] = (i / side) / (float)side;
            rgba[i*4+2] = .25f;
            rgba[i*4+3] = 1;
        }
    }
    const MalumRenderTarget output = {target.gpuVa, target.handle, side, side, side*4,
                                       0x12345678, false, mesh_pass};
    if (!malum_begin_pass(gpu, output)) return false;
    const MalumQuadUniforms quad = {side, side, side, 1, side};
    MalumMeshUniforms model = {.texW=side, .texH=side, .texPitchU32=side,
                                .lightDir={0,0,1,.15f}, .camPos={0,0,3,0}};
    for (unsigned j = 0; j < 16; j += 5) model.mvp[j] = model.model[j] = 1;
    MalumBindings bindings = {
        .constants = mesh_pass ? (const uint32_t *)&model : (const uint32_t *)&quad,
        .storage = {src.gpuVa, mask.gpuVa},
    };
    if (sampler) {
        MalumTexture layout = malum_texture(side, side, 0);
        malum_buffer_action(gpu->conn, MALUM_SYNC_BUFFER, src.handle);
        if (!malum_upload_texture(gpu->conn, layout, src.gpuVa, scene->tiled.gpuVa, side) ||
            !malum_sampler(gpu, layout, scene->tiled.gpuVa, true, true, true,
                            &bindings.storage[0], &bindings.storage[1])) return false;
    } else {
        malum_reference(gpu, src.handle);
        malum_reference(gpu, mask.handle);
    }
    MalumQuad rect = {0,0,side,side, 0,0,1,1, 1,.75f,.5f,1};
    if (mesh_pass ? !mesh(gpu, pipe, bindings) :
        !malum_draw_quad(gpu, pipe, rect, bindings, 0, 0)) return false;
    uint64_t elapsed = 0;
    if (!malum_end_pass(gpu, &elapsed)) return false;
    if (!check_frame(pipe, target.cpu)) return false;
    fprintf(stderr, "PASS pipeline %u, %u pixels\n", pipe, pixels);
    return fwrite(target.cpu, 4, pixels, stdout) == pixels;
}

static bool partial(Scene *scene) {
    MalumRenderer *gpu = &scene->gpu;
    const MalumGpuBuffer target = scene->target;
    const MalumRenderTarget output = {target.gpuVa, target.handle, side, side, side*4,
                                       0, true, false};
    uint32_t *words = (uint32_t *)target.cpu;
    for (unsigned i = 0; i < pixels; ++i) words[i] = 0xff123400u + i;
    if (!malum_begin_pass(gpu, output)) return false;
    malum_clip(gpu, 7, 11, 19, 23);
    const MalumQuad quad = {0,0,side,side, 0,0,1,1, 1,1,1,1};
    const MalumQuadUniforms sizes = {side, side, side, 1, side};
    const MalumBindings bindings = {.constants = (const uint32_t *)&sizes};
    if (!malum_draw_quad(gpu, MALUM_QUAD_SOLID, quad, bindings, 0, 0) ||
        !malum_end_pass(gpu, NULL)) return false;
    for (unsigned i = 0; i < pixels; ++i) {
        const unsigned x = i % side, y = i / side;
        const bool inside = x >= 7 && x < 26 && y >= 11 && y < 34;
        const uint32_t expected = inside ? 0xffffffffu : 0xff123400u + i;
        if (words[i] != expected) {
            fprintf(stderr, "partial (%u,%u) %08x expected %08x\n", x, y, words[i], expected);
            return false;
        }
    }
    fprintf(stderr, "PASS clipped draw and preserved surrounding pixels\n");
    return true;
}

int main(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                      IOServiceMatching("RavynV3DAccelerator"));
    if (!service) return 1;
    io_connect_t connection = 0;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) return 2;
    Scene scene = {0};
    int status = 3;
    MalumGpuInfo info = {0};
    size_t bytes = sizeof info;
    if (IOConnectCallStructMethod(connection, MALUM_GPU_INFO, NULL, 0, &info, &bytes) == KERN_SUCCESS &&
        bytes == sizeof info && malum_initialize(&scene.gpu, connection, &info) &&
        malum_allocate(connection, &scene.raster, pixels*8) &&
        malum_allocate(connection, &scene.coverage, pixels) &&
        malum_allocate(connection, &scene.target, pixels*4) &&
        malum_allocate(connection, &scene.tiled, malum_surface(malum_texture(side,side,0)).bytes)) {
        status = 0;
        for (unsigned pipe = 0; pipe < MALUM_PIPELINE_COUNT; ++pipe) {
            if (!render(&scene, pipe)) { status = 10 + pipe; break; }
        }
    }
    if (!status && !partial(&scene)) status = 30;
    IOServiceClose(connection);
    return status ? status : fflush(stdout) == 0 ? 0 : 4;
}
