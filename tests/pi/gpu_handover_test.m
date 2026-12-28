/* Does a compute or render job see anything of the compute job another program ran before it?
 *
 *   gpu_handover_test before <kind>   the job before, sent to the driver as it is (root or the console user):
 *       pair        two thread switches in a row at the end of a program that starts in its last section. That is not a
 *                   legal end: the second one reaches the thread that follows on the same core, which then ends at its
 *                   first wait for memory (Mesa's qpu_validate.c: "Two last-THRSW signals")
 *       pair_nonan  the same without the flag for NaNs          pair_short  the same after 4 instructions, not 512
 *       pair_once   one job instead of 0.3 s of them            pair_few    one workgroup of 16 batches
 *       single      the same program with one thread switch at its end, which is legal
 *       sections    a legal program of two sections: a pair of switches in the middle, one at the end
 *       metal       an ordinary Metal kernel with threadgroup memory and a barrier
 *   gpu_handover_test compute         three Metal dispatches of 65536 threads; every result is read back and compared
 *   gpu_handover_test render          one Metal pass, 256x256; every pixel is read back and compared
 *   gpu_handover_test same <kind>     "before <kind>" and then "compute" in one program
 *
 * A thread that did not write leaves the pattern the processor put there ("untouched"); "zero" and "other" are counted
 * apart, because another program's values would show up as "other". Exit 0: all right, 5: wrong results, 1: did not run.
 *
 *   xcrun clang -fobjc-arc -O2 -I drivers/v3d71 tests/pi/gpu_handover_test.m -framework Metal -framework Foundation \
 *       -framework IOKit -o gpu_handover_test
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>

#include "v3d_jobs.h"

enum { THREADS = 65536, SIDE = 256 };
static const uint32_t kUntouched = 0xdeadbeefu;

static NSString *const kSource = @R"MSL(
#include <metal_stdlib>
using namespace metal;
kernel void mix(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]], constant uint &salt [[buffer(2)]],
                uint i [[thread_position_in_grid]]) {
    out[i] = (in[i] * 2654435761u + salt) | 1u;
}
kernel void share(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]], constant uint &salt [[buffer(2)]],
                  threadgroup uint *t [[threadgroup(0)]], uint i [[thread_position_in_grid]],
                  uint l [[thread_position_in_threadgroup]]) {
    t[l] = in[i] + salt;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[i] = t[l ^ 1u];
}
vertex float4 corner(uint id [[vertex_id]]) { return float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0.5, 1); }
fragment float4 shade(float4 p [[position]], device const uint *in [[buffer(0)]]) {
    uint2 q = uint2(p.xy);
    uint v = in[q.y * 256 + q.x];
    return float4(float(v & 255), float(v >> 8 & 255), float(q.x ^ q.y), 255) / 255;
}
)MSL";

static int failed(const char *what, NSError *error) {
    printf("FAIL %s%s%s\n", what, error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    return 1;
}

static double seconds(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

/* ---- jobs sent to the driver as they are ---- */

struct Memory {
    uint32_t handle, address;
    void *map;
};

static int memory(io_connect_t c, uint64_t size, struct Memory *m) {
    uint64_t r[3] = {0};
    uint32_t n = 3;
    mach_vm_address_t at = 0;
    mach_vm_size_t length = 0;
    if (IOConnectCallScalarMethod(c, MALUM_CREATE_BUFFER, &size, 1, r, &n) || n != 3 || !r[0] || r[2] < size)
        return 1;
    m->handle = (uint32_t)r[0];
    m->address = (uint32_t)r[1];
    if (IOConnectMapMemory64(c, m->handle, mach_task_self(), &at, &length, kIOMapAnywhere) || !at ||
        length < size)
        return 1;
    m->map = (void *)(uintptr_t)at;
    return 0;
}

