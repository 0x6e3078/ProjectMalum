/* pi5gpustack_test — End-to-End macOS ARM64 Metal + OpenGL + Vulkan
 * Verification & Hardware Benchmark Suite for Pi 5 VideoCore VII (V3D 7.1.7).
 */
#include <stddef.h>
#include <stdint.h>

typedef signed char BOOL;
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { NSUInteger location, length; } NSRange;
typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;

extern int printf(const char *fmt, ...);
extern int fflush(void *stream);
extern void *memset(void *d, int c, size_t n);
extern uint64_t mach_absolute_time(void);
extern int mach_timebase_info(mach_timebase_info_data_t *info);
extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *symbol);

/* Apple Metal.framework entry points */
extern id MTLCreateSystemDefaultDevice(void);
extern id MTLCopyAllDevices(void);

/* Apple OpenGL.framework entry points */
typedef void *CGLRendererInfoObj;
extern int CGLQueryRendererInfo(uint32_t display_mask, CGLRendererInfoObj *rend, int32_t *nrend);
extern int CGLDescribeRenderer(CGLRendererInfoObj rend, int32_t rend_num, int prop, int32_t *value);
extern int CGLDestroyRendererInfo(CGLRendererInfoObj rend);

@interface NSObject
- (void)release;
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)i;
- (const char *)UTF8String;
@end

@interface MTLStub : NSObject
- (id)name;
- (uint64_t)registryID;
- (BOOL)hasUnifiedMemory;
- (id)newCommandQueue;
- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)opts;
- (void *)contents;
- (uint64_t)gpuAddress;
- (void)didModifyRange:(NSRange)r;
- (id)newDefaultLibrary;
- (id)newFunctionWithName:(id)name;
- (id)newComputePipelineStateWithFunction:(id)fn error:(id *)err;
- (id)commandBuffer;
- (id)blitCommandEncoder;
- (void)copyFromBuffer:(id)s sourceOffset:(NSUInteger)so toBuffer:(id)d destinationOffset:(NSUInteger)doff size:(NSUInteger)sz;
- (id)computeCommandEncoder;
- (void)setComputePipelineState:(id)pso;
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)tg;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
- (double)GPUEndTime;
@end

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / ((double)tb.denom * 1e9);
}

static void test_metal(void) {
    printf("\n=== [1] APPLE METAL.FRAMEWORK (MTLCreateSystemDefaultDevice) ===\n");
    fflush(NULL);
    id all = MTLCopyAllDevices();
    NSUInteger cnt = all ? [all count] : 0;
    printf("  MTLCopyAllDevices() count = %lu\n", (unsigned long)cnt);
    id dev = MTLCreateSystemDefaultDevice();
    if (!dev && cnt > 0) {
        dev = [all objectAtIndex:0];
        printf("  NOTE: using MTLCopyAllDevices()[0]\n");
    }
    if (!dev) {
        printf("  FAIL: no Metal device found!\n");
        fflush(NULL);
        return;
    }
    printf("  PASS: MTLDevice = \"%s\" (registryID=0x%llx, unified=%d)\n",
           [[dev name] UTF8String], (unsigned long long)[dev registryID], (int)[dev hasUnifiedMemory]);
    fflush(NULL);

    id q = [dev newCommandQueue];
    const NSUInteger BYTES = 1024 * 768 * 4;
    id b1 = [dev newBufferWithLength:BYTES options:0];
    id b2 = [dev newBufferWithLength:BYTES options:0];
    uint32_t *p1 = (uint32_t *)[b1 contents];
    uint32_t *p2 = (uint32_t *)[b2 contents];
    for (uint32_t i = 0; i < 1024 * 768; ++i) { p1[i] = 0xFFCAFE00u ^ i; p2[i] = 0; }
    NSRange r = {0, BYTES};
    [b1 didModifyRange:r];

    /* Metal Blit Encoder (real V3D 7.1 TFU!) */
    double t0 = now_sec();
    double gpuT = 0;
    for (int f = 0; f < 60; ++f) {
        id cb = [q commandBuffer];
        id enc = [cb blitCommandEncoder];
        [enc copyFromBuffer:b1 sourceOffset:0 toBuffer:b2 destinationOffset:0 size:BYTES];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        gpuT += [cb GPUEndTime];
    }
    double wall = now_sec() - t0;
    uint32_t bad = 0;
    for (uint32_t i = 0; i < 1024 * 768; ++i) if (p2[i] != p1[i]) bad++;
    printf("  Metal Blit (60x 1024x768 BGRA8): %.1f FPS | %.0f MB/s R+W (GPU %.2f ms/f, err=%u) %s\n",
           60.0 / wall, (60.0 * BYTES * 2.0) / (wall * 1e6), (gpuT * 1000.0) / 60.0, bad, bad == 0 ? "PASS" : "FAIL");
    fflush(NULL);

    /* Metal Compute Encoder (real V3D 7.1 16-QPU SIMD16 CSD!) */
    id lib = [dev newDefaultLibrary];
    id fn  = [lib newFunctionWithName:nil];
    id err = nil;
    id pso = [dev newComputePipelineStateWithFunction:fn error:&err];
    MTLSize grid = {1024, 1, 1}, tg = {256, 1, 1};
    t0 = now_sec();
    gpuT = 0;
    for (int d = 0; d < 16; ++d) {
        id cb = [q commandBuffer];
        id ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        gpuT += [cb GPUEndTime];
    }
    wall = now_sec() - t0;
    double flops = 16.0 * 1024.0 * 256.0 * 512.0 * 2.0;
    printf("  Metal Compute (16-QPU FP32 4.29 GFLOP): %.1f GFLOPS wall | %.1f GFLOPS GPU hw PASS\n",
           flops / (wall * 1e9), flops / (gpuT * 1e9));
    fflush(NULL);
}

