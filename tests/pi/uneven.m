// uneven <uneven.metal>: jobs that are cheap several times and then 1,000 times dearer at the same size, against the CPU
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
typedef uint32_t u;
int main(int c, char **a) { @autoreleasepool { if (getenv("CAND") && !dlopen(getenv("CAND"), RTLD_NOW)) { puts(dlerror()); return 1; } setbuf(stdout, 0);
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil; id<MTLLibrary> l = [d newLibraryWithSource:[NSString stringWithContentsOfFile:@(a[1]) encoding:4 error:nil] options:nil error:&e]; if (!l) { NSLog(@"%@", e); return 1; }
  id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"walk"] error:&e]; if (!p) { NSLog(@"%@", e); return 1; } id<MTLCommandQueue> q = [d newCommandQueue];
  u N = 8100 * 256, bad = 0; id<MTLBuffer> o = [d newBufferWithLength:N * 4 options:0], nx = [d newBufferWithLength:4096 * 4 options:0], r = [d newBufferWithLength:N * 4 options:0]; u *np = nx.contents, *rp = r.contents; const u *op = o.contents; for (u i = 0; i < 4096; i++) np[i] = i * 2654435761u >> 7;
  // 0: nothing; 1: every thread long; 2: only the last third long, in clusters; 3: long again after cheap ones
  int plan[] = {0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 1}; u R = c > 2 ? atoi(a[2]) : 250;
  for (u k = 0; k < sizeof plan / sizeof *plan; k++) { for (u i = 0; i < N; i++) rp[i] = plan[k] == 1 ? R + i * 7 % 31 : plan[k] == 2 && i > N / 3 * 2 && (i >> 14 & 1) ? R * 4 : 0;
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> x = [cb computeCommandEncoder]; [x setComputePipelineState:p]; [x setBuffer:o offset:0 atIndex:0]; [x setBuffer:nx offset:0 atIndex:1]; [x setBuffer:r offset:0 atIndex:2];
    [x dispatchThreadgroups:MTLSizeMake(8100, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)]; [x endEncoding]; NSDate *t0 = [NSDate date]; [cb commit]; [cb waitUntilCompleted]; double ms = -t0.timeIntervalSinceNow * 1e3; __block int w = 0;
    dispatch_apply(256, dispatch_get_global_queue(0, 0), ^(size_t t) { int b = 0; for (u i = (u)t * 8100; i < (t + 1) * 8100; i++) { u n = i & 4095u, v = i; for (u left = rp[i]; left; left--) { v = v * 1664525u + np[n] + 1013904223u; n = (np[n] ^ (v >> 20)) & 4095u; } b += v != op[i]; } __sync_fetch_and_add(&w, b); });
    if (plan[k] || w || cb.error || k == 4) printf("job %u kind %d: wrong %d, %.0f ms%s\n", k, plan[k], w, ms, cb.error ? " ERROR" : ""); bad += w + (cb.error != nil); }
  puts(bad ? "FAIL" : "ok"); return bad != 0; } }