static int raw_jobs(const char *kind) {
    const uint64_t nop = 0x38000000bb03f000ull, thread_switch = nop | 1ull << 53;
    const int pair = !strncmp(kind, "pair", 4), sections = !strcmp(kind, "sections");
    if (!pair && !sections && strcmp(kind, "single")) return failed("no such kind", nil);
    const io_service_t service = IOServiceGetMatchingService(0, IOServiceMatching("MalumV3DAccelerator"));
    io_connect_t c = 0;
    if (!service || IOServiceOpen(service, mach_task_self(), 0, &c)) return failed("no V3D driver", nil);
    MalumGpuInfo info;
    size_t size = sizeof info;
    struct Memory code, uniforms;
    if (IOConnectCallStructMethod(c, MALUM_GPU_INFO, NULL, 0, &info, &size) || memory(c, 16384, &code) ||
        memory(c, 4096, &uniforms))
        return failed("no GPU memory", nil);
    uint64_t *p = code.map;
    const uint32_t work = !strcmp(kind, "pair_short") ? 4 : 512;
    for (uint32_t i = 0; i < work; ++i) { /* an addition and a multiplication, on registers only */
        const uint64_t a = (i & 3u) * 4u;
        *p++ = 21ull << 58 | (a + 2) << 38 | a << 32 | 5ull << 24 | (a + 2) << 18 | (a + 3) << 12 | a << 6 |
               (a + 1);
    }
    if (pair || sections) *p++ = thread_switch;
    if (sections) *p++ = thread_switch, *p++ = nop, *p++ = nop, *p++ = nop;
    *p++ = thread_switch;
    for (int i = 0; i < 4; ++i)
        *p++ = nop;
    uint64_t handle = code.handle;
    if (IOConnectCallScalarMethod(c, MALUM_SYNC_BUFFER, &handle, 1, NULL, NULL)) return failed("cache", nil);

    const uint32_t groups = !strcmp(kind, "pair_few") ? 1 : 1024, batches = groups * 16;
    MalumCsdJob job;
    memset(&job, 0, sizeof job);
    job.cfg[0] = groups << 16;
    job.cfg[1] = job.cfg[2] = 1u << 16;
    job.cfg[3] = 1u << 26 | 15u << 20 | 15u << 12 | 1u << 8;
    job.cfg[4] = info.iprev >= 6u ? batches : batches - 1u;
    /* 4: NaNs pass through, 2: starts in the last section */
    job.cfg[5] = code.address | (strcmp(kind, "pair_nonan") ? 4u : 0u) | (sections ? 0u : 2u);
    job.cfg[6] = uniforms.address;
    const double start = seconds();
    unsigned jobs = 0;
    do {
        uint64_t us = 0;
        uint32_t n = 1;
        if (IOConnectCallMethod(c, MALUM_SUBMIT_CSD, NULL, 0, &job, sizeof job, &us, &n, NULL, NULL))
            return failed("the job before failed", nil);
        ++jobs;
    } while (strcmp(kind, "pair_once") && strcmp(kind, "pair_few") && seconds() - start < 0.3);
    printf("before %s: %u jobs\n", kind, jobs);
    IOServiceClose(c);
    return 0;
}

/* ---- jobs through Metal ---- */

struct Metal {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLLibrary> library;
    id<MTLComputePipelineState> mix, share;
    id<MTLRenderPipelineState> shade;
    id<MTLBuffer> in, out;
};

