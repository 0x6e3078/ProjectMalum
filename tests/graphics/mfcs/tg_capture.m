// tg_capture: what kernels with threadgroup buffer arguments ([[threadgroup(n)]], their lengths set
// with -[MTLComputeCommandEncoder setThreadgroupMemoryLength:atIndex:]) compute on this Mac's GPU -
// the reference for mfcs's dispatch-time threadgroup memory (METAL-GAPS G4; test_mfcs
// test_threadgroup_memory runs the same kernels on V3D):
//   tg_rev   one buffer argument, lengths 1 KB .. 32 KB (the device's maxThreadgroupMemoryLength):
//            each thread stores k floats, then reads the threadgroup's values reversed
//   tg_mix   two pointer arguments, a typed reference (threadgroup float4 &) and the kernel's own
//            threadgroup array: all four must be separate memory
//   tg_hist  threadgroup atomics in a buffer argument (a 256-bin histogram per threadgroup)
// Writes into the current directory:
//   tg_rev.bc, tg_mix.bc, tg_hist.bc   the kernels' AIR (-[MTLFunction bitcodeData])
//   cases.txt                          one case name per line
//   <case>.txt   "<kernel> <threads per threadgroup> <threadgroups> <k> <len0> <len1> <len2>"
//                (len: the bytes V3D binds; 0 for tg_mix's float4 reference = its type's 16)
//   <case>.in    the input buffer (float or uint), <case>.ref  the output buffer
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "kernel void tg_rev(device const float *in [[buffer(0)]], device float *out [[buffer(1)]],\n"
  "                   constant uint &k [[buffer(2)]], threadgroup float *t [[threadgroup(0)]],\n"
  "                   uint l [[thread_index_in_threadgroup]], uint n [[threads_per_threadgroup]],\n"
  "                   uint g [[threadgroup_position_in_grid]]) {\n"
  "  const uint base = g * n * k;\n"
  "  for (uint j = 0; j < k; ++j) t[l * k + j] = in[base + l * k + j];\n"
  "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
  "  for (uint j = 0; j < k; ++j) out[base + l * k + j] = t[n * k - 1 - (l * k + j)] * 2.0f + float(g);\n"
  "}\n"
  "kernel void tg_mix(device float *out [[buffer(0)]], threadgroup float *a [[threadgroup(0)]],\n"
  "                   threadgroup uint *b [[threadgroup(1)]], threadgroup float4 &v [[threadgroup(2)]],\n"
  "                   uint l [[thread_index_in_threadgroup]], uint n [[threads_per_threadgroup]],\n"
  "                   uint g [[threadgroup_position_in_grid]]) {\n"
  "  threadgroup float own[64];\n"
  "  if (l < 64) own[l] = float(l) * 0.5f + float(g);\n"
  "  a[l] = float(l) + 1000.0f * float(g);\n"
  "  a[l + n] = -float(l);\n"
  "  b[l] = l * 7u + g;\n"
  "  if (l == 0) v = float4(float(g), 1.0f, 2.0f, 3.0f);\n"
  "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
  "  out[g * n + l] = a[n - 1 - l] + a[2 * n - 1 - l] * 0.25f + float(b[(l + 1) % n]) * 0.125f +\n"
  "                   own[l % 64] + v.x * 3.0f + v.w;\n"
  "}\n"
  "kernel void tg_hist(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]],\n"
  "                    constant uint &per [[buffer(2)]], threadgroup atomic_uint *c [[threadgroup(0)]],\n"
  "                    uint l [[thread_index_in_threadgroup]], uint n [[threads_per_threadgroup]],\n"
  "                    uint g [[threadgroup_position_in_grid]]) {\n"
  "  for (uint i = l; i < 256; i += n) atomic_store_explicit(&c[i], 0u, memory_order_relaxed);\n"
  "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
  "  for (uint j = 0; j < per; ++j)\n"
  "    atomic_fetch_add_explicit(&c[in[(g * n + l) * per + j] & 255u], 1u, memory_order_relaxed);\n"
  "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
  "  for (uint i = l; i < 256; i += n) out[g * 256 + i] = atomic_load_explicit(&c[i], memory_order_relaxed);\n"
  "}\n";
