// count_off: does the GPU still write to an occlusion counter after the program that used it has quit?
// Every round starts two programs, this file each time:
//   count  renders passes whose draws all count samples, checks the counts and quits: its GPU memory is free
//   plain  the control: the same passes without counting
//   check  fills the free GPU memory with buffers that hold a known pattern, renders passes that count nothing,
//          and has the GPU compare every word of the pattern
//   broken the same, but it changes one word itself: runs first, and has to be noticed
// "clear" as the second argument: first counts once, so that the driver under test switches off a counter that
// something else left on. Only for a driver that is expected to do that.
// Nobody but this program may write to those buffers. The rounds with "plain" must be clean, or the result says
// nothing about the counter. The driver's own fault counters show writes to memory nobody has now; other programs
// can raise them too.
// Exit: 0 no change seen, 1 a buffer changed after counting, 2 not a valid run.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <errno.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;
enum {
    SIDE = 256,
    PASSES = 64,
    PLACES = 32,
    BUFFERS = 2048,
    WORDS = 15360 /* 60 KiB and a guard page: a whole step of the driver's address space */
};
enum { CLEAN = 0, CHANGED = 1, INVALID = 2 };

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 all(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0.5, 1); }\n"
     "fragment float4 red() { return float4(1, 0, 0, 1); }\n"
     "static uint word(uint buffer, uint i) { uint x = (buffer * 15360 + i) * 2654435761u; return x ^ (x >> "
     "15); }\n"
     "kernel void fill(device uint *b [[buffer(0)]], constant uint &n [[buffer(1)]],\n"
     "                 uint i [[thread_position_in_grid]]) { b[i] = word(n, i); }\n"
     "kernel void compare(device const uint *b [[buffer(0)]], constant uint &n [[buffer(1)]],\n"
     "                    device atomic_uint *r [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
     "    if (b[i] == word(n, i)) return;\n"
     "    atomic_fetch_add_explicit(&r[0], 1, memory_order_relaxed);\n"
     "    atomic_fetch_min_explicit(&r[1], i, memory_order_relaxed);\n"
     "}\n";

static bool finish(id<MTLCommandBuffer> cb, const char *what) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return true;
    printf("  %s failed: %s\n", what, cb.error.localizedDescription.UTF8String);
    return false;
}

struct gpu {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLLibrary> library;
    id<MTLRenderPipelineState> draw;
    id<MTLTexture> target;
};

static bool setup(struct gpu *g, NSMutableArray<id<MTLBuffer>> *buffers) {
    g->device = MTLCreateSystemDefaultDevice();
    uint64_t low = UINT64_MAX, high = 0;
    for (int i = 0; buffers && g->device && i < BUFFERS; i++) {
        id<MTLBuffer> b = [g->device newBufferWithLength:WORDS * 4 options:MTLResourceStorageModePrivate];
        if (!b) return printf("  no memory for buffer %d\n", i), false;
        [buffers addObject:b];
        if (b.gpuAddress < low) low = b.gpuAddress;
        if (b.gpuAddress > high) high = b.gpuAddress;
    }
    if (buffers.count) printf("  pattern at 0x%llx to 0x%llx\n", low, high + WORDS * 4);
    g->queue = [g->device newCommandQueue];
    NSError *e = nil;
    g->library = g->queue ? [g->device newLibraryWithSource:kSource options:nil error:&e] : nil;
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [g->library newFunctionWithName:@"all"];
    p.fragmentFunction = [g->library newFunctionWithName:@"red"];
    p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (g->library) g->draw = [g->device newRenderPipelineStateWithDescriptor:p error:&e];
    MTLTextureDescriptor *t =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:SIDE
                                                          height:SIDE
                                                       mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget;
    t.storageMode = MTLStorageModePrivate;
    g->target = [g->device newTextureWithDescriptor:t];
    if (g->draw && g->target) return true;
    printf("  no device, library or pipeline: %s\n", e.localizedDescription.UTF8String);
    return false;
}

