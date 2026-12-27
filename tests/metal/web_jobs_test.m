#ifdef WEBGL_HOST_INTERPOSE
// libwebjobs.dylib: the accelerator stand-in of webgl_host_test.m, whose jobs run on picture_model.h.
// WEB_JOBS_OFF: words that count as written in /private/tmp/malum_off, for this process only.
#include <stdio.h>
static FILE *gTrace; /* WEB_JOBS_TRACE=FILE: each job's draws, see picture_model.h */
#define PM_TRACE gTrace
#include "picture_model.h"
static void host_model(uint32_t method, const void *rec);
#define WEBGL_HOST_MODEL host_model
#include "webgl_host_test.m"
#include <fcntl.h>
#include <stdarg.h>
static uint8_t *pm_at(uint32_t va, uint32_t *left, uint32_t *base) {
    uint32_t lo = 1, hi = gBufs; /* addresses only grow */
    while (lo < hi) {
        const uint32_t m = (lo + hi) / 2;
        if (gBuf[m].va + gBuf[m].size <= va)
            lo = m + 1;
        else
            hi = m;
    }
    if (lo >= gBufs || va < gBuf[lo].va || !gBuf[lo].mem) return NULL;
    *base = gBuf[lo].va;
    *left = gBuf[lo].size - (va - gBuf[lo].va);
    return (uint8_t *)gBuf[lo].mem + (va - gBuf[lo].va);
}
static uint64_t gPictures;
static uint32_t gOwn[32], gOwns;
/* The program's own textures; the plug-in draws into memory of its own as well. NULL: none any more. */
__attribute__((visibility("default"))) void web_jobs_own(const uint32_t *handles, uint32_t n) {
    pthread_mutex_lock(&gLock);
    gOwns = 0;
    for (uint32_t i = 0; handles && i < n && i < 32; i++)
        gOwn[gOwns++] = handles[i] < BUFFERS ? gBuf[handles[i]].va : 0;
    pthread_mutex_unlock(&gLock);
}
static bool own(uint32_t base) {
    for (uint32_t i = 0; i < gOwns; i++)
        if (gOwn[i] == base) return true;
    return false;
}
static void host_model(uint32_t method, const void *rec) {
    if (method == MALUM_SUBMIT_CL2 || method == MALUM_SUBMIT_CL) {
        const MalumClJob *c = method == MALUM_SUBMIT_CL ? rec : &((const MalumQueuedCl *)rec)->cl;
        pm_cl(c->bcl_start, c->bcl_end, c->rcl_start, c->rcl_end);
    } else if (method == MALUM_SUBMIT_TFU2 || method == MALUM_SUBMIT_TFU) {
        const MalumTfuJob *t = method == MALUM_SUBMIT_TFU ? rec : &((const MalumQueuedTfu *)rec)->tfu;
        pm_tfu(t->icfg, t->iia, t->iis, t->ios, t->ioa, t->ioc);
    } else if (method == MALUM_SUBMIT_CSD2 || method == MALUM_SUBMIT_CSD) {
        /* A dispatch is not run, but it finds every picture as the passes before it left them. Only the program's own,
         * told by its 15 threads: the plug-in uploads with dispatches too, and slices any that takes long by the clock,
         * which this model's own work runs up. */
        const MalumCsdJob *j = method == MALUM_SUBMIT_CSD ? rec : &((const MalumQueuedCsd *)rec)->csd;
        if ((((const uint32_t *)j)[3] & 0xff) != 15) return;
        uint64_t sum = 0; /* in any order: jobs that do not depend on each other may change places */
        for (uint32_t i = 0; i < pm_ntargets; i++) {
            const struct pm_target *t = &pm_targets[i];
            uint32_t left, base;
            if (!pm_at(t->va, &left, &base) || !own(base)) continue;
            const uint64_t h = pm_raster_hash(t->va, t->stride, t->w, t->h, t->cpp);
            for (uint32_t k = 0; k < gOwns; k++)
                if (gOwn[k] == base)
                    PM_LOG("C texture %u %ux%u+%u %016llx\n", k, t->w, t->h, t->va - base,
                           (unsigned long long)h);
            sum += h;
        }
        PM_LOG("DISPATCH %016llx\n", (unsigned long long)sum);
        gPictures = pm_mix(gPictures, sum);
    }
}
__attribute__((constructor)) static void trace(void) {
    if (getenv("WEB_JOBS_TRACE")) gTrace = fopen(getenv("WEB_JOBS_TRACE"), "w");
}
__attribute__((visibility("default"))) void web_jobs_totals(uint64_t t[8]) {
    pthread_mutex_lock(&gLock);
    run_late(UINT64_MAX);
    const uint64_t v[8] = {pm.jobs,         pm.copies,     pm.store_bytes,
                           pm.tiled_bytes,  pm.copy_bytes, pm.errors + (pm.unknown_textures << 32),
                           gWebGLHostStray, gPictures};
    memcpy(t, v, sizeof(v));
    gPictures = 0, pm_ntargets = 0; /* the next program has its own */
    if (pm.errors || pm.unknown_textures) fprintf(stderr, "model: %s\n", pm_why);
    pthread_mutex_unlock(&gLock);
}
static int our_file(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    const int mode = flags & O_CREAT ? va_arg(ap, int) : 0;
    va_end(ap);
    const char *off = !strcmp(path, "/private/tmp/malum_off") ? getenv("WEB_JOBS_OFF")
                      : !strcmp(path, "/private/tmp/malum_on")
                          ? getenv("WEB_JOBS_ON") /* mergestat: why passes ran */
                          : NULL;
    if (!off) return open(path, flags, mode);
    int p[2];
    if (pipe(p)) return -1;
    (void)write(p[1], off, strlen(off));
    (void)write(p[1], "\n", 1);
    close(p[1]);
    return p[0];
}
__attribute__((used, section("__DATA,__interpose"))) static const void *const gFile[][2] = {
    {(const void *)our_file, (const void *)open}};
