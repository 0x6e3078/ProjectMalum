#ifdef WEBGL_HOST_INTERPOSE
// libcachetest.dylib: the accelerator stand-in of webgl_host_test.m with a CPU cache that the GPU does not see, as on the
// Pi. What the program and the plug-in map is the CPU's view of a buffer; the GPU works on 'ram'. A line moves between
// the two when it is cleaned, or when the cache throws it out, which it may do at any moment (evict).
//   a clean before a job is missing: the GPU reads old bytes, or a dirty line lands on its output later
//   a clean after a job is missing: the CPU reads old bytes
// Buffer copies by the TFU run here. The jobs of shaders are not run: the program says what they do (cache_expect).
#include <stdint.h>
static void model_job(uint32_t method, const void *rec);
static void model_clean(uint32_t handle, uint64_t first, uint64_t count);
#define WEBGL_HOST_MODEL model_job
#define WEBGL_HOST_CLEAN model_clean
#include "webgl_host_test.m"
enum { LINE = MALUM_CACHE_LINE };
static struct {
    uint8_t *ram, *seen, *dirty; /* seen: each line as it was last the same on both sides */
} gCache[BUFFERS];
static struct cache_op {
    uint32_t job, to, from, bytes; /* job: 0 CL, 2 CSD. GPU addresses. from 0: 'fill' is written */
    uint8_t fill;
} gOps[64];
static uint32_t gNops, gRand = 1;
static uint64_t gCleaned, gCleans, gCopies, gRan;
/* CACHE_MUTANT: a fault the test must find. 1: ranges are cleaned without their last line, 2: nothing is cleaned after a
 * render job, 3: only invalidated at the ends of a range, 4: every 40th clean is lost */
