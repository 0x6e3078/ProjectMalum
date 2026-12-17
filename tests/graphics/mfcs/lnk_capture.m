// lnk_capture: a compute pipeline's statically linked visible functions on this Mac's GPU - the
// reference for mfcs_pipeline_create_linked (2z2: MTLComputePipelineDescriptor.linkedFunctions;
// before, the plug-in dropped them and the kernel could not be translated). test_mfcs
// test_cs_linked runs the same on V3D.
// Kernel lnk_k calls two extern [[visible]] functions: lnk_f (linkedFunctions.functions) and lnk_g
// (linkedFunctions.privateFunctions): o[i] = lnk_f(in[i]) + lnk_g(in[i], i) - exact in float for the
// inputs (multiples of 0.25), so V3D must match bit for bit.
// Without linkedFunctions Apple refuses the pipeline ("unresolved visible function reference").
// Writes into the current directory: lnk_k.bc, lnk_f.bc, lnk_g.bc (AIR), lnk.in (256 floats),
// lnk.ref (Apple's 256 floats, 64 threads per threadgroup).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "[[visible]] float lnk_f(float x);\n"
  "[[visible]] float lnk_g(float x, uint i);\n"
  "kernel void lnk_k(device const float *in [[buffer(0)]], device float *o [[buffer(1)]], uint i [[thread_position_in_grid]]) {"
  " o[i] = lnk_f(in[i]) + lnk_g(in[i], i); }\n"
  "[[visible]] float lnk_f(float x) { return x * 3.0 + 1.0; }\n"
  "[[visible]] float lnk_g(float x, uint i) { return (i & 1) ? x * x : -x * 0.5; }\n";
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "lnk_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in @[ @"lnk_k", @"lnk_f", @"lnk_g" ]) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "lnk_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
  cd.computeFunction = F[@"lnk_k"];
  id<MTLComputePipelineState> none = [d newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&e];
  printf("lnk_capture: without linkedFunctions: %s\n", none ? "made (unexpected)" : "refused");
  MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
  lf.functions = @[ F[@"lnk_f"] ];
  lf.privateFunctions = @[ F[@"lnk_g"] ];
  cd.linkedFunctions = lf;
  e = nil;
  id<MTLComputePipelineState> ps = [d newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&e];
  if (!ps) { fprintf(stderr, "lnk_capture: %s\n", e.description.UTF8String); return 1; }
  const unsigned N = 256;
  id<MTLBuffer> in = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
  id<MTLBuffer> out = [d newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
  float *iv = in.contents;
  for (unsigned i = 0; i < N; i++) iv[i] = (float)i * 0.75f + 0.25f;
  id<MTLCommandQueue> q = [d newCommandQueue];
  id<MTLCommandBuffer> cb = [q commandBuffer];
  id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  [ce setComputePipelineState:ps];
  [ce setBuffer:in offset:0 atIndex:0];
  [ce setBuffer:out offset:0 atIndex:1];
  [ce dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
  [ce endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "lnk_capture: dispatch failed\n"); return 1; }
  [[NSData dataWithBytes:in.contents length:N * 4] writeToFile:@"lnk.in" atomically:NO];
  [[NSData dataWithBytes:out.contents length:N * 4] writeToFile:@"lnk.ref" atomically:NO];
  const float *o = out.contents;
  printf("lnk_capture: o[0..3] %g %g %g %g, o[255] %g\n", o[0], o[1], o[2], o[3], o[255]);
} return 0; }
