// intfmt <intfmt.metal>: every integer texture format: GPU write, CPU readback, GPU read and sample. One checksum line per format; compare with a Mac's.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
static uint32_t h(const void *p, size_t n) { uint32_t v = 2166136261u; const uint8_t *c = p; while (n--) v = (v ^ *c++) * 16777619u; return v; }
int main(int c, char **v) { @autoreleasepool { if (getenv("CAND") && !dlopen(getenv("CAND"), RTLD_NOW)) { puts(dlerror()); return 1; } setbuf(stdout, 0);
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithContentsOfFile:@(v[1]) encoding:4 error:nil] options:nil error:&e]; if (!l) { NSLog(@"%@", e); return 1; }
  id<MTLComputePipelineState> p[4]; const char *n[] = {"wu", "ws", "ru", "rs"}; for (int i = 0; i < 4; i++) { p[i] = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@(n[i])] error:&e]; if (!p[i]) { NSLog(@"%@", e); return 1; } }
  id<MTLCommandQueue> q = [d newCommandQueue];
  struct { int f, b, s; } F[] = {{13, 1, 0}, {14, 1, 1}, {23, 2, 0}, {24, 2, 1}, {33, 2, 0}, {34, 2, 1}, {53, 4, 0}, {54, 4, 1}, {63, 4, 0}, {64, 4, 1}, {73, 4, 0}, {74, 4, 1}, {103, 8, 0}, {104, 8, 1}, {113, 8, 0}, {114, 8, 1}, {123, 16, 0}, {124, 16, 1}};
  for (int i = 0; i < 18; i++) for (int big = 0; big < 2; big++) { int bits = (int[]){8, 8, 16, 16, 8, 8, 32, 32, 16, 16, 8, 8, 32, 32, 16, 16, 32, 32}[i]; uint32_t m = big || bits == 32 ? 0xffffffffu : (1u << bits) - 1;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:F[i].f width:37 height:23 mipmapped:NO]; td.usage = 3; td.storageMode = 0; id<MTLTexture> t = [d newTextureWithDescriptor:td]; id<MTLBuffer> o = [d newBufferWithLength:64 * 64 * 4 * 16 options:0];
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder]; [x setTexture:t atIndex:0]; [x setBytes:&m length:4 atIndex:0]; [x setComputePipelineState:p[F[i].s]]; [x dispatchThreads:MTLSizeMake(37, 23, 1) threadsPerThreadgroup:MTLSizeMake(8, 4, 1)]; [x endEncoding];
    x = [cb computeCommandEncoder]; [x setTexture:t atIndex:0]; [x setBuffer:o offset:0 atIndex:0]; [x setComputePipelineState:p[2 + F[i].s]]; [x dispatchThreads:MTLSizeMake(64, 64, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [x endEncoding]; [cb commit]; [cb waitUntilCompleted];
    uint8_t px[37 * 23 * 16]; [t getBytes:px bytesPerRow:37 * F[i].b fromRegion:MTLRegionMake2D(0, 0, 37, 23) mipmapLevel:0]; uint32_t s[4] = {0}; const uint8_t *r = o.contents; for (int k = 0; k < 4; k++) { uint32_t a = 0; for (int j = 0; j < 4096; j++) a = a * 31 + h(r + (j * 4 + k) * 16, 16); s[k] = a; }
    printf("%d %s: pixels %08x read %08x repeat %08x zero %08x edge %08x %s\n", F[i].f, big ? "out of range" : "in range", h(px, 37 * 23 * F[i].b), s[0], s[1], s[2], s[3], cb.error ? cb.error.localizedDescription.UTF8String : ""); }
} }