static int gMutant;
static uint32_t rnd(uint32_t n) {
    gRand ^= gRand << 13, gRand ^= gRand >> 17, gRand ^= gRand << 5;
    return (uint32_t)(((uint64_t)gRand * n) >> 32);
}
static bool cache_of(uint32_t h) {
    if (h >= BUFFERS || !gBuf[h].mem) return false;
    if (gCache[h].ram) return true;
    gCache[h].ram = calloc(1, gBuf[h].size); /* new buffers are zeroed, and clean */
    gCache[h].seen = calloc(1, gBuf[h].size);
    gCache[h].dirty = calloc(1, gBuf[h].size / LINE);
    if (gBuf[h].surface)
        memcpy(gCache[h].ram, gBuf[h].mem, gBuf[h].size), memcpy(gCache[h].seen, gBuf[h].mem, gBuf[h].size);
    return true;
}
/* writes the line back if the CPU wrote to it, and drops it: the next look is at memory */
static void line_out(uint32_t h, uint32_t at, bool keep) {
    uint8_t *cpu = (uint8_t *)gBuf[h].mem + at, *ram = gCache[h].ram + at, *seen = gCache[h].seen + at;
    if (keep && (gCache[h].dirty[at / LINE] || memcmp(cpu, seen, LINE))) memcpy(ram, cpu, LINE);
    memcpy(cpu, ram, LINE), memcpy(seen, ram, LINE);
    gCache[h].dirty[at / LINE] = 0;
}
static void model_clean(uint32_t h, uint64_t first, uint64_t count) {
    if (!cache_of(h)) return;
    ++gCleans, gCleaned += count;
    if (gMutant == 4 && gCleans % 40 == 0) return;
    const bool part = count < gBuf[h].size;
    if (gMutant == 1 && part) count = count > LINE ? count - LINE : 0;
    for (uint64_t at = first; at < first + count; at += LINE)
        line_out(h, (uint32_t)at, !(gMutant == 3 && part && (at == first || at + LINE >= first + count)));
}
static uint32_t find(uint32_t va) {
    for (uint32_t h = 1; h < gBufs; h++)
        if (gBuf[h].mem && va >= gBuf[h].va && va < gBuf[h].va + gBuf[h].size) return cache_of(h) ? h : 0;
    return 0;
}
static void evict(uint32_t n) { /* some lines leave the cache just now */
    while (n--) {
        const uint32_t h = 1 + rnd(gBufs - 1);
        if (gBuf[h].mem && gCache[h].ram)
            for (uint32_t i = 0; i < 8; i++)
                line_out(h, rnd(gBuf[h].size / LINE) * LINE, true);
    }
}
static void gpu_copy(uint32_t to, uint32_t from, uint32_t bytes, uint8_t fill) {
    const uint32_t d = find(to), s = from ? find(from) : 0;
    if (!d || (from && !s)) {
        printf("FAIL the model found no buffer at %x or %x\n", to, from);
        exit(1);
    }
    evict(rnd(4));
    if (from)
        memmove(gCache[d].ram + (to - gBuf[d].va), gCache[s].ram + (from - gBuf[s].va), bytes);
    else
        memset(gCache[d].ram + (to - gBuf[d].va), fill, bytes);
    evict(rnd(4));
}
static bool handle_writable(uint32_t h, const uint32_t *handles, uint32_t n, uint32_t flags) {
    if (!handles) return true;
    for (uint32_t i = 0; i < n; i++)
        if ((handles[i] & ~MALUM_JOB_READS) == h &&
            !((flags & MALUM_JOB_MARKS_READS) && (handles[i] & MALUM_JOB_READS)))
            return true;
    return false;
}
static void run_ops(uint32_t job, const uint32_t *handles, uint32_t n, uint32_t flags, bool one) {
    uint32_t left = 0;
    bool ran = false;
    for (uint32_t i = 0; i < gNops; i++) {
        const uint32_t d = gOps[i].job == job ? find(gOps[i].to) : 0;
        if (gOps[i].job == job && !(one && ran) && (!one || (d && handle_writable(d, handles, n, flags)))) {
            gpu_copy(gOps[i].to, gOps[i].from, gOps[i].bytes, gOps[i].fill), ++gRan;
            ran = true;
        } else {
            gOps[left++] = gOps[i];
        }
    }
    gNops = left;
}
static void model_job(uint32_t method, const void *rec) {
    const bool cl = method == MALUM_SUBMIT_CL2, tfu = method == MALUM_SUBMIT_TFU2;
    const MalumQueuedCl *c = rec;
    const MalumQueuedTfu *t = rec;
    const uint32_t flags = cl ? c->flags : tfu ? t->flags : 0, n = cl ? c->bo_count : tfu ? t->bo_count : 0;
    const uint32_t *handles = cl ? c->bo_handles : t->bo_handles;
    if (flags & MALUM_JOB_CACHE_SYNC)
        for (uint32_t i = 0; i < n; i++)
            model_clean(handles[i] & ~MALUM_JOB_READS, 0, gBuf[handles[i] & ~MALUM_JOB_READS].size);
    if (method == MALUM_SUBMIT_TFU || tfu) {
        const MalumTfuJob *j = method == MALUM_SUBMIT_TFU ? rec : &t->tfu;
        /* rows without a gap, as the blit encoder copies buffers; texture copies are for the picture model */
        if ((j->ios & 0xffff) == j->iis && (j->ioc >> 16) == j->iis)
            gpu_copy(j->ioa, j->iia, (j->ios >> 16) * j->iis * 4, 0), ++gCopies;
    } else if (method == MALUM_SUBMIT_CSD || method == MALUM_SUBMIT_CSD2) {
        run_ops(2, NULL, 0, 0, false);
    } else {
        run_ops(0, cl ? handles : NULL, n, flags, cl);
    }
    if ((flags & MALUM_JOB_CACHE_SYNC) && !(gMutant == 2 && cl))
        for (uint32_t i = 0; i < n; i++)
            if (!((flags & MALUM_JOB_MARKS_READS) && (handles[i] & MALUM_JOB_READS)))
                model_clean(handles[i] & ~MALUM_JOB_READS, 0, gBuf[handles[i] & ~MALUM_JOB_READS].size);
}
/* the next CL (0) or CSD (2) job also does this */
__attribute__((visibility("default"))) void cache_expect(uint32_t job, uint64_t to, uint64_t from,
                                                         uint32_t bytes, uint8_t fill) {
    pthread_mutex_lock(&gLock);
    gOps[gNops++] = (struct cache_op){job, (uint32_t)to, (uint32_t)from, bytes, fill};
    pthread_mutex_unlock(&gLock);
}
/* the CPU wrote here, maybe the bytes that were there: the lines are dirty either way */
__attribute__((visibility("default"))) void cache_wrote(uint64_t va, uint32_t bytes) {
    pthread_mutex_lock(&gLock);
    const uint32_t h = find((uint32_t)va);
    if (h)
        for (uint32_t at = (uint32_t)va - gBuf[h].va, end = at + bytes; at < end; at = (at | (LINE - 1)) + 1)
            gCache[h].dirty[at / LINE] = 1;
    evict(rnd(3));
    pthread_mutex_unlock(&gLock);
}
/* jobs that are still expected (a job that never came), lines cleaned, copies and shader jobs run */
__attribute__((visibility("default"))) uint32_t cache_state(uint64_t v[4]) {
    pthread_mutex_lock(&gLock);
    v[0] = gCleans, v[1] = gCleaned, v[2] = gCopies, v[3] = gRan;
    const uint32_t n = gNops;
    pthread_mutex_unlock(&gLock);
    return n;
}
__attribute__((visibility("default"))) void cache_seed(uint32_t seed) {
    gRand = seed | 1;
    gMutant = getenv("CACHE_MUTANT") ? atoi(getenv("CACHE_MUTANT")) : 0;
}
#include <fcntl.h>
#include <stdarg.h>
static int our_file(const char *path, int flags,
                    ...) { /* CACHE_OFF: words of malum_off, for this process only */
    va_list ap;
    va_start(ap, flags);
    const int mode = flags & O_CREAT ? va_arg(ap, int) : 0;
    va_end(ap);
    const char *off = !strcmp(path, "/private/tmp/malum_off") ? getenv("CACHE_OFF") : NULL;
    if (!off) return open(path, flags, mode);
    int p[2];
    if (pipe(p)) return -1;
    (void)write(p[1], off, strlen(off));
    close(p[1]);
    return p[0];
}
__attribute__((used, section("__DATA,__interpose"))) static const void *const gFile[][2] = {
    {(const void *)our_file, (const void *)open}};