#else
// Host test: render passes that go on where an earlier one on the same target stopped ("passmerge", "mergestore") leave
// the same bytes as a job per pass. A random program of passes, copies, dispatches and CPU access, as a page is drawn:
// each run prints a hash of every texture and buffer the CPU reads. metal.sh runs it with the words off and on and
// compares; the jobs run on a model (picture_model.h), as there is no V3D here.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <unistd.h>
extern id<MTLDevice> gWebGLHostDevice;
extern mach_port_t gWebGLHostAccelerator;
void web_jobs_totals(uint64_t t[8]);
void web_jobs_own(const uint32_t *handles, uint32_t n);

static uint32_t gRandom;
static uint32_t any(uint32_t n) {
    gRandom ^= gRandom << 13, gRandom ^= gRandom >> 17, gRandom ^= gRandom << 5;
    return (uint32_t)(((uint64_t)gRandom * n) >> 32);
}
static uint64_t hash(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
static BOOL gSay; /* WEB_JOBS_SAY=1: what the program does */
#define SAY(...) (gSay ? (void)printf(__VA_ARGS__) : (void)0)
#define NEED(x)                                                                                              \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                                      \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 p [[position]]; float2 t; };\n"
     "vertex V v(uint i [[vertex_id]], uint n [[instance_id]], constant float4 *q [[buffer(0)]]) {\n"
     "  V o; o.p = float4(q[i].xy + float(n) * 0.1, 0, 1); o.t = q[i].zw; return o; }\n"
     "fragment float4 paint(V in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n"
     "fragment float4 image(V in [[stage_in]], constant float4 &c [[buffer(0)]], texture2d<float> t "
     "[[texture(0)]]) {\n"
     "  return t.sample(sampler(filter::linear), in.t) * c; }\n"
     "fragment float4 two(V in [[stage_in]], constant float4 &c [[buffer(0)]], texture2d<float> t "
     "[[texture(0)]],\n"
     "  texture2d<float> m [[texture(1)]]) { sampler s; return t.sample(s, in.t) * m.sample(s, in.t).a + c; "
     "}\n"
     "kernel void count(texture2d<float> t [[texture(0)]], device uint *o [[buffer(0)]], uint2 p "
     "[[thread_position_in_grid]]) {\n"
     "  o[p.y * 64 + p.x] = uint(t.read(p).x * 255); }\n";

enum { TEXTURES = 14, BUFFERS = 4, KINDS = 5, BLENDS = 4 };
static const MTLPixelFormat kFormat[KINDS] = {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm,
                                              MTLPixelFormatRGBA16Float, MTLPixelFormatBGRA8Unorm_sRGB,
                                              MTLPixelFormatR8Unorm};
static const uint32_t kBytes[KINDS] = {4, 4, 8, 4, 1};
static id<MTLTexture> gTexture[TEXTURES];
static uint32_t gKind[TEXTURES];
static id<MTLBuffer> gBuffer[BUFFERS], gRing, gPaper; /* gPaper: the memory of texture 0 */
static uint32_t gRingAt;
static id<MTLRenderPipelineState> gPipeline[2][KINDS][KINDS + 1][3]
                                           [BLENDS]; /* depth; second: format of target 1, or none */
static id<MTLTexture> gDepth[4];                     /* one for each size of target, made when it is needed */
static id<MTLDepthStencilState> gCloser;
static BOOL gWithDepth; /* the pass that is encoded has one */

static id<MTLRenderPipelineState> pipeline(id<MTLDevice> d, id<MTLLibrary> l, uint32_t kind, uint32_t second,
                                           uint32_t shader, uint32_t blend) {
    id<MTLRenderPipelineState> __strong *p = &gPipeline[gWithDepth][kind][second][shader][blend];
    if (*p) return *p;
    MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
    r.vertexFunction = [l newFunctionWithName:@"v"];
    r.fragmentFunction = [l newFunctionWithName:@[ @"paint", @"image", @"two" ][shader]];
    r.colorAttachments[0].pixelFormat = kFormat[kind];
    if (second < KINDS)
        r.colorAttachments[1].pixelFormat = kFormat[second], r.colorAttachments[1].writeMask = 0;
    if (gWithDepth) r.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    MTLRenderPipelineColorAttachmentDescriptor *c = r.colorAttachments[0];
    c.blendingEnabled = blend > 0;
    if (blend == 1)
        c.destinationRGBBlendFactor = c.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    if (blend == 2)
        c.sourceRGBBlendFactor = MTLBlendFactorBlendColor,
        c.destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
    if (blend == 3)
        c.destinationRGBBlendFactor = MTLBlendFactorOne,
        c.writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskAlpha;
    NSError *e = nil;
    *p = [d newRenderPipelineStateWithDescriptor:r error:&e];
    if (!*p) printf("pipeline: %s\n", e.localizedDescription.UTF8String);
    NEED(*p);
    return *p;
}
static BOOL same_memory(uint32_t a, uint32_t b) {
    return a == b || (gTexture[a].iosurface && gTexture[a].iosurface == gTexture[b].iosurface);
}
/* vertices: fresh bytes of a shared buffer that is filled piece by piece, as CoreGraphics does it */
static NSUInteger quad(void) {
    float q[6][4];
    const float x = (float)any(100) / 100 - 1, y = (float)any(100) / 100 - 1, w = (float)any(100) / 100;
    for (int i = 0; i < 6; i++) {
        const int right = i == 1 || i == 2 || i == 4, up = i == 2 || i == 4 || i == 5;
        q[i][0] = x + (float)right * w, q[i][1] = y + (float)up * w, q[i][2] = (float)right,
        q[i][3] = (float)up;
    }
    if (gRingAt + sizeof(q) > gRing.length) return NSUIntegerMax;
    memcpy((uint8_t *)gRing.contents + gRingAt, q, sizeof(q));
    const NSUInteger at = gRingAt;
    gRingAt += (sizeof(q) + 255) & ~255u;
    return at;
}
static void pass(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandBuffer> cb) {
    /* mostly by turns on the same few, which is what there is to merge */
    static uint32_t recent;
    const uint32_t t = any(3) ? (recent + any(3)) % TEXTURES : (recent = any(TEXTURES));
    const uint32_t w = (uint32_t)gTexture[t].width, h = (uint32_t)gTexture[t].height;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = gTexture[t];
    p.colorAttachments[0].loadAction = any(3) ? MTLLoadActionLoad : MTLLoadActionClear;
    p.colorAttachments[0].clearColor = MTLClearColorMake(any(5) / 4.0, any(5) / 4.0, 0.5, 1);
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    uint32_t second = KINDS;
    if (!any(16))
        for (uint32_t i = 0; i < TEXTURES; i++)
            if (!same_memory(i, t) && gTexture[i].width == w && gTexture[i].height == h) {
                second = gKind[i];
                p.colorAttachments[1].texture = gTexture[i];
                p.colorAttachments[1].loadAction = MTLLoadActionLoad;
                p.colorAttachments[1].storeAction = MTLStoreActionStore;
                break;
            }
    gWithDepth = !any(4);
    if (gWithDepth) {
        uint32_t i = 0;
        while (gDepth[i] && (gDepth[i].width != w || gDepth[i].height != h))
            i++;
        if (!gDepth[i]) {
            MTLTextureDescriptor *z =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                   width:w
                                                                  height:h
                                                               mipmapped:NO];
            z.usage = MTLTextureUsageRenderTarget;
            z.storageMode = MTLStorageModePrivate;
            gDepth[i] = [d newTextureWithDescriptor:z];
        }
        p.depthAttachment.texture = gDepth[i];
        p.depthAttachment.loadAction = any(2) ? MTLLoadActionLoad : MTLLoadActionClear;
        p.depthAttachment.storeAction = any(3) ? MTLStoreActionStore : MTLStoreActionDontCare;
    }
    SAY(" pass on %u (%ux%u kind %u%s) %s%s:", t, w, h, gKind[t], gWithDepth ? " depth" : "",
        p.colorAttachments[0].loadAction == MTLLoadActionLoad ? "load" : "clear",
        second < KINDS ? " and a second" : "");
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    NEED(e);
    if (gWithDepth) [e setDepthStencilState:gCloser];
    for (uint32_t n = any(16) ? any(5) : 40 + any(200); n; n--) {
        const uint32_t shader = any(3);
        [e setRenderPipelineState:pipeline(d, l, gKind[t], second, shader, any(BLENDS))];
        const NSUInteger at = quad();
        if (at == NSUIntegerMax) break;
        [e setVertexBuffer:gRing offset:at atIndex:0];
        const float c[4] = {any(9) / 8.0f, any(9) / 8.0f, any(9) / 8.0f, any(9) / 8.0f};
        [e setFragmentBytes:c length:sizeof(c) atIndex:0];
        if (t && !any(12)) { /* a colour from a picture's memory, read as it is */
            SAY(" paper");
            [e setFragmentBuffer:gPaper offset:any(8) * 256 atIndex:0];
        }
        for (uint32_t k = 0; k < shader; k++) {
            uint32_t from = any(TEXTURES);
            while (same_memory(from, t) || gTexture[from] == p.colorAttachments[1].texture)
                from = any(TEXTURES);
            [e setFragmentTexture:gTexture[from] atIndex:k];
            SAY(" %u", from);
        }
        if (!any(4)) [e setBlendColorRed:any(5) / 4.0f green:0.5 blue:0.25 alpha:1];
        if (!any(2)) {
            const uint32_t x = any(w), y = any(h);
            [e setScissorRect:(MTLScissorRect){x, y, 1 + any(w - x), 1 + any(h - y)}];
        }
        if (any(4))
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        else
            [e drawPrimitives:MTLPrimitiveTypeTriangle
                  vertexStart:0
                  vertexCount:6
                instanceCount:1 + any(3)
                 baseInstance:any(3)];
        SAY(",");
    }
    SAY("\n");
    [e endEncoding];
    gWithDepth = NO;
}
static void copies(id<MTLCommandBuffer> cb) {
    id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
    const uint32_t from = any(TEXTURES), k = any(BUFFERS);
    const MTLSize s = {gTexture[from].width, gTexture[from].height, 1};
    const NSUInteger row = (s.width * kBytes[gKind[from]] + 255) & ~255ull;
    SAY(" copy from %u\n", from);
    const uint32_t how = any(4);
    if (how == 3) { /* what passes left in a buffer, to another one; and whole textures: both by copy jobs */
        [b copyFromBuffer:gPaper
                 sourceOffset:0
                     toBuffer:gBuffer[k]
            destinationOffset:4096 * any(8)
                         size:4096];
        for (uint32_t to = 1; to < TEXTURES; to++)
            if (!same_memory(from, to) && gKind[to] == gKind[from] && gTexture[to].width == s.width &&
                gTexture[to].height == s.height) {
                [b copyFromTexture:gTexture[from]
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:(MTLOrigin){0, 0, 0}
                           sourceSize:s
                            toTexture:gTexture[to]
                     destinationSlice:0
                     destinationLevel:0
                    destinationOrigin:(MTLOrigin){0, 0, 0}];
                break;
            }
    } else if (how) {
        [b copyFromTexture:gTexture[from]
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:(MTLOrigin){0, 0, 0}
                          sourceSize:s
                            toBuffer:gBuffer[k]
                   destinationOffset:0
              destinationBytesPerRow:row
            destinationBytesPerImage:row * s.height];
    } else {
        for (uint32_t to = 0; to < TEXTURES; to++)
            if (!same_memory(from, to) && gKind[to] == gKind[from]) {
                const MTLSize part = {MIN(s.width, gTexture[to].width) / 2,
                                      MIN(s.height, gTexture[to].height) / 2, 1};
                [b copyFromTexture:gTexture[from]
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:(MTLOrigin){0, 0, 0}
                           sourceSize:part
                            toTexture:gTexture[to]
                     destinationSlice:0
                     destinationLevel:0
                    destinationOrigin:(MTLOrigin){any(9), any(9), 0}];
                break;
            }
    }
    [b endEncoding];
}
static void poke(uint32_t t) { /* the CPU writes into a corner of a texture */
    static uint32_t some[64 * 64 * 2];
    for (uint32_t k = 0; k < 64 * 64 * 2; k++)
        some[k] = gKind[t] == 2 ? 0x3c003800u : any(UINT32_MAX);
    const uint32_t w = 1 + any(33), n = 1 + any(20);
    [gTexture[t] replaceRegion:MTLRegionMake2D(0, 0, w, n)
                   mipmapLevel:0
                     withBytes:some
                   bytesPerRow:w * kBytes[gKind[t]]];
}
static uint64_t look(uint64_t h, uint32_t t) {
    static uint8_t bytes[512 * 512 * 8];
    const NSUInteger w = gTexture[t].width, n = gTexture[t].height, row = w * kBytes[gKind[t]];
    [gTexture[t] getBytes:bytes bytesPerRow:row fromRegion:MTLRegionMake2D(0, 0, w, n) mipmapLevel:0];
    return hash(h, bytes, row * n);
}