static int prepare(struct Metal *m) {
    NSError *error = nil;
    m->device = MTLCreateSystemDefaultDevice();
    m->queue = [m->device newCommandQueue];
    m->library = [m->device newLibraryWithSource:kSource options:nil error:&error];
    if (!m->library) return failed("shaders", error);
    m->mix = [m->device newComputePipelineStateWithFunction:[m->library newFunctionWithName:@"mix"]
                                                      error:&error];
    if (!m->mix) return failed("kernel mix", error);
    m->share = [m->device newComputePipelineStateWithFunction:[m->library newFunctionWithName:@"share"]
                                                        error:&error];
    if (!m->share) return failed("kernel share", error);
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [m->library newFunctionWithName:@"corner"];
    d.fragmentFunction = [m->library newFunctionWithName:@"shade"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    m->shade = [m->device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!m->shade) return failed("render pipeline", error);
    m->in = [m->device newBufferWithLength:THREADS * 4 options:MTLResourceStorageModeShared];
    m->out = [m->device newBufferWithLength:THREADS * 4 options:MTLResourceStorageModeShared];
    if (!m->in || !m->out) return failed("no buffer", nil);
    uint32_t *in = m->in.contents;
    for (uint32_t i = 0; i < THREADS; ++i)
        in[i] = i * 40503u + 12345u;
    return 0;
}

static int done(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status == MTLCommandBufferStatusCompleted && !cb.error ? 0 : failed("command buffer", cb.error);
}

static int dispatch(struct Metal *m, id<MTLComputePipelineState> pipeline, uint32_t salt) {
    uint32_t *out = m->out.contents;
    for (uint32_t i = 0; i < THREADS; ++i)
        out[i] = kUntouched;
    id<MTLCommandBuffer> cb = [m->queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pipeline];
    [e setBuffer:m->out offset:0 atIndex:0];
    [e setBuffer:m->in offset:0 atIndex:1];
    [e setBytes:&salt length:4 atIndex:2];
    if (pipeline == m->share) [e setThreadgroupMemoryLength:64 * 4 atIndex:0];
    [e dispatchThreads:MTLSizeMake(THREADS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [e endEncoding];
    return done(cb);
}

struct Tally {
    unsigned wrong, untouched, zero, other, first, last, runs;
    uint32_t sample;
};

static void look(struct Tally *t, unsigned i, uint32_t got, uint32_t want) {
    if (got == want) return;
    if (!t->wrong) t->first = i;
    if (!t->wrong || i != t->last + 1) ++t->runs;
    ++t->wrong;
    t->last = i;
    if (got == kUntouched)
        ++t->untouched;
    else if (!got)
        ++t->zero;
    else if (!t->other++)
        t->sample = got;
}

static int verdict(const char *what, const struct Tally *t) {
    if (!t->wrong) return printf("%s: right\n", what), 0;
    printf("%s: WRONG %u of %u, from %u to %u in %u runs: %u untouched, %u zero, %u other", what, t->wrong,
           THREADS, t->first, t->last, t->runs, t->untouched, t->zero, t->other);
    if (t->other) printf(" (first: 0x%08x)", t->sample);
    printf("\n");
    return 5;
}

static int compute(struct Metal *m) {
    int rc = 0;
    struct Tally tally[3];
    memset(tally, 0, sizeof tally);
    for (uint32_t d = 0; d < 3; ++d) {
        const uint32_t salt = 1000003u * (d + 1);
        if (dispatch(m, m->mix, salt)) return 1;
        const uint32_t *in = m->in.contents, *out = m->out.contents;
        for (uint32_t i = 0; i < THREADS; ++i)
            look(&tally[d], i, out[i], (in[i] * 2654435761u + salt) | 1u);
    }
    for (int d = 0; d < 3; ++d) {
        char name[32];
        snprintf(name, sizeof name, "compute dispatch %d", d + 1);
        if (verdict(name, &tally[d])) rc = 5;
    }
    return rc;
}

static int render(struct Metal *m) {
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:SIDE
                                                          height:SIDE
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [m->device newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor =
        MTLClearColorMake(0xef / 255., 0xbe / 255., 0xad / 255., 0xde / 255.);
    id<MTLCommandBuffer> cb = [m->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:m->shade];
    [e setFragmentBuffer:m->in offset:0 atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (done(cb)) return 1;
    static uint32_t pixels[SIDE * SIDE];
    [target getBytes:pixels bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
    struct Tally tally = {0};
    const uint32_t *in = m->in.contents;
    for (uint32_t i = 0; i < SIDE * SIDE; ++i)
        look(&tally, i, pixels[i], (in[i] & 0xffffu) | ((i % SIDE) ^ (i / SIDE)) << 16 | 0xff000000u);
    return verdict("render", &tally);
}

static int before(struct Metal *m, const char *kind) {
    if (strcmp(kind, "metal")) return raw_jobs(kind);
    for (int i = 0; i < 20; ++i)
        if (dispatch(m, m->share, 7)) return 1;
    printf("before metal: 20 jobs\n");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        struct Metal m = {0};
        const char *what = argc > 1 ? argv[1] : "";
        const int needs_kind = !strcmp(what, "before") || !strcmp(what, "same");
        if (argc != (needs_kind ? 3 : 2)) return failed("see the head of gpu_handover_test.m", nil);
        if ((strcmp(what, "before") || !strcmp(argv[2], "metal")) && prepare(&m)) return 1;
        if (!strcmp(what, "before")) return before(&m, argv[2]);
        if (!strcmp(what, "same")) return before(&m, argv[2]) ? 1 : compute(&m);
        if (!strcmp(what, "compute")) return compute(&m);
        if (!strcmp(what, "render")) return render(&m);
        return failed("see the head of gpu_handover_test.m", nil);
    }
}