#else
// Host test: cache maintenance of parts of buffers, and none after a job for what it only reads ("cleanrange",
// "cleanonce", "cleanread"), lose no byte. A random program of CPU writes and reads at any offset, buffer copies, passes
// that read buffers and passes that store to them, on buffers of their own, two that overlap in a heap, and private
// ones. Every byte the CPU sees is compared with a plain copy of what it must be.
// With -DCACHE_REAL the same program runs on the Mac's own GPU: cache_test SEEDS STEPS SECONDS, no stand-in.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach.h>
#ifdef CACHE_REAL
static void cache_expect(uint32_t job, uint64_t to, uint64_t from, uint32_t bytes, uint8_t fill) {}
static void cache_wrote(uint64_t va, uint32_t bytes) {}
static uint32_t cache_state(uint64_t v[4]) {
    return v[0] = v[1] = v[2] = v[3] = 1, 0;
}
static void cache_seed(uint32_t seed) {}
#else
extern id<MTLDevice> gWebGLHostDevice;
extern mach_port_t gWebGLHostAccelerator;
void cache_expect(uint32_t job, uint64_t to, uint64_t from, uint32_t bytes, uint8_t fill);
void cache_wrote(uint64_t va, uint32_t bytes);
uint32_t cache_state(uint64_t v[4]);
void cache_seed(uint32_t seed);
#endif
static uint32_t gRandom;
static uint32_t any(uint32_t n) {
    gRandom ^= gRandom << 13, gRandom ^= gRandom >> 17, gRandom ^= gRandom << 5;
    return (uint32_t)(((uint64_t)gRandom * n) >> 32);
}
#define NEED(x)                                                                                              \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                                      \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)
static NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 v(uint i [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
     "  return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, q[i].x == 1e30f ? 0.5 : 0.25, 1); }\n"
     "fragment float4 reads(constant uint &c [[buffer(0)]]) { return unpack_unorm4x8_to_float(c); }\n"
     "vertex void stores(uint i [[vertex_id]], constant float4 *q [[buffer(0)]], device uint *o "
     "[[buffer(1)]],\n"
     "  constant uint &c [[buffer(2)]]) { o[i] = c + (q[i].x == 1e30f && q[i].y == 2e30f ? 1 : 0); }\n"
     "kernel void fill(device uint *o [[buffer(0)]], constant uint &c [[buffer(1)]], uint i "
     "[[thread_position_in_grid]]) { o[i] = c; }\n";
enum { PLAIN = 5, ALL = 9, SIZE = 1 << 16, HEAP = 3 * SIZE / 2 };
/* 0-4 shared; 5, 6 overlap in a heap; 7 private; 8 shared, larger */
static id<MTLBuffer> gBuffer[ALL];
static uint8_t gPlain[ALL][4 * SIZE], gHeapPlain[HEAP];
static uint8_t *must(uint32_t b) {
    return b == 5 ? gHeapPlain : b == 6 ? gHeapPlain + SIZE / 2 : gPlain[b];
}
static uint32_t size_of(uint32_t b) {
    return (uint32_t)gBuffer[b].length;
}
/* buffers of work that is encoded and not finished. A program may not touch those with the CPU; the stand-in runs every
 * job where it is encoded, so there the test does it all the same, and finds more. */
static uint32_t gBusy;
static void uses(uint32_t b) {
    gBusy |= b == 5 || b == 6 ? 3u << 5 : 1u << b;
}
static uint32_t cpu_buffer(void) {
    uint32_t b = any(ALL);
#ifdef CACHE_REAL
    if ((gBusy | 1u << 7) == (1u << ALL) - 1) return ALL;
    while (b == 7 || (gBusy >> b & 1))
#else
    while (b == 7)
#endif
        b = any(ALL);
    return b;
}
static void cpu_write(void) {
    const uint32_t b = cpu_buffer();
    if (b == ALL) return;
    const uint32_t at = any(size_of(b)), room = size_of(b) - at;
    const uint32_t n = 1 + any(any(2) ? (room < 300 ? room : 300) : room);
    uint8_t *to = (uint8_t *)gBuffer[b].contents + at;
    if (any(3)) {
        const uint32_t v = any(256);
        for (uint32_t i = 0; i < n; i++)
            to[i] = must(b)[at + i] = (uint8_t)(v + i * 7);
    } else { /* what is there already: the lines are dirty all the same */
        memcpy(to, must(b) + at, n);
    }
    cache_wrote(gBuffer[b].gpuAddress + at, n);
}
static uint32_t gChecked;
static void cpu_read(uint32_t b, uint32_t at, uint32_t n, uint32_t seed, uint32_t step) {
    const uint8_t *is = (const uint8_t *)gBuffer[b].contents + at, *ought = must(b) + at;
    gChecked += n;
    for (uint32_t i = 0; i < n; i++)
        if (is[i] != ought[i]) {
            printf("FAIL seed %u step %u: buffer %u byte %u is %02x, not %02x\n", seed, step, b, at + i,
                   is[i], ought[i]);
            exit(2);
        }
}
static void copy(id<MTLCommandBuffer> cb) {
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    for (uint32_t k = 1 + any(4); k; k--) {
        const uint32_t s = any(ALL), d = any(ALL);
        uint32_t from = any(size_of(s)), to = any(size_of(d)), n;
        const bool even = any(2); /* the TFU takes these, the kernel the others */
        if (even) from &= ~3u, to &= ~3u;
        n = size_of(s) - from < size_of(d) - to ? size_of(s) - from : size_of(d) - to;
        n = any(3) ? (n < 5000 ? n : 1 + any(5000)) : 1 + any(n);
        if (even) n &= ~255u;
        if (!n || (gBuffer[s].heap || s == d ? gBuffer[d].heap || s == d : false))
            continue; /* Metal: no overlap */
        const bool tfu = !((from | to) & 3) && n >= 1024 && n % 256 == 0;
        if (!tfu) cache_expect(2, gBuffer[d].gpuAddress + to, gBuffer[s].gpuAddress + from, n, 0);
        [e copyFromBuffer:gBuffer[s] sourceOffset:from toBuffer:gBuffer[d] destinationOffset:to size:n];
        memmove(must(d) + to, must(s) + from, n);
        uses(s), uses(d);
        if (!any(3)) cpu_write(); /* before the commit, between two copies */
    }
    [e endEncoding];
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        NEED(argc == 4);
#ifdef CACHE_REAL
        const uint32_t seeds = (uint32_t)atoi(argv[1]), steps = (uint32_t)atoi(argv[2]);
        const double until = CFAbsoluteTimeGetCurrent() + atof(argv[3]);
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        NEED(d);
#else
        NEED(dlopen(argv[1], RTLD_NOW));
        const uint32_t seeds = (uint32_t)atoi(argv[2]), steps = (uint32_t)atoi(argv[3]);
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        id<MTLDevice> d = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
            [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
            gWebGLHostAccelerator);
        NEED(d);
        gWebGLHostDevice = d;
#endif
        NSError *err = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:kSource options:nil error:&err];
        NEED(l);
        id<MTLRenderPipelineState> pipe[2];
        for (int i = 0; i < 2; i++) {
            MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
            r.vertexFunction = [l newFunctionWithName:i ? @"stores" : @"v"];
            if (i)
                r.rasterizationEnabled = NO;
            else
                r.fragmentFunction = [l newFunctionWithName:@"reads"];
            r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pipe[i] = [d newRenderPipelineStateWithDescriptor:r error:&err];
            if (!pipe[i]) printf("pipeline %d: %s\n", i, err.localizedDescription.UTF8String);
            NEED(pipe[i]);
        }
        id<MTLComputePipelineState> fill =
            [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"fill"] error:&err];
        NEED(fill);
        id<MTLCommandQueue> q = [d newCommandQueue];
        uint32_t seed = 1;
        for (; seed <= seeds; seed++)
            @autoreleasepool {
#ifdef CACHE_REAL
                if (CFAbsoluteTimeGetCurrent() > until) break;
#endif
                gRandom = seed * 2654435769u;
                cache_seed(seed * 40503u);
                memset(gPlain, 0, sizeof(gPlain)), memset(gHeapPlain, 0, sizeof(gHeapPlain));
                MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
                hd.type = MTLHeapTypePlacement, hd.storageMode = MTLStorageModeShared, hd.size = HEAP;
                hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
                id<MTLHeap> heap = [d newHeapWithDescriptor:hd];
                NEED(heap);
                for (uint32_t i = 0; i < ALL; i++) {
                    if (i == 5 || i == 6)
                        gBuffer[i] = [heap newBufferWithLength:SIZE
                                                       options:MTLResourceStorageModeShared
                                                        offset:i == 6 ? SIZE / 2 : 0];
                    else
                        gBuffer[i] = [d newBufferWithLength:i == 8   ? 4 * SIZE
                                                            : i == 4 ? SIZE - 4
                                                                     : SIZE
                                                    options:i == 7 ? MTLResourceStorageModePrivate
                                                                   : MTLResourceStorageModeShared];
                    NEED(gBuffer[i]);
                }
                MTLTextureDescriptor *td =
                    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                       width:64
                                                                      height:64
                                                                   mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget;
                id<MTLTexture> target = [d newTextureWithDescriptor:td];
                /* two buffers of a heap on the same bytes, whatever the random program does: the CPU writes X, a copy
                 * reads it, a job overwrites it through the other buffer, the CPU writes the same X again */
                for (uint32_t round = 0; round < 2; round++) {
                    const uint32_t at = SIZE / 2 + 128, n = 512;
                    memset((uint8_t *)gBuffer[5].contents + at, 0x5a, n), memset(gHeapPlain + at, 0x5a, n);
                    cache_wrote(gBuffer[5].gpuAddress + at, n);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
                    cache_expect(2, gBuffer[0].gpuAddress + round * 1024, gBuffer[5].gpuAddress + at, n, 0);
                    [e copyFromBuffer:gBuffer[5]
                             sourceOffset:at
                                 toBuffer:gBuffer[0]
                        destinationOffset:round * 1024
                                     size:n];
                    memset(gPlain[0] + round * 1024, 0x5a, n);
                    cache_expect(2, gBuffer[6].gpuAddress + 128, gBuffer[1].gpuAddress, n, 0);
                    [e copyFromBuffer:gBuffer[1]
                             sourceOffset:0
                                 toBuffer:gBuffer[6]
                        destinationOffset:128
                                     size:n];
                    memset(gHeapPlain + at, 0, n);
                    [e endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    NEED(cb.status == MTLCommandBufferStatusCompleted);
                    cpu_read(0, round * 1024, n, seed, round);
                    cpu_read(5, at, n, seed, round);
                }
                id<MTLCommandBuffer> cb = [q commandBuffer];
                gBusy = 0;
                uint32_t painted = 0, paint = 0;
                for (uint32_t step = 0; step < steps; step++) {
                    const uint32_t what = any(20);
                    if (what < 6) {
                        cpu_write();
                    } else if (what < 11) {
                        copy(cb);
                    } else if (what < 14) { /* a pass that reads a buffer, or stores to it */
                        const uint32_t b = any(ALL), vb = any(ALL), store = any(2);
                        MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
                        p.colorAttachments[0].texture = target;
                        p.colorAttachments[0].loadAction = MTLLoadActionClear;
                        p.colorAttachments[0].storeAction = MTLStoreActionStore;
                        const uint32_t n = 4 * (1 + any(64)), v = any(256), word = v * 0x01010101u;
                        if (store) {
                            cache_expect(0, gBuffer[b].gpuAddress, 0, n, (uint8_t)v);
                            memset(must(b), (int)v, n);
                        } else {
                            memcpy(&paint, must(b), 4);
                        }
                        painted = store ? 1 : 2;
                        uses(b), uses(vb);
                        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
                        [e setRenderPipelineState:pipe[store]];
                        [e setVertexBuffer:gBuffer[vb] offset:0 atIndex:0];
                        if (store) {
                            [e setVertexBuffer:gBuffer[b] offset:0 atIndex:1];
                            [e setVertexBytes:&word length:4 atIndex:2];
                        } else {
                            [e setFragmentBuffer:gBuffer[b] offset:0 atIndex:0];
                        }
                        [e drawPrimitives:store ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle
                              vertexStart:0
                              vertexCount:store ? n / 4 : 3];
                        [e endEncoding];
                    } else if (what < 16) { /* a dispatch that stores */
                        const uint32_t b = any(ALL), n = 1 + any(100), v = any(256);
                        const uint32_t word = v * 0x01010101u;
                        id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
                        [e setComputePipelineState:fill];
                        [e setBuffer:gBuffer[b] offset:0 atIndex:0];
                        [e setBytes:&word length:4 atIndex:1];
                        cache_expect(2, gBuffer[b].gpuAddress, 0, 4 * n, (uint8_t)v);
                        memset(must(b), (int)v, 4 * n);
                        uses(b);
                        [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                        [e endEncoding];
                    } else {
                        [cb commit];
                        gBusy = 0;
                        if (what > 16) {
                            [cb waitUntilCompleted];
                            if (cb.status != MTLCommandBufferStatusCompleted)
                                printf("%s\n", cb.error.localizedDescription.UTF8String);
                            NEED(cb.status == MTLCommandBufferStatusCompleted);
                            const uint32_t b = cpu_buffer(), at = any(size_of(b));
                            cpu_read(b, at, 1 + any(size_of(b) - at), seed, step);
                        } else {
                            [cb waitUntilCompleted];
                        }
                        uint64_t v[4];
                        NEED(!cache_state(v));
#ifdef CACHE_REAL
                        uint32_t pixel[64];
                        [target getBytes:pixel
                             bytesPerRow:256
                              fromRegion:MTLRegionMake2D(0, any(64), 64, 1)
                             mipmapLevel:0];
                        for (uint32_t i = 0; painted && i < 64; i++)
                            if (pixel[i] != (painted == 2 ? paint : 0xff000000u)) {
                                printf("FAIL seed %u step %u: the pass painted %08x, not %08x\n", seed, step,
                                       pixel[i], painted == 2 ? paint : 0xff000000u);
                                exit(2);
                            }
#endif
                        cb = [q commandBuffer];
                    }
                }
                [cb commit];
                [cb waitUntilCompleted];
                for (uint32_t b = 0; b < ALL; b++)
                    if (b != 7) cpu_read(b, 0, size_of(b), seed, steps);
            }
        uint64_t v[4];
        NEED(!cache_state(v) && v[2] && v[3]);
#ifdef CACHE_REAL
        printf("%u programs, %u bytes compared on %s\nPASSED\n", seed - 1, gChecked, d.name.UTF8String);
        return 0;
#endif
        printf(
            "%u bytes compared, %llu cleans of %llu MB, %llu copies by the TFU, %llu shader jobs\nPASSED\n",
            gChecked, v[0], v[1] >> 20, v[2], v[3]);
    }
    return 0;
}
#endif
