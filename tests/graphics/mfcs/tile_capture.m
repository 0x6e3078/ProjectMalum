// tile_capture: QuartzCore's tile functions (tile_*: kernels on the render pass's tile memory, an
// implicit imageblock) for test_mfcs test_tile_kernels: each one's AIR (<fn>.bc) and what Apple's
// GPU computes in the cases of tile_cases.h (<fn>.ref: the output texture, the attachment or the
// destination buffer).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "tile_cases.h"
static id<MTLTexture> tex(id<MTLDevice> d, unsigned w, unsigned h, const void *px) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [d newTextureWithDescriptor:td];
  [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 8];
  return t;
}
static NSData *texData(id<MTLTexture> t) {
  NSMutableData *o = [NSMutableData dataWithLength:t.width * t.height * 8];
  [t getBytes:o.mutableBytes bytesPerRow:t.width * 8 fromRegion:MTLRegionMake2D(0, 0, t.width, t.height) mipmapLevel:0];
  return o;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [d newCommandQueue]; NSError *e = nil;
  id<MTLLibrary> lib = [d newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"] error:&e];
  if (!lib) { fprintf(stderr, "tile_capture: %s\n", e.description.UTF8String); return 1; }
  uint16_t *att0 = malloc(TILE_W * TILE_H * 8), *src = malloc((TILE_W + 64) * (TILE_H + 64) * 8);
  tile_pattern(att0, TILE_W, TILE_H, 0);
  tile_pattern(src, TILE_W + 64, TILE_H + 64, 1);
  int n = 0;
  for (unsigned k = 0; k < TILE_NCASES; ++k) {
    const struct tile_case *tc = &k_tile_cases[k];
    id<MTLFunction> f = [lib newFunctionWithName:@(tc->name)];
    NSData *bc = f ? (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")] : nil;
    if (!bc) { fprintf(stderr, "tile_capture: no %s\n", tc->name); return 1; }
    [bc writeToFile:[NSString stringWithFormat:@"%s.bc", tc->name] atomically:NO];
    MTLTileRenderPipelineDescriptor *td = [MTLTileRenderPipelineDescriptor new];
    td.tileFunction = f;
    td.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    td.threadgroupSizeMatchesTileSize = NO;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithTileDescriptor:td options:0 reflection:nil error:&e];
    if (!ps) { fprintf(stderr, "tile_capture %s: %s\n", tc->name, e.description.UTF8String); return 1; }
    id<MTLTexture> att = tex(d, TILE_W, TILE_H, att0), out = nil;
    id<MTLBuffer> dst = nil;
    unsigned ow, oh;
    tile_out_size(tc, &ow, &oh);
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = att; rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.tileWidth = TILE_SIZE; rp.tileHeight = TILE_SIZE;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    const _Float16 edr = (_Float16)1.5f;
    if (tc->kind == TILE_DOWNSAMPLE) {
      void *z = calloc(ow * oh, 8);
      out = tex(d, ow, oh, z);
      free(z);
      const uint16_t off[2] = { 3, 5 };
      [re setTileTexture:out atIndex:0];
      [re setTileBytes:off length:4 atIndex:9];
      [re setTileBytes:&edr length:2 atIndex:6];
    } else if (tc->kind == TILE_BLUR) {
      out = tex(d, TILE_W + 64, TILE_H + 64, src);
      uint8_t uni[12] = { 0 };
      const uint16_t so[2] = { 2, 3 }, fo[2] = { tc->horizontal ? 32 : 0, tc->horizontal ? 0 : 32 }, hz = (uint16_t)tc->horizontal;
      memcpy(uni, so, 4); memcpy(uni + 4, fo, 4); memcpy(uni + 8, &hz, 2); memcpy(uni + 10, &edr, 2);
      _Float16 w[32];
      for (unsigned i = 0; i < tc->n; ++i) w[i] = tile_weight(i, tc->n);
      [re setTileTexture:out atIndex:0];
      [re setTileBytes:uni length:12 atIndex:0];
      [re setTileBytes:w length:tc->n * 2 atIndex:1];
    } else {
      const uint16_t sz[4] = { TILE_W - 6, TILE_H - 4, 3, 0 };
      dst = [d newBufferWithLength:TILE_LUMA_SLOTS * 8 options:MTLResourceStorageModeShared];
      for (unsigned i = 0; i < TILE_LUMA_SLOTS * 2; ++i) ((float *)dst.contents)[i] = -1.0f;
      [re setTileBytes:sz length:8 atIndex:0];
      [re setTileBuffer:dst offset:0 atIndex:2];
    }
    [re dispatchThreadsPerTile:MTLSizeMake(tc->tx, tc->ty, 1)];
    [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "tile_capture %s: %s\n", tc->name, cb.error.description.UTF8String); return 1; }
    NSData *ref = tc->kind == TILE_DOWNSAMPLE ? texData(out) : tc->kind == TILE_BLUR ? texData(att)
                                              : [NSData dataWithBytes:dst.contents length:TILE_LUMA_SLOTS * 8];
    [ref writeToFile:[NSString stringWithFormat:@"%s.ref", tc->name] atomically:NO];
    ++n;
  }
  printf("tile_capture: %d tile functions with Apple's output\n", n);
  return 0;
}}