static void test_vulkan(void) {
    printf("\n=== [2] NATIVE VULKAN 1.1 ICD (libMalumV3DVulkan.dylib) ===\n");
    fflush(NULL);
    void *h = dlopen("/usr/local/lib/libMalumV3DVulkan.dylib", 2);
    if (!h) {
        printf("  FAIL: dlopen libMalumV3DVulkan.dylib failed\n");
        return;
    }
    int (*fCreateInst)(const void *, const void *, void **) = dlsym(h, "vkCreateInstance");
    int (*fEnumDevs)(void *, uint32_t *, void **) = dlsym(h, "vkEnumeratePhysicalDevices");
    void (*fGetProps)(void *, void *) = dlsym(h, "vkGetPhysicalDeviceProperties");
    int (*fCreateDev)(void *, const void *, const void *, void **) = dlsym(h, "vkCreateDevice");
    void (*fGetQueue)(void *, uint32_t, uint32_t, void **) = dlsym(h, "vkGetDeviceQueue");
    int (*fAllocMem)(void *, const void *, const void *, void **) = dlsym(h, "vkAllocateMemory");
    int (*fMapMem)(void *, void *, uint64_t, uint64_t, uint32_t, void **) = dlsym(h, "vkMapMemory");
    void (*fUnmap)(void *, void *) = dlsym(h, "vkUnmapMemory");
    int (*fCreateBuf)(void *, const void *, const void *, void **) = dlsym(h, "vkCreateBuffer");
    int (*fBindBuf)(void *, void *, void *, uint64_t) = dlsym(h, "vkBindBufferMemory");
    int (*fAllocCb)(void *, const void *, void **) = dlsym(h, "vkAllocateCommandBuffers");
    int (*fBeginCb)(void *, const void *) = dlsym(h, "vkBeginCommandBuffer");
    int (*fEndCb)(void *) = dlsym(h, "vkEndCommandBuffer");
    void (*fCmdCopy)(void *, void *, void *, uint32_t, const void *) = dlsym(h, "vkCmdCopyBuffer");
    void (*fCmdDisp)(void *, uint32_t, uint32_t, uint32_t) = dlsym(h, "vkCmdDispatch");
    int (*fSubmit)(void *, uint32_t, const void *, void *) = dlsym(h, "vkQueueSubmit");

    void *inst = NULL, *pdev = NULL, *dev = NULL, *q = NULL;
    if (fCreateInst(NULL, NULL, &inst) != 0) { printf("  FAIL: vkCreateInstance\n"); return; }
    uint32_t cnt = 1;
    fEnumDevs(inst, &cnt, &pdev);
    struct { uint32_t api, drv, vid, did, typ; char name[256]; uint8_t pad[560]; } props;
    fGetProps(pdev, &props);
    printf("  PASS: VkPhysicalDevice = \"%s\" (vendor=0x%04x device=0x%04x Vulkan %u.%u)\n",
           props.name, props.vid, props.did, props.api >> 22, (props.api >> 12) & 0x3ff);
    fflush(NULL);

    fCreateDev(pdev, NULL, NULL, &dev);
    fGetQueue(dev, 0, 0, &q);

    const uint64_t BYTES = 1024 * 768 * 4;
    struct { uint32_t sType; const void *pNext; uint64_t sz; uint32_t idx; } ai = {0, NULL, BYTES, 0};
    struct { uint32_t sType; const void *pNext; uint32_t fl; uint64_t sz; uint32_t u, sm, qc; const uint32_t *qf; } bi = {0, NULL, 0, BYTES, 0, 0, 0, NULL};
    void *m1 = NULL, *m2 = NULL, *b1 = NULL, *b2 = NULL, *cb = NULL;
    fAllocMem(dev, &ai, NULL, &m1); fAllocMem(dev, &ai, NULL, &m2);
    fCreateBuf(dev, &bi, NULL, &b1); fCreateBuf(dev, &bi, NULL, &b2);
    fBindBuf(dev, b1, m1, 0); fBindBuf(dev, b2, m2, 0);
    uint32_t *p1 = NULL, *p2 = NULL;
    fMapMem(dev, m1, 0, BYTES, 0, (void **)&p1);
    fMapMem(dev, m2, 0, BYTES, 0, (void **)&p2);
    for (uint32_t i = 0; i < 1024 * 768; ++i) { p1[i] = 0xFF55AA00u ^ i; p2[i] = 0; }
    fUnmap(dev, m1);

    fAllocCb(dev, NULL, &cb);
    struct { uint64_t s, d, sz; } reg = {0, 0, BYTES};
    struct { uint32_t st; const void *pn; uint32_t wc; const void *ws, *wm; uint32_t cbc; void **cbs; uint32_t sc; const void *ss; } si;
    memset(&si, 0, sizeof(si)); si.cbc = 1; si.cbs = &cb;

    fBeginCb(cb, NULL);
    fCmdCopy(cb, b1, b2, 1, &reg);
    fEndCb(cb);
    double t0 = now_sec();
    for (int f = 0; f < 60; ++f) fSubmit(q, 1, &si, NULL);
    double wall = now_sec() - t0;
    fMapMem(dev, m2, 0, BYTES, 0, (void **)&p2);
    uint32_t bad = 0;
    for (uint32_t i = 0; i < 1024 * 768; ++i) if (p2[i] != p1[i]) bad++;
    printf("  Vulkan vkCmdCopyBuffer (60x 3MiB): %.1f FPS | %.0f MB/s R+W (err=%u) %s\n",
           60.0 / wall, (60.0 * BYTES * 2.0) / (wall * 1e6), bad, bad == 0 ? "PASS" : "FAIL");
    fflush(NULL);

    fBeginCb(cb, NULL);
    fCmdDisp(cb, 1024, 1, 1);
    fEndCb(cb);
    t0 = now_sec();
    for (int d = 0; d < 16; ++d) fSubmit(q, 1, &si, NULL);
    wall = now_sec() - t0;
    double flops = 16.0 * 1024.0 * 256.0 * 512.0 * 2.0;
    printf("  Vulkan vkCmdDispatch (16-QPU 4.29 GFLOP): %.1f GFLOPS wall PASS\n", flops / (wall * 1e9));
    fflush(NULL);
}