/* Two textures of one IOSurface have a tiled copy each. What is written through one has to be seen through the other
 * at once: the picture must be the one a write through the sampled texture itself gives, and not the one from before.
 * The random programs hit this too rarely to notice when it breaks. */
enum { BY_CPU, BY_PASS, BY_BLIT, WRITERS };
static void draw_one(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandBuffer> cb, id<MTLTexture> to,
                     id<MTLTexture> from) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = to;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    static const float all[6][4] = {{-1, -1, 0, 0}, {1, -1, 1, 0}, {1, 1, 1, 1},
                                    {-1, -1, 0, 0}, {1, 1, 1, 1},  {-1, 1, 0, 1}};
    static const float white[4] = {1, 1, 1, 1};
    [e setRenderPipelineState:pipeline(d, l, 0, KINDS, 1, 0)];
    [e setVertexBytes:all length:sizeof(all) atIndex:0];
    [e setFragmentBytes:white length:sizeof(white) atIndex:0];
    [e setFragmentTexture:from atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [e endEncoding];
}
static void read_one(id<MTLCommandBuffer> cb, id<MTLComputePipelineState> count, id<MTLTexture> t,
                     id<MTLBuffer> counts) {
    id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:count];
    [c setTexture:t atIndex:0];
    [c setBuffer:counts offset:0 atIndex:0];
    [c dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(5, 3, 1)];
    [c endEncoding];
}
/* 'through': the texture that is written, 0 or 1 (which is the one sampled), or -1: nothing is written.
 * 'kernelBehind': a kernel samples it after the write, whose pass the GPU has not run yet, and leaves its copy to the
 * pass that comes then. */