struct tg_case { const char *name, *fn; unsigned n, groups, k, len[3]; };
static const struct tg_case kCases[] = {
  { "rev_1k", "tg_rev", 64, 4, 4, { 1024, 0, 0 } },
  { "rev_4k", "tg_rev", 64, 4, 16, { 4096, 0, 0 } },
  { "rev_8k", "tg_rev", 64, 3, 32, { 8192, 0, 0 } },
  { "rev_32k", "tg_rev", 128, 2, 64, { 32768, 0, 0 } },
  { "rev_4k_in_12k", "tg_rev", 64, 4, 16, { 12288, 0, 0 } },
  { "rev_odd", "tg_rev", 48, 5, 3, { 580, 0, 0 } },          /* 576 bytes used, 580 -> 592 */
  { "mix_64", "tg_mix", 64, 4, 0, { 512, 256, 16 } },
  { "mix_128_big", "tg_mix", 128, 3, 0, { 8192, 4096, 0 } },
  { "mix_256", "tg_mix", 256, 2, 0, { 2048, 1024, 16 } },
  { "rev_512_coarse", "tg_rev", 512, 2, 8, { 16384, 0, 0 } }, /* > 256 threads: V3D coarsens */
  { "mix_512_coarse", "tg_mix", 512, 2, 0, { 4096, 2048, 16 } },
  { "hist_64", "tg_hist", 64, 4, 8, { 1024, 0, 0 } },
  { "hist_256", "tg_hist", 256, 3, 5, { 1024, 0, 0 } },
};
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "tg_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *P = [NSMutableDictionary dictionary];
  for (NSString *fn in @[ @"tg_rev", @"tg_mix", @"tg_hist" ]) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "tg_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    id<MTLComputePipelineState> p = [d newComputePipelineStateWithFunction:f error:&e];
    if (!p) { fprintf(stderr, "tg_capture: %s: %s\n", fn.UTF8String, e.description.UTF8String); return 1; }
    P[fn] = p;
  }
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct tg_case *c = &kCases[ci];
    const BOOL rev = !strcmp(c->fn, "tg_rev"), mix = !strcmp(c->fn, "tg_mix");
    const size_t nin = rev ? (size_t)c->n * c->groups * c->k : mix ? 1 : (size_t)c->n * c->groups * c->k;
    const size_t nout = rev ? nin : mix ? (size_t)c->n * c->groups : 256u * c->groups;
    id<MTLBuffer> in = [d newBufferWithLength:nin * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [d newBufferWithLength:nout * 4 options:MTLResourceStorageModeShared];
    uint32_t h = 2166136261u ^ (uint32_t)ci;
    for (size_t i = 0; i < nin; ++i) {
      h = (h ^ (uint32_t)i) * 16777619u; h ^= h >> 13;
      if (rev) ((float *)in.contents)[i] = (float)(h % 20000u) / 64.0f - 150.0f;
      else ((uint32_t *)in.contents)[i] = h >> 3;
    }
    memset(out.contents, 0xcd, nout * 4);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:P[@(c->fn)]];
    const uint32_t k = c->k;
    if (mix) {
      [ce setBuffer:out offset:0 atIndex:0];
    } else {
      [ce setBuffer:in offset:0 atIndex:0];
      [ce setBuffer:out offset:0 atIndex:1];
      [ce setBytes:&k length:4 atIndex:2];
    }
    for (unsigned t = 0; t < 3; ++t) {
      NSUInteger len = c->len[t];
      if (mix && t == 2 && !len) len = 16;           /* Metal: every threadgroup argument gets a length */
      len = (len + 15u) & ~(NSUInteger)15u;
      if (len) [ce setThreadgroupMemoryLength:len atIndex:t];
    }
    [ce dispatchThreadgroups:MTLSizeMake(c->groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(c->n, 1, 1)];
    [ce endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) { fprintf(stderr, "tg_capture: %s: %s\n", c->name, cb.error.description.UTF8String); return 1; }
    [[NSString stringWithFormat:@"%s %u %u %u %u %u %u\n", c->fn, c->n, c->groups, c->k, c->len[0], c->len[1], c->len[2]]
        writeToFile:[NSString stringWithFormat:@"%s.txt", c->name] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [[NSData dataWithBytes:in.contents length:nin * 4] writeToFile:[NSString stringWithFormat:@"%s.in", c->name] atomically:NO];
    [[NSData dataWithBytes:out.contents length:nout * 4] writeToFile:[NSString stringWithFormat:@"%s.ref", c->name] atomically:NO];
    [list appendFormat:@"%s\n", c->name];
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("tg_capture: %zu cases (3 kernels, threadgroup buffers of 16 bytes .. 32 KB)\n", sizeof(kCases) / sizeof(kCases[0]));
  return 0;
}}
