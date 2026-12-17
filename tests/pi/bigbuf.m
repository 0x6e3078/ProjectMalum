// bigbuf: one 600 MB buffer is written and summed by the GPU; then buffers of mixed sizes come and go.
#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
static id<MTLDevice> dev(void) {
    const char *c = getenv("CAND");
    if (c) { void *h = dlopen(c, RTLD_NOW); if (!h) { printf("%s\n", dlerror()); exit(1); } }
    NSArray *a = MTLCopyAllDevices(); id<MTLDevice> d = MTLCreateSystemDefaultDevice(); return d ?: a.firstObject;
}
int main(void) { @autoreleasepool {
    id<MTLDevice> d = dev(); id<MTLCommandQueue> q = [d newCommandQueue]; NSError *e = nil;
    id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithContentsOfFile:@"bigbuf.metal" encoding:4 error:nil] options:nil error:&e];
    if (!l) { printf("library: %s\n", e.description.UTF8String); return 1; }
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"put"] error:&e];
    printf("%s maxBufferLength %lu MB\n", d.name.UTF8String, (unsigned long)d.maxBufferLength >> 20);
    size_t mb[] = {600, 547, 300, 64, 600, 33, 257, 128, 600, 5, 400, 90}; int bad = 0;
    for (int k = 0; k < 12; ++k) @autoreleasepool {
        size_t len = mb[k] << 20; double t0 = CFAbsoluteTimeGetCurrent();
        id<MTLBuffer> b = [d newBufferWithLength:len options:0]; if (!b) { printf("%zu MB: nil\n", mb[k]); ++bad; continue; }
        uint32_t *c = b.contents, nz = 0; double t1 = CFAbsoluteTimeGetCurrent();
        for (size_t i = 0; i < len / 4; i += 4099) nz += c[i] != 0;
        uint32_t step = 1021, n = (uint32_t)(len / 4 / step);
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:p]; [ce setBuffer:b offset:0 atIndex:0]; [ce setBytes:&step length:4 atIndex:1];
        double t2 = CFAbsoluteTimeGetCurrent();
        [ce dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        double t3 = CFAbsoluteTimeGetCurrent(); uint32_t wrong = 0;
        for (uint32_t i = 0; i < n; ++i) wrong += c[(size_t)i * step] != i * 2654435761u + 7u;
        printf("%4zu MB: create %.0f ms, job %.0f ms, not zero %u, wrong %u of %u, error %s\n", mb[k], (t1 - t0) * 1e3, (t3 - t2) * 1e3, nz, wrong, n, cb.error ? cb.error.description.UTF8String : "none");
        bad += nz || wrong || cb.error;
#if !__has_feature(objc_arc)
        [b release];
#endif
    }
    printf(bad ? "FAILED %d\n" : "ok\n", bad); return bad != 0;
} }