static uint64_t sibling_picture(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandQueue> q,
                                id<MTLComputePipelineState> count, int writer, int through,
                                BOOL sampledByKernel, BOOL commitBetween, BOOL kernelBehind) {
    static uint32_t before[200 * 120], after[200 * 120];
    for (uint32_t i = 0; i < 200 * 120; i++)
        before[i] = i * 2654435761u, after[i] = ~before[i];
    const MTLRegion all = MTLRegionMake2D(0, 0, 200, 120);
    MTLTextureDescriptor *t =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:200
                                                          height:120
                                                       mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @200,
        (id)kIOSurfaceHeight : @120,
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfacePixelFormat : @(0x42475241)
    });
    NEED(io);
    id<MTLTexture> of[2] = {[d newTextureWithDescriptor:t iosurface:io plane:0],
                            [d newTextureWithDescriptor:t iosurface:io plane:0]};
    id<MTLTexture> source = [d newTextureWithDescriptor:t], out = [d newTextureWithDescriptor:t];
    id<MTLBuffer> counts = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    NEED(of[0] && of[1] && source && out && counts);
    [of[0] replaceRegion:all mipmapLevel:0 withBytes:before bytesPerRow:800];
    [source replaceRegion:all mipmapLevel:0 withBytes:after bytesPerRow:800];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    if (sampledByKernel)
        read_one(cb, count, of[1], counts);
    else
        draw_one(d, l, cb, out, of[1]);
    if (commitBetween) {
        [cb commit];
        [cb waitUntilCompleted];
        cb = [q commandBuffer];
    }
    if (through >= 0 && writer == BY_CPU)
        [of[through] replaceRegion:all mipmapLevel:0 withBytes:after bytesPerRow:800];
    if (through >= 0 && writer == BY_PASS) draw_one(d, l, cb, of[through], source);
    if (through >= 0 && writer == BY_BLIT) {
        id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        [b copyFromTexture:source
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:(MTLOrigin){0, 0, 0}
                   sourceSize:all.size
                    toTexture:of[through]
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:(MTLOrigin){0, 0, 0}];
        [b endEncoding];
        /* the model does not run the kernel that copies: this is what it leaves in memory */
        const size_t row = IOSurfaceGetBytesPerRow(io);
        for (size_t y = 0; y < 120; y++)
            memcpy((uint8_t *)IOSurfaceGetBaseAddress(io) + y * row, after + y * 200, 800);
    }
    if (kernelBehind) read_one(cb, count, of[1], counts);
    draw_one(d, l, cb, out, of[1]);
    [cb commit];
    [cb waitUntilCompleted];
    NEED(cb.status == MTLCommandBufferStatusCompleted);
    CFRelease(io);
    static uint8_t bytes[200 * 120 * 4];
    [out getBytes:bytes bytesPerRow:800 fromRegion:all mipmapLevel:0];
    return hash(0xcbf29ce484222325ull, bytes, sizeof(bytes));
}
static void siblings(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandQueue> q,
                     id<MTLComputePipelineState> count) {
    static const char *const by[WRITERS] = {"replaceRegion:", "a pass", "a blit"};
    int bad = 0;
    for (int k = 0; k < WRITERS * 8; k++)
        @autoreleasepool {
            const int writer = k / 8;
            const BOOL kernel = k & 1, commit = (k & 2) != 0, behind = (k & 4) != 0;
            const uint64_t none = sibling_picture(d, l, q, count, writer, -1, kernel, commit, behind);
            const uint64_t itself = sibling_picture(d, l, q, count, writer, 1, kernel, commit, behind);
            const uint64_t sibling = sibling_picture(d, l, q, count, writer, 0, kernel, commit, behind);
            if (itself != none && sibling == itself) continue;
            printf("sibling texture written by %s, copy made for a %s%s%s: %s\n", by[writer],
                   kernel ? "kernel" : "pass", commit ? ", in the command buffer before" : "",
                   behind ? ", a kernel reads it next" : "",
                   itself == none ? "even a write to the texture itself does not show"
                                  : "the old picture is still used");
            bad++;
        }
    NEED(!bad);
    uint64_t t[8];
    web_jobs_totals(t);
    NEED(!t[5] && !t[6]);
}

