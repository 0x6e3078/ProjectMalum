// qmap_capture: which threads form a quad (thread_index_in_quadgroup, quad_shuffle_xor) on this
// Mac's GPU, in a kernel with a 2D threadgroup and in a tile function (-dispatchThreadsPerTile:) -
// the reference for air2nir's quad lowering on V3D (quad lanes = QPU lanes 4q..4q+3, and for tile
// functions tile_thread()'s order; test_mfcs test_quad_map runs the same on V3D).
// Writes into the current directory: qmap_k.bc, qmap_t.bc (AIR); qmap_k_<w>x<h>.ref and
// qmap_t_<w>x<h>.ref: per thread (index in threadgroup order) uint4(position x | y << 8,
// thread_index_in_quadgroup, quad_shuffle_xor(position, 1), quad_shuffle_xor(position, 2)).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "kernel void qmap_k(device uint4 *o [[buffer(0)]], ushort2 gp [[thread_position_in_threadgroup]],\n"
  "                   ushort qi [[thread_index_in_quadgroup]], ushort ti [[thread_index_in_threadgroup]]) {\n"
  "  uint v = uint(gp.x) | (uint(gp.y) << 8);\n"
  "  o[ti] = uint4(v, qi, quad_shuffle_xor(v, 1), quad_shuffle_xor(v, 2)); }\n"
  "struct CD { half4 c [[color(0)]]; };\n"
  "kernel void qmap_t(imageblock<CD, imageblock_layout_implicit> ib, device uint4 *o [[buffer(0)]],\n"
  "                   ushort2 gp [[thread_position_in_threadgroup]], ushort qi [[thread_index_in_quadgroup]],\n"
  "                   ushort ti [[thread_index_in_threadgroup]]) {\n"
  "  uint v = (uint(gp.x) | (uint(gp.y) << 8)) + (ib.read(gp).c.x > 100.0h ? 0x10000u : 0u);\n"
  "  o[ti] = uint4(v, qi, quad_shuffle_xor(v, 1), quad_shuffle_xor(v, 2)); }\n"
  "kernel void qmap_h(imageblock<CD, imageblock_layout_implicit> ib, device uint4 *o [[buffer(0)]],\n"
  "                   ushort2 gp [[thread_position_in_threadgroup]], ushort qi [[thread_index_in_quadgroup]],\n"
  "                   ushort ti [[thread_index_in_threadgroup]]) {\n"
  "  half4 h = half4(half(gp.x), half(gp.y), 0.0h, 0.0h) + ib.read(gp).c;\n"
  "  half4 a = quad_shuffle_xor(h, 1), b = quad_shuffle_xor(h, 2);\n"
  "  o[ti] = uint4(uint(gp.x) | (uint(gp.y) << 8), qi, uint(a.x) | (uint(a.y) << 8), uint(b.x) | (uint(b.y) << 8)); }\n";
static const unsigned kSizes[][2] = { { 4, 4 }, { 8, 8 }, { 16, 16 } };
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [d newCommandQueue]; NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "qmap_capture: %s\n", e.description.UTF8String); return 1; }
  for (NSString *fn in @[ @"qmap_k", @"qmap_t", @"qmap_h" ]) {
    NSData *bc = (NSData *)[(id)[L newFunctionWithName:fn] performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "qmap_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
  }
  id<MTLComputePipelineState> pk = [d newComputePipelineStateWithFunction:[L newFunctionWithName:@"qmap_k"] error:&e];
  MTLTileRenderPipelineDescriptor *td = [MTLTileRenderPipelineDescriptor new];
  td.tileFunction = [L newFunctionWithName:@"qmap_t"];
  td.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
  td.threadgroupSizeMatchesTileSize = NO;
  id<MTLRenderPipelineState> pt = [d newRenderPipelineStateWithTileDescriptor:td options:0 reflection:nil error:&e];
  td.tileFunction = [L newFunctionWithName:@"qmap_h"];
  id<MTLRenderPipelineState> ph = [d newRenderPipelineStateWithTileDescriptor:td options:0 reflection:nil error:&e];
  if (!pk || !pt || !ph) { fprintf(stderr, "qmap_capture: %s\n", e.description.UTF8String); return 1; }
  for (unsigned s = 0; s < sizeof(kSizes) / sizeof(kSizes[0]); s++) {
    const unsigned w = kSizes[s][0], h = kSizes[s][1], n = w * h;
    for (int tile = 0; tile < 3; tile++) {
      id<MTLBuffer> o = [d newBufferWithLength:n * 16 options:MTLResourceStorageModeShared];
      memset(o.contents, 0xff, n * 16);
      id<MTLCommandBuffer> cb = [q commandBuffer];
      if (!tile) {
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pk]; [ce setBuffer:o offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(w, h, 1)];
        [ce endEncoding];
      } else {
        MTLTextureDescriptor *xd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:32 height:32 mipmapped:NO];
        xd.usage = MTLTextureUsageRenderTarget; xd.storageMode = MTLStorageModePrivate;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = [d newTextureWithDescriptor:xd];
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
        rp.tileWidth = 32; rp.tileHeight = 32;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:tile == 2 ? ph : pt]; [re setTileBuffer:o offset:0 atIndex:0];
        [re dispatchThreadsPerTile:MTLSizeMake(w, h, 1)];
        [re endEncoding];
      }
      [cb commit]; [cb waitUntilCompleted];
      if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "qmap_capture: %s\n", cb.error.description.UTF8String); return 1; }
      [[NSData dataWithBytes:o.contents length:n * 16] writeToFile:[NSString stringWithFormat:@"qmap_%c_%ux%u.ref", "kth"[tile], w, h] atomically:NO];
      const uint32_t *v = o.contents;
      printf("qmap %s %ux%u: thread 0..7 at", tile == 2 ? "tile half" : tile ? "tile" : "kernel", w, h);
      for (unsigned i = 0; i < 8; i++) printf(" (%u,%u)q%u^1=(%u,%u)", v[4*i] & 255, v[4*i] >> 8, v[4*i+1], v[4*i+2] & 255, v[4*i+2] >> 8);
      printf("\n");
    }
  }
  return 0;
}}