// One pass with PLACES draws over the whole target. With 'results' every draw counts, each at its own place, and
// the last draw's counter is still on when the pass ends.
static bool render(const struct gpu *g, id<MTLBuffer> results) {
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
    d.colorAttachments[0].texture = g->target;
    d.colorAttachments[0].loadAction = MTLLoadActionClear;
    d.colorAttachments[0].storeAction = MTLStoreActionStore;
    d.visibilityResultBuffer = results;
    id<MTLCommandBuffer> cb = [g->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    [e setRenderPipelineState:g->draw];
    for (NSUInteger i = 0; i < PLACES; i++) {
        if (results) [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:i * 8];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
    return finish(cb, results ? "counting pass" : "plain pass");
}

static int run_passes(bool counting) {
    struct gpu g = {0};
    if (!setup(&g, nil)) return INVALID;
    id<MTLBuffer> results =
        counting ? [g.device newBufferWithLength:PLACES * 8 options:MTLResourceStorageModeShared] : nil;
    for (int k = 0; k < PASSES; k++) {
        if (results) memset(results.contents, 0xaa, PLACES * 8);
        if (!render(&g, results)) return INVALID;
        const uint64_t *n = results.contents;
        for (int i = 0; n && i < PLACES; i++) {
            if (n[i] == SIDE * SIDE) continue;
            printf("  pass %d, place %d: counted %llu, not %d\n", k, i, n[i], SIDE * SIDE);
            return INVALID;
        }
    }
    if (results)
        printf("  counted right in %d of %d draws, results at 0x%llx\n", PASSES * PLACES, PASSES * PLACES,
               results.gpuAddress);
    return CLEAN;
}

static bool dispatch(const struct gpu *g, id<MTLComputePipelineState> p, NSArray<id<MTLBuffer>> *buffers,
                     id<MTLBuffer> found) {
    for (uint32_t n = 0; n < buffers.count; n += 64) {
        id<MTLCommandBuffer> cb = [g->queue commandBuffer];
        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
        [e setComputePipelineState:p];
        for (uint32_t i = n; i < n + 64 && i < buffers.count; i++) {
            [e setBuffer:buffers[i] offset:0 atIndex:0];
            [e setBytes:&i length:sizeof(i) atIndex:1];
            if (found) [e setBuffer:found offset:i * 8 atIndex:2];
            [e dispatchThreads:MTLSizeMake(WORDS, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        }
        [e endEncoding];
        if (!finish(cb, found ? "comparing" : "filling")) return false;
    }
    return true;
}

static int check(bool broken) {
    struct gpu g = {0};
    NSMutableArray<id<MTLBuffer>> *buffers = [NSMutableArray array];
    if (!setup(&g, buffers)) return INVALID;
    NSError *e = nil;
    id<MTLComputePipelineState> fill =
        [g.device newComputePipelineStateWithFunction:[g.library newFunctionWithName:@"fill"] error:&e];
    id<MTLComputePipelineState> compare =
        [g.device newComputePipelineStateWithFunction:[g.library newFunctionWithName:@"compare"] error:&e];
    id<MTLBuffer> found = [g.device newBufferWithLength:BUFFERS * 8 options:MTLResourceStorageModeShared];
    if (!fill || !compare || !found || buffers.count != BUFFERS)
        return printf("  no memory or pipeline for the comparison\n"), INVALID;
    uint32_t *f = found.contents;
    int changed = 0;
    // first right after filling: the comparison itself has to be right
    for (int late = 0; late < 2; late++) {
        for (int i = 0; i < BUFFERS; i++)
            f[2 * i] = 0, f[2 * i + 1] = UINT32_MAX;
        if (!late && !dispatch(&g, fill, buffers, nil)) return INVALID;
        for (int k = 0; late && k < PASSES; k++)
            if (!render(&g, nil)) return INVALID;
        if (late && broken) {
            id<MTLCommandBuffer> cb = [g.queue commandBuffer];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b fillBuffer:buffers[BUFFERS / 2] range:NSMakeRange(400, 4) value:0x55];
            [b endEncoding];
            if (!finish(cb, "breaking")) return INVALID;
        }
        if (!dispatch(&g, compare, buffers, found)) return INVALID;
        for (int i = 0; i < BUFFERS; i++) {
            if (!f[2 * i]) continue;
            if (changed++ < 8)
                printf("  %s: buffer %d has %u wrong words, the first at %u\n",
                       late ? "after the plain passes" : "right after filling", i, f[2 * i], f[2 * i + 1]);
        }
        if (changed) return CHANGED;
    }
    return CLEAN;
}

static long long faults(void) {
    sleep(2); // the driver publishes its counters now and then
    io_service_t s =
        IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MalumV3DAccelerator"));
    if (!s) return -1;
    NSDictionary *d = CFBridgingRelease(
        IORegistryEntryCreateCFProperty(s, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0));
    IOObjectRelease(s);
    NSNumber *soft = d[@"V3DSoftMmuFaults"], *hard = d[@"V3DMmuFaultJobs"];
    return soft && hard ? soft.longLongValue + hard.longLongValue : -1;
}

static int start(const char *what) {
    char path[4096];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size)) return INVALID;
    char *args[] = {path, (char *)what, NULL};
    pid_t pid;
    int status;
    if (posix_spawn(&pid, path, NULL, NULL, args, environ)) return INVALID;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return INVALID;
    return WIFEXITED(status) && WEXITSTATUS(status) <= INVALID ? WEXITSTATUS(status) : INVALID;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        if (argc == 2 && !strcmp(argv[1], "count")) return run_passes(true);
        if (argc == 2 && !strcmp(argv[1], "plain")) return run_passes(false);
        if (argc == 2 && !strcmp(argv[1], "check")) return check(false);
        if (argc == 2 && !strcmp(argv[1], "broken")) return check(true);
        const int rounds = argc >= 2 ? atoi(argv[1]) : 20;
        const bool clear = argc == 3 && !strcmp(argv[2], "clear");
        if (rounds < 1) return printf("count_off [rounds [clear]]\n"), INVALID;
        int hits[2] = {0};
        long long rise[2] = {0};
        if (start("broken") != CHANGED) return printf("NOT VALID: a changed word isn't noticed\n"), INVALID;
        printf("a changed word is noticed\n");
        if (clear && start("count") != CLEAN) return printf("NOT VALID: counting doesn't work\n"), INVALID;
        // all control rounds first: a counter that is once on stays on
        for (int counting = 0; counting < 2; counting++) {
            const long long before = faults();
            for (int r = 0; r < rounds; r++) {
                const int made = start(counting ? "count" : "plain"),
                          seen = made == CLEAN ? start("check") : INVALID;
                if (seen == INVALID)
                    return printf("NOT VALID: round %d of \"%s\"\n", r, counting ? "count" : "plain"),
                           INVALID;
                hits[counting] += seen == CHANGED;
            }
            const long long after = faults();
            rise[counting] = before < 0 || after < 0 ? -1 : after - before;
            printf("%s: %d of %d rounds changed a buffer, driver faults +%lld\n",
                   counting ? "after counting" : "control", hits[counting], rounds, rise[counting]);
        }
        if (hits[0] && clear)
            return printf("FAIL: buffers change although this driver had just switched the counter off\n"),
                   CHANGED;
        if (hits[0])
            return printf("NOT VALID: buffers change without counting too. Restart the Pi and run again.\n"),
                   INVALID;
        if (hits[1])
            return printf("FAIL: the GPU wrote to memory of another program after counting\n"), CHANGED;
        if (rise[0] >= 0 && rise[1] > rise[0])
            return printf("FAIL: no buffer changed, but the driver saw more faults after counting than "
                          "without\n"),
                   CHANGED;
        printf("PASS: no buffer changed\n");
        return CLEAN;
    }
}