/* Regression test for pass-merge (mfrp_pass_resume) stale setbytes_cache across encoders:
 * Encoder 1 draws with setFragmentBytes(colorA) and deallocates (freeing its 16-byte copy);
 * Encoder 2 resumes the kept mfrp_pass on the same target with _bytesGen reset to 0 and calls
 * setFragmentBytes(colorB). If mfrp_pass_resume leaves setbytes_cache populated and malloc reuses
 * Encoder 1's 16-byte buffer address, Encoder 2 silently draws colorA instead of colorB, so the
 * merged passes diverge from the identical two passes separated by a commit. */
static uint64_t draw_two_passes(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandQueue> q,
                                id<MTLTexture> rt, const float first_color[4],
                                const float second_color[4], BOOL commit_between) {
    static const float quad_v[6][4] = {{-1, -1, 0, 0}, {1, -1, 1, 0}, {1, 1, 1, 1},
                                       {-1, -1, 0, 0}, {1, 1, 1, 1},  {-1, 1, 0, 1}};
    id<MTLRenderPipelineState> pso = pipeline(d, l, 0, KINDS, 0, 0);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    @autoreleasepool {
        MTLRenderPassDescriptor *p1 = [MTLRenderPassDescriptor renderPassDescriptor];
        p1.colorAttachments[0].texture = rt;
        p1.colorAttachments[0].loadAction = MTLLoadActionClear;
        p1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:p1];
        NEED(e1);
        [e1 setRenderPipelineState:pso];
        [e1 setVertexBytes:quad_v length:sizeof(quad_v) atIndex:0];
        [e1 setFragmentBytes:first_color length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];
    }
    if (commit_between) {
        [cb commit];
        [cb waitUntilCompleted];
        NEED(cb.status == MTLCommandBufferStatusCompleted);
        cb = [q commandBuffer];
    }
    @autoreleasepool {
        MTLRenderPassDescriptor *p2 = [MTLRenderPassDescriptor renderPassDescriptor];
        p2.colorAttachments[0].texture = rt;
        p2.colorAttachments[0].loadAction = MTLLoadActionLoad;
        p2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:p2];
        NEED(e2);
        [e2 setRenderPipelineState:pso];
        [e2 setVertexBytes:quad_v length:sizeof(quad_v) atIndex:0];
        [e2 setFragmentBytes:second_color length:16 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    NEED(cb.status == MTLCommandBufferStatusCompleted);
    static uint8_t bytes[64 * 64 * 4];
    [rt getBytes:bytes bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    return hash(0xcbf29ce484222325ull, bytes, sizeof(bytes));
}
static void passmerge_setbytes_isolation(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandQueue> q) {
    static const float colorA[4] = {0.875f, 0.125f, 0.5f, 1.0f};
    static const float colorB[4] = {0.25f, 0.75f, 0.125f, 1.0f};
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:64
                                                          height:64
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [d newTextureWithDescriptor:td];
    NEED(rt);
    const uint64_t refAB = draw_two_passes(d, l, q, rt, colorA, colorB, YES);
    const uint64_t refAA = draw_two_passes(d, l, q, rt, colorA, colorA, YES);
    NEED(refAB != refAA);
    int bad = 0;
    for (int i = 0; i < 4; i++) {
        const uint64_t got = draw_two_passes(d, l, q, rt, colorA, colorB, NO);
        if (got != refAB) {
            printf("passmerge setFragmentBytes stale cache iter %d: got %016llx, want %016llx (stale_AA=%016llx)\n",
                   i, (unsigned long long)got, (unsigned long long)refAB, (unsigned long long)refAA);
            bad++;
        }
    }
    NEED(!bad);
    uint64_t t[8];
    web_jobs_totals(t);
    NEED(!t[5] && !t[6]);
}

/* Regression test for mf_job_new_part() partial bcl_cache invalidation on pass-merge resume:
 * Part 0 draws with blend=true and blend_color=bc1 (setting bc->blend_color_valid=true, bc->blend_color_f16=bc1).
 * mf_job_new_part() emits a zeroed BLEND_CONSTANT_COLOR {0,0,0,0} for Part 1. If it only clears
 * bcl_cache.valid without clearing blend_color_valid, a Part 1 first draw with blend=false (or without
 * setBlendColor) sets bc->valid=true, causing a subsequent Part 1 blended draw reusing bc1 to hit the
 * stale cache and suppress BLEND_CONSTANT_COLOR, leaving {0,0,0,0} active in hardware. */
static uint64_t draw_blend_resume_seq(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandQueue> q,
                                      id<MTLTexture> rt, const float p0_bc[4],
                                      BOOL p1_d0_blend, const float *p1_d0_bc,
                                      const float *p1_d1_bc, const float *p1_d2_bc,
                                      BOOL commit_between) {
    static const float quad_v[6][4] = {{-1, -1, 0, 0}, {1, -1, 1, 0}, {1, 1, 1, 1},
                                       {-1, -1, 0, 0}, {1, 1, 1, 1},  {-1, 1, 0, 1}};
    static const float colorP0[4] = {0.875f, 0.125f, 0.5f, 1.0f};
    static const float colorD0[4] = {0.25f, 0.75f, 0.125f, 1.0f};
    static const float colorD1[4] = {0.5f, 0.25f, 0.75f, 1.0f};
    static const float colorD2[4] = {0.125f, 0.5f, 0.875f, 1.0f};
    id<MTLRenderPipelineState> pso_noblend = pipeline(d, l, 0, KINDS, 0, 0);
    id<MTLRenderPipelineState> pso_bc = pipeline(d, l, 0, KINDS, 0, 2);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    @autoreleasepool {
        MTLRenderPassDescriptor *p1 = [MTLRenderPassDescriptor renderPassDescriptor];
        p1.colorAttachments[0].texture = rt;
        p1.colorAttachments[0].loadAction = MTLLoadActionClear;
        p1.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
        p1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:p1];
        NEED(e1);
        [e1 setRenderPipelineState:pso_bc];
        [e1 setVertexBytes:quad_v length:sizeof(quad_v) atIndex:0];
        [e1 setFragmentBytes:colorP0 length:16 atIndex:0];
        [e1 setBlendColorRed:p0_bc[0] green:p0_bc[1] blue:p0_bc[2] alpha:p0_bc[3]];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];
    }
    if (commit_between) {
        [cb commit];
        [cb waitUntilCompleted];
        NEED(cb.status == MTLCommandBufferStatusCompleted);
        cb = [q commandBuffer];
    }
    @autoreleasepool {
        MTLRenderPassDescriptor *p2 = [MTLRenderPassDescriptor renderPassDescriptor];
        p2.colorAttachments[0].texture = rt;
        p2.colorAttachments[0].loadAction = MTLLoadActionLoad;
        p2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:p2];
        NEED(e2);
        [e2 setRenderPipelineState:p1_d0_blend ? pso_bc : pso_noblend];
        [e2 setVertexBytes:quad_v length:sizeof(quad_v) atIndex:0];
        [e2 setFragmentBytes:colorD0 length:16 atIndex:0];
        if (p1_d0_bc)
            [e2 setBlendColorRed:p1_d0_bc[0] green:p1_d0_bc[1] blue:p1_d0_bc[2] alpha:p1_d0_bc[3]];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        [e2 setRenderPipelineState:pso_bc];
        [e2 setVertexBytes:quad_v length:sizeof(quad_v) atIndex:0];
        [e2 setFragmentBytes:colorD1 length:16 atIndex:0];
        if (p1_d1_bc)
            [e2 setBlendColorRed:p1_d1_bc[0] green:p1_d1_bc[1] blue:p1_d1_bc[2] alpha:p1_d1_bc[3]];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        if (p1_d2_bc) {
            [e2 setRenderPipelineState:pso_bc];
            [e2 setVertexBytes:quad_v length:sizeof(quad_v) atIndex:0];
            [e2 setFragmentBytes:colorD2 length:16 atIndex:0];
            [e2 setBlendColorRed:p1_d2_bc[0] green:p1_d2_bc[1] blue:p1_d2_bc[2] alpha:p1_d2_bc[3]];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [e2 endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    NEED(cb.status == MTLCommandBufferStatusCompleted);
    static uint8_t bytes[64 * 64 * 4];
    [rt getBytes:bytes bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    return hash(0xcbf29ce484222325ull, bytes, sizeof(bytes));
}
static void passmerge_blend_resume_isolation(id<MTLDevice> d, id<MTLLibrary> l, id<MTLCommandQueue> q) {
    static const float bc1[4] = {0.75f, 0.5f, 0.25f, 1.0f};
    static const float bc2[4] = {0.25f, 0.5f, 0.25f, 1.0f};
    static const float bc0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:64
                                                          height:64
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> rt = [d newTextureWithDescriptor:td];
    NEED(rt);
    int bad = 0;

    /* Case 1 (minimal repro): resumed pass Draw 0 blend=false, Draw 1 blend=true reusing Part 0's bc1 */
    const uint64_t want1 = draw_blend_resume_seq(d, l, q, rt, bc1, NO, NULL, bc1, NULL, YES);
    const uint64_t zero1 = draw_blend_resume_seq(d, l, q, rt, bc1, NO, NULL, bc0, NULL, YES);
    NEED(want1 != zero1);
    const uint64_t got1 = draw_blend_resume_seq(d, l, q, rt, bc1, NO, NULL, bc1, NULL, NO);
    if (got1 != want1) {
        printf("passmerge blend_resume case1 (blend=false then reuse bc1): got %016llx, want %016llx (buggy_zero=%016llx)\n",
               (unsigned long long)got1, (unsigned long long)want1, (unsigned long long)zero1);
        bad++;
    }

    /* Case 2: resumed pass Draw 0 blend=true immediately reusing Part 0's bc1 */
    const uint64_t want2 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, bc1, bc1, NULL, YES);
    const uint64_t zero2 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, bc0, bc0, NULL, YES);
    NEED(want2 != zero2);
    const uint64_t got2 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, bc1, bc1, NULL, NO);
    if (got2 != want2) {
        printf("passmerge blend_resume case2 (blend=true reuse bc1): got %016llx, want %016llx (buggy_zero=%016llx)\n",
               (unsigned long long)got2, (unsigned long long)want2, (unsigned long long)zero2);
        bad++;
    }

    /* Case 3: resumed pass Draw 0 blend=true using Metal default {0,0,0,0} (no setBlendColor), Draw 1 sets bc1 */
    const uint64_t want3 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, NULL, bc1, NULL, YES);
    const uint64_t zero3 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, NULL, bc0, NULL, YES);
    const uint64_t leak3 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, bc1, bc1, NULL, YES);
    NEED(want3 != zero3 && want3 != leak3);
    const uint64_t got3 = draw_blend_resume_seq(d, l, q, rt, bc1, YES, NULL, bc1, NULL, NO);
    if (got3 != want3) {
        printf("passmerge blend_resume case3 (default zero then bc1): got %016llx, want %016llx (buggy_zero=%016llx leak=%016llx)\n",
               (unsigned long long)got3, (unsigned long long)want3, (unsigned long long)zero3, (unsigned long long)leak3);
        bad++;
    }

    /* Case 4: resumed pass Draw 0 blend=false, Draw 1 sets bc2, Draw 2 reuses Part 0's bc1 */
    const uint64_t want4 = draw_blend_resume_seq(d, l, q, rt, bc1, NO, NULL, bc2, bc1, YES);
    const uint64_t zero4 = draw_blend_resume_seq(d, l, q, rt, bc1, NO, NULL, bc2, bc0, YES);
    NEED(want4 != zero4);
    const uint64_t got4 = draw_blend_resume_seq(d, l, q, rt, bc1, NO, NULL, bc2, bc1, NO);
    if (got4 != want4) {
        printf("passmerge blend_resume case4 (blend=false then bc2 then bc1): got %016llx, want %016llx (buggy_zero=%016llx)\n",
               (unsigned long long)got4, (unsigned long long)want4, (unsigned long long)zero4);
        bad++;
    }

    NEED(!bad);
    uint64_t t[8];
    web_jobs_totals(t);
    NEED(!t[5] && !t[6]);
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    gSay = getenv("WEB_JOBS_SAY") != NULL;
    @autoreleasepool {
        NEED(argc == 4 && dlopen(argv[1], RTLD_NOW));
        const uint32_t seeds = (uint32_t)atoi(argv[2]), steps = (uint32_t)atoi(argv[3]);
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        id<MTLDevice> d = ((id(*)(id, SEL, mach_port_t))objc_msgSend)(
            [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
            gWebGLHostAccelerator);
        NEED(d);
        gWebGLHostDevice = d;
        NSError *err = nil;
        id<MTLLibrary> l = [d newLibraryWithSource:kSource options:nil error:&err];
        if (!l) printf("library: %s\n", err.localizedDescription.UTF8String);
        NEED(l);
        id<MTLComputePipelineState> count =
            [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"count"] error:&err];
        NEED(count);
        id<MTLCommandQueue> q = [d newCommandQueue];
        MTLDepthStencilDescriptor *closer = [MTLDepthStencilDescriptor new];
        closer.depthCompareFunction = MTLCompareFunctionLessEqual, closer.depthWriteEnabled = YES;
        gCloser = [d newDepthStencilStateWithDescriptor:closer];
        alarm(600); /* somebody waits for what never comes */
        siblings(d, l, q, count);
        passmerge_setbytes_isolation(d, l, q);
        passmerge_blend_resume_isolation(d, l, q);
        const uint32_t first = getenv("WEB_JOBS_SEED") ? (uint32_t)atoi(getenv("WEB_JOBS_SEED")) : 1;
        for (uint32_t seed = first; seed < first + seeds; seed++)
            @autoreleasepool {
                gRandom = seed * 2654435769u;
                static const uint32_t sizes[4][2] = {{64, 64}, {200, 120}, {130, 257}, {33, 20}};
                IOSurfaceRef io = NULL;
                for (uint32_t i = 0; i < TEXTURES; i++) {
                    const uint32_t s = any(4);
                    gKind[i] = any(3) ? any(2) : any(KINDS);
                    MTLTextureDescriptor *t =
                        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kFormat[gKind[i]]
                                                                           width:sizes[s][0]
                                                                          height:sizes[s][1]
                                                                       mipmapped:NO];
                    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    /* two surfaces, with two textures each; without them in every other program, because blits
                     * wait for everything while a surface has been drawn to */
                    if (i >= TEXTURES - 4 && seed % 2) {
                        gKind[i] = 0;
                        if (i % 2 == 0) {
                            if (io) CFRelease(io);
                            io = IOSurfaceCreate((__bridge CFDictionaryRef) @{
                                (id)kIOSurfaceWidth : @200,
                                (id)kIOSurfaceHeight : @120,
                                (id)kIOSurfaceBytesPerElement : @4,
                                (id)kIOSurfacePixelFormat : @(0x42475241)
                            });
                            NEED(io);
                        }
                        t.pixelFormat = MTLPixelFormatBGRA8Unorm, t.width = 200, t.height = 120;
                        gTexture[i] = [d newTextureWithDescriptor:t iosurface:io plane:0];
                    } else if (!i) {
                        const NSUInteger row = (sizes[s][0] * kBytes[gKind[i]] + 255) & ~255ull;
                        gPaper = [d newBufferWithLength:row * sizes[s][1] + 4096
                                                options:MTLResourceStorageModeShared];
                        memset(gPaper.contents, 0, gPaper.length);
                        t.storageMode = MTLStorageModeShared;
                        gTexture[i] = [gPaper newTextureWithDescriptor:t offset:0 bytesPerRow:row];
                    } else {
                        gTexture[i] = [d newTextureWithDescriptor:t];
                    }
                    NEED(gTexture[i]);
                    static uint32_t pixels[512 * 512 * 2];
                    for (uint32_t k = 0; k < sizes[s][0] * sizes[s][1] * 2 || k < 200 * 120; k++)
                        pixels[k] = gKind[i] == 2 ? 0x3c003800u + any(256) : any(UINT32_MAX);
                    [gTexture[i] replaceRegion:MTLRegionMake2D(0, 0, gTexture[i].width, gTexture[i].height)
                                   mipmapLevel:0
                                     withBytes:pixels
                                   bytesPerRow:gTexture[i].width * kBytes[gKind[i]]];
                }
                if (io) CFRelease(io);
                uint32_t handles[TEXTURES];
                Ivar handle = class_getInstanceVariable(object_getClass(gTexture[0]), "_boHandle");
                NEED(handle);
                for (uint32_t i = 0; i < TEXTURES; i++)
                    handles[i] =
                        *(uint32_t *)((uint8_t *)(__bridge void *)gTexture[i] + ivar_getOffset(handle));
                web_jobs_own(handles, TEXTURES);
                for (uint32_t i = 0; i < BUFFERS; i++)
                    gBuffer[i] = [d newBufferWithLength:1 << 19 options:MTLResourceStorageModeShared];
                gRing = [d newBufferWithLength:4 << 20 options:MTLResourceStorageModeShared];
                gRingAt = 0;
                uint64_t h = 0xcbf29ce484222325ull;
                id<MTLCommandBuffer> cb = [q commandBuffer], last = nil;
                for (uint32_t step = 0; step < steps; step++) {
                    const uint32_t what = any(40);
                    if (what < 31) {
                        pass(d, l, cb);
                    } else if (what < 33) {
                        /* before the commit: synchronize only CPU mutation against an unawaited in-flight cb */
                        const uint32_t t = any(TEXTURES);
                        SAY(" write to %u\n", t);
                        if (last) {
                            [last waitUntilCompleted];
                            NEED(last.status == MTLCommandBufferStatusCompleted);
                            last = nil;
                        }
                        poke(t);
                    } else if (what < 35) {
                        copies(cb);
                    } else if (what < 36) {
                        SAY(" dispatch\n");
                        id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
                        [c setComputePipelineState:count];
                        [c setTexture:gTexture[any(TEXTURES)] atIndex:0];
                        [c setBuffer:gBuffer[any(BUFFERS)] offset:0 atIndex:0];
                        [c dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(5, 3, 1)];
                        [c endEncoding];
                    } else {
                        SAY(" commit%s\n", what == 39 ? " and look" : "");
                        [cb commit];
                        last = cb;
                        if (what == 39) { /* then the CPU looks, and writes */
                            [last waitUntilCompleted];
                            NEED(last.status == MTLCommandBufferStatusCompleted);
                            last = nil;
                            const uint32_t t = any(TEXTURES);
                            h = look(h, t);
                            poke(t);
                        }
                        cb = [q commandBuffer];
                    }
                }
                [cb commit];
                if (last) {
                    [last waitUntilCompleted];
                    NEED(last.status == MTLCommandBufferStatusCompleted);
                }
                [cb waitUntilCompleted];
                NEED(cb.status == MTLCommandBufferStatusCompleted);
                for (uint32_t i = 0; i < TEXTURES; i++) {
                    SAY("texture %u %016llx\n", i, (unsigned long long)look(0, i));
                    h = look(h, i);
                }
                for (uint32_t i = 0; i < BUFFERS; i++)
                    h = hash(h, gBuffer[i].contents, gBuffer[i].length);
                uint64_t t[8];
                web_jobs_totals(t);
                if (!t[0] || !t[1] || t[5] || t[6])
                    printf("%llu jobs, %llu copies, %llu faults, %llu stray handles\n",
                           (unsigned long long)t[0], (unsigned long long)t[1], (unsigned long long)t[5],
                           (unsigned long long)t[6]);
                NEED(t[0] && t[1] && !t[5] && !t[6]);
                printf("pixels %u %016llx %016llx\n", seed, (unsigned long long)h, (unsigned long long)t[7]);
            }
        uint64_t t[8];
        web_jobs_totals(t);
        printf("total: %llu jobs, %llu copies, %llu MB stored, %llu MB stored tiled, %llu MB copied\n",
               (unsigned long long)t[0], (unsigned long long)t[1], (unsigned long long)t[2] >> 20,
               (unsigned long long)t[3] >> 20, (unsigned long long)t[4] >> 20);
    }
    return 0;
}
#endif