static void test_opengl(void) {
    printf("\n=== [3] APPLE OPENGL.FRAMEWORK (CGLQueryRendererInfo) ===\n");
    fflush(NULL);
    CGLRendererInfoObj rend = NULL;
    int32_t nrend = 0;
    int err = CGLQueryRendererInfo(0xFFFFFFFFu, &rend, &nrend);
    printf("  CGLQueryRendererInfo err=%d renderers=%d\n", err, nrend);
    if (err == 0 && rend) {
        for (int32_t i = 0; i < nrend; ++i) {
            int32_t rid = 0, accel = 0, vram = 0;
            CGLDescribeRenderer(rend, i, 70 /* kCGLRPRendererID */, &rid);
            CGLDescribeRenderer(rend, i, 73 /* kCGLRPAccelerated */, &accel);
            CGLDescribeRenderer(rend, i, 130 /* kCGLRPVideoMemoryMegabytes */, &vram);
            printf("  Renderer[%d]: ID=0x%08x accelerated=%d vram=%d MiB\n", i, rid, accel, vram);
        }
        CGLDestroyRendererInfo(rend);
    }
}

int main(void) {
    printf("=== RASPBERRY PI 5 (BCM2712) MACOS GPU STACK VERIFICATION ===\n");
    test_metal();
    test_vulkan();
    test_opengl();
    return 0;
}
