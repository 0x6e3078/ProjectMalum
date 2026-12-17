// tile_simdmap: the order in which Apple's GPUs run a tile function's threads
// (-dispatchThreadsPerTile:), checked against the one air2nir's tile_thread() gives a tile function
// on V3D, for every even size up to 32x32: each thread's thread_position_in_threadgroup,
// thread_index_in_threadgroup, thread_index_in_simdgroup / simdgroup_index_in_threadgroup and
// thread_index_in_quadgroup / quadgroup_index_in_threadgroup.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct C { half4 c [[color(0)]]; };\n"
"kernel void probe(imageblock<C, imageblock_layout_implicit> ib, device uint4 *o [[buffer(0)]],"
" ushort2 tp [[thread_position_in_threadgroup]], ushort ti [[thread_index_in_threadgroup]],"
" ushort l [[thread_index_in_simdgroup]], ushort s [[simdgroup_index_in_threadgroup]],"
" ushort ql [[thread_index_in_quadgroup]], ushort q [[quadgroup_index_in_threadgroup]],"
" ushort2 tg [[threadgroup_position_in_grid]], ushort sw [[threads_per_simdgroup]]) {\n"
" if (tg.x || tg.y) return; o[ti] = uint4(tp.x | (tp.y << 16), l | (s << 16), ql | (q << 16), sw); }\n";
/* = air2nir.c tile_thread(): local invocation l -> position, thread index */
static void model(unsigned l, unsigned tx, unsigned ty, unsigned *x, unsigned *y, unsigned *ti) {
  const unsigned qw = tx / 2, nrpt = ty / 2, q = l >> 2, ql = l & 3;
  const unsigned B = q / (8 * nrpt), r1 = q - B * 8 * nrpt, bw = qw - 8 * B < 8 ? qw - 8 * B : 8;
  const unsigned R = r1 / (2 * bw), r2 = r1 - R * 2 * bw, nrp = nrpt - 2 * R < 2 ? nrpt - 2 * R : 2;
  const unsigned C = r2 / (nrp * 4), rc = r2 - C * nrp * 4, cw = bw - 4 * C < 4 ? bw - 4 * C : 4;
  const unsigned rp = rc / cw, qx = 8 * B + 4 * C + rc - rp * cw, qy = 2 * R + rp;
  *x = 2 * qx + (ql & 1); *y = 2 * qy + (ql >> 1);
  *ti = 4 * (qy * qw + qx) + ql;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); NSError *e = nil;
  id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&e];
  if (!lib) { printf("tile_simdmap: %s\n", e.description.UTF8String); return 1; }
  MTLTileRenderPipelineDescriptor *td = [MTLTileRenderPipelineDescriptor new];
  td.tileFunction = [lib newFunctionWithName:@"probe"];
  td.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
  id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithTileDescriptor:td options:0 reflection:nil error:&e];
  if (!ps) { printf("tile_simdmap: %s\n", e.description.UTF8String); return 1; }
  MTLTextureDescriptor *xd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:64 height:64 mipmapped:NO];
  xd.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> t = [d newTextureWithDescriptor:xd];
  id<MTLBuffer> o = [d newBufferWithLength:1024 * 16 options:MTLResourceStorageModeShared];
  id<MTLCommandQueue> q = [d newCommandQueue];
  unsigned sizes = 0, bad = 0;
  for (unsigned ty = 2; ty <= 32; ty += 2) for (unsigned tx = 2; tx <= 32; tx += 2) {
    memset(o.contents, 0xff, 1024 * 16);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.tileWidth = 32; rp.tileHeight = 32;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps]; [re setTileBuffer:o offset:0 atIndex:0];
    [re dispatchThreadsPerTile:MTLSizeMake(tx, ty, 1)]; [re endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    const uint32_t *a = o.contents;
    unsigned wrong = 0;
    for (unsigned l = 0; l < tx * ty; ++l) {
      unsigned x, y, ti;
      model(l, tx, ty, &x, &y, &ti);
      const uint32_t *r = a + ti * 4;   /* Apple's thread ti */
      if (r[0] != (x | y << 16) || r[1] != ((l & 31) | (l >> 5) << 16) || r[2] != ((ti & 3) | (ti >> 2) << 16) || r[3] != 32) {
        if (wrong++ < 2) printf("  %ux%u thread %u: Apple (%u,%u) lane %u simd %u, V3D (%u,%u) lane %u simd %u\n", tx, ty, ti,
                                r[0] & 0xffff, r[0] >> 16, r[1] & 0xffff, r[1] >> 16, x, y, l & 31, l >> 5);
      }
    }
    ++sizes;
    if (wrong) ++bad;
  }
  printf("tile_simdmap: %u sizes, %u with a different thread order\n", sizes, bad);
  return bad ? 1 : 0;
}}
