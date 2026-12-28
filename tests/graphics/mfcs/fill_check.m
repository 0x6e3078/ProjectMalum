// fill_check <drivers/v3d71/air2v3d/runtime/mfcs_fill_buffer.metal>: kernel pectin_fill_buffer (the Metal plug-in's
// -fillBuffer:range:value: on V3D, test_mfcs test_fill_buffer) run on this Mac's GPU writes the same
// bytes as Apple's fillBuffer:range:value: - every start offset 0..8 x lengths 0..20 and 5000+ bytes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
int main(int argc, char **argv) { @autoreleasepool {
  if (argc != 2) { fprintf(stderr, "usage: fill_check <mfcs_fill_buffer.metal>\n"); return 2; }
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [d newCommandQueue]; NSError *e = nil;
  id<MTLLibrary> lib = [d newLibraryWithSource:[NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:nil] options:nil error:&e];
  id<MTLComputePipelineState> ps = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"pectin_fill_buffer"] error:&e];
  if (!ps) { printf("%s\n", e.description.UTF8String); return 1; }
  int bad = 0, n = 0;
  for (NSUInteger loc = 0; loc < 9; ++loc) for (NSUInteger len = 0; len < 21; ++len) for (int big = 0; big < 2; ++big) {
    NSUInteger L = big ? len * 997 + 5000 : len; uint8_t v = (uint8_t)(0x5a + loc + len);
    id<MTLBuffer> a = [d newBufferWithLength:L + 64 options:MTLResourceStorageModeShared], b = [d newBufferWithLength:L + 64 options:MTLResourceStorageModeShared];
    for (NSUInteger i = 0; i < L + 64; ++i) ((uint8_t *)a.contents)[i] = ((uint8_t *)b.contents)[i] = (uint8_t)(i * 7 + 1);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder]; [be fillBuffer:a range:NSMakeRange(loc, L) value:v]; [be endEncoding];
    if (L) {
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; [ce setComputePipelineState:ps];
      [ce setBuffer:b offset:loc & ~3ul atIndex:0];
      uint32_t p[4] = { (uint32_t)(loc & 3), (uint32_t)L, v * 0x01010101u, 0 }; [ce setBytes:p length:16 atIndex:1];
      NSUInteger words = ((loc & 3) + L + 3) / 4;
      [ce dispatchThreads:MTLSizeMake(words, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [ce endEncoding];
    }
    [cb commit]; [cb waitUntilCompleted]; ++n;
    if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"command buffer failed: %@", cb.error); return 1; }
    if (memcmp(a.contents, b.contents, L + 64)) { if (bad++ < 5) printf("differs: loc %lu len %lu\n", (unsigned long)loc, (unsigned long)L); }
  }
  printf("fill_check: pectin_fill_buffer %s Apple's fillBuffer:range:value: (%d of %d ranges differ)\n", bad ? "DIFFERS FROM" : "writes the same bytes as", bad, n);
  return bad != 0;
}}
