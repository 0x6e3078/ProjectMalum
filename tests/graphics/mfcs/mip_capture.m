// mip_capture [drivers/v3d71/air2v3d/runtime/mfcs_mip.metal]: what -[MTLBlitCommandEncoder generateMipmapsForTexture:]
// writes on this Mac's GPU, as the reference for the Metal plug-in's GPU implementation (kernel
// pectin_generate_mip, drivers/v3d71/air2v3d/runtime/mfcs_mip.metal; test_mfcs test_generate_mip runs it on V3D).
// For each case <fmt>_<w>x<h>: <case>.txt ("texture <MTLPixelFormat> <width> <height> <levels>")
// and <case>.l<N>, level N's texels in tight rows (.l0: the generated contents uploaded).
// 3D textures (2r): 3d_<fmt>_<w>x<h>x<d>, "texture3d <MTLPixelFormat> <width> <height> <depth> <levels>",
// level N's planes one after the other (kernel pectin_generate_mip3d of the same source).
// With the kernel source as argument it first checks that the kernel, run on this GPU, produces
// Apple's levels bit for bit (the claim mfcs_mip.metal makes).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static const struct { MTLPixelFormat pf; int bpp; const char *n; } F[] = {
  { MTLPixelFormatRGBA8Unorm, 4, "rgba8" }, { MTLPixelFormatRGBA8Unorm_sRGB, 4, "rgba8srgb" },
  { MTLPixelFormatBGRA8Unorm, 4, "bgra8" }, { MTLPixelFormatBGRA8Unorm_sRGB, 4, "bgra8srgb" },
  { MTLPixelFormatR8Unorm, 1, "r8" }, { MTLPixelFormatRG8Unorm, 2, "rg8" }, { MTLPixelFormatRGB10A2Unorm, 4, "rgb10a2" },
  { MTLPixelFormatRGBA16Unorm, 8, "rgba16" }, { MTLPixelFormatR16Float, 2, "r16f" }, { MTLPixelFormatRGBA16Float, 8, "rgba16f" },
  { MTLPixelFormatR32Float, 4, "r32f" }, { MTLPixelFormatRGBA32Float, 16, "rgba32f" } };
static const int S[][2] = { { 64, 64 }, { 37, 21 }, { 300, 7 } };
static const int S3[][3] = { { 8, 8, 8 }, { 7, 5, 3 }, { 16, 4, 9 }, { 1, 1, 6 } };
static void fill(uint8_t *p, int n, MTLPixelFormat pf, int seed) {
  uint32_t h = 2166136261u ^ (uint32_t)seed * 16777619u;
  for (int i = 0; i < n; ++i) { h = (h ^ (uint32_t)i) * 16777619u; h ^= h >> 15; p[i] = (uint8_t)(h >> 7); }
  if (pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatR16Float)
    for (int i = 0; i < n / 2; ++i) ((__fp16 *)p)[i] = (__fp16)(((const uint16_t *)p)[i] % 2000 / 1000.0f - 0.25f);
  if (pf == MTLPixelFormatRGBA32Float || pf == MTLPixelFormatR32Float)
    for (int i = 0; i < n / 4; ++i) ((float *)p)[i] = ((const uint32_t *)p)[i] % 20000 / 10000.0f - 0.25f;
}
int main(int argc, char **argv) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  id<MTLComputePipelineState> ps = nil, ps3 = nil;
  id<MTLSamplerState> ss = nil;
  if (argc > 1) {
    NSError *e = nil;
    NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&e];
    id<MTLLibrary> lib = src ? [d newLibraryWithSource:src options:nil error:&e] : nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"pectin_generate_mip"];
    ps = fn ? [d newComputePipelineStateWithFunction:fn error:&e] : nil;
    if (!ps) { fprintf(stderr, "mip_capture: %s\n", e.description.UTF8String); return 1; }
    id<MTLFunction> fn3 = [lib newFunctionWithName:@"pectin_generate_mip3d"];
    ps3 = fn3 ? [d newComputePipelineStateWithFunction:fn3 error:&e] : nil;
    if (!ps3) { fprintf(stderr, "mip_capture: %s\n", e.description.UTF8String); return 1; }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    ss = [d newSamplerStateWithDescriptor:sd];
  }
  int cases = 0, kernelBad = 0;
  for (unsigned fi = 0; fi < sizeof F / sizeof *F; ++fi)
    for (unsigned si = 0; si < sizeof S / sizeof *S; ++si) {
      const int W = S[si][0], H = S[si][1], bpp = F[fi].bpp;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:F[fi].pf width:W height:H mipmapped:YES];
      td.storageMode = MTLStorageModeShared;
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
      id<MTLTexture> a = [d newTextureWithDescriptor:td], b = ps ? [d newTextureWithDescriptor:td] : nil;
      NSMutableData *l0 = [NSMutableData dataWithLength:(NSUInteger)(W * H * bpp)];
      fill(l0.mutableBytes, W * H * bpp, F[fi].pf, (int)(fi * 7 + si));
      [a replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:l0.bytes bytesPerRow:W * bpp];
      [b replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:l0.bytes bytesPerRow:W * bpp];
      id<MTLCommandBuffer> cb = [q commandBuffer];
      id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
      [be generateMipmapsForTexture:a];
      [be endEncoding];
      for (NSUInteger l = 1; b && l < b.mipmapLevelCount; ++l) {
        id<MTLTexture> sv = [b newTextureViewWithPixelFormat:F[fi].pf textureType:MTLTextureType2D levels:NSMakeRange(l - 1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> dv = [b newTextureViewWithPixelFormat:F[fi].pf textureType:MTLTextureType2D levels:NSMakeRange(l, 1) slices:NSMakeRange(0, 1)];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:ps];
        [ce setTexture:sv atIndex:0];
        [ce setTexture:dv atIndex:1];
        [ce setSamplerState:ss atIndex:0];
        [ce dispatchThreads:MTLSizeMake(dv.width, dv.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
      }
      [cb commit];
      [cb waitUntilCompleted];
      NSString *name = [NSString stringWithFormat:@"%s_%dx%d", F[fi].n, W, H];
      [[NSString stringWithFormat:@"texture %lu %d %d %lu\n", (unsigned long)F[fi].pf, W, H, (unsigned long)a.mipmapLevelCount]
          writeToFile:[name stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
      [l0 writeToFile:[name stringByAppendingString:@".l0"] atomically:NO];
      for (NSUInteger l = 1; l < a.mipmapLevelCount; ++l) {
        const NSUInteger w = MAX((NSUInteger)W >> l, 1u), h = MAX((NSUInteger)H >> l, 1u);
        NSMutableData *ra = [NSMutableData dataWithLength:w * h * bpp], *rb = [NSMutableData dataWithLength:w * h * bpp];
        [a getBytes:ra.mutableBytes bytesPerRow:w * bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l];
        [ra writeToFile:[name stringByAppendingFormat:@".l%lu", (unsigned long)l] atomically:NO];
        if (b) {
          [b getBytes:rb.mutableBytes bytesPerRow:w * bpp fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l];
          if (![ra isEqualToData:rb]) { printf("  %s level %lu: pectin_generate_mip differs from Apple's mipmaps\n", name.UTF8String, (unsigned long)l); ++kernelBad; }
        }
      }
      ++cases;
    }
  /* 3D textures (2r) */
  int cases3 = 0;
  for (unsigned fi = 0; fi < sizeof F / sizeof *F; ++fi)
    for (unsigned si = 0; si < sizeof S3 / sizeof *S3; ++si) {
      const int W = S3[si][0], H = S3[si][1], D = S3[si][2], bpp = F[fi].bpp;
      int m = W > H ? W : H, lv = 1;
      if (D > m) m = D;
      while (m >> lv) ++lv;
      MTLTextureDescriptor *td = [MTLTextureDescriptor new];
      td.textureType = MTLTextureType3D; td.pixelFormat = F[fi].pf; td.width = W; td.height = H; td.depth = D;
      td.mipmapLevelCount = lv; td.storageMode = MTLStorageModeShared;
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
      id<MTLTexture> a = [d newTextureWithDescriptor:td], b = ps3 ? [d newTextureWithDescriptor:td] : nil;
      NSMutableData *l0 = [NSMutableData dataWithLength:(NSUInteger)(W * H * D * bpp)];
      fill(l0.mutableBytes, W * H * D * bpp, F[fi].pf, (int)(fi * 11 + si + 100));
      const MTLRegion r0 = MTLRegionMake3D(0, 0, 0, W, H, D);
      [a replaceRegion:r0 mipmapLevel:0 slice:0 withBytes:l0.bytes bytesPerRow:W * bpp bytesPerImage:W * H * bpp];
      [b replaceRegion:r0 mipmapLevel:0 slice:0 withBytes:l0.bytes bytesPerRow:W * bpp bytesPerImage:W * H * bpp];
      id<MTLCommandBuffer> cb = [q commandBuffer];
      id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
      [be generateMipmapsForTexture:a];
      [be endEncoding];
      for (int l = 1; b && l < lv; ++l) {
        id<MTLTexture> sv = [b newTextureViewWithPixelFormat:F[fi].pf textureType:MTLTextureType3D levels:NSMakeRange(l - 1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> dv = [b newTextureViewWithPixelFormat:F[fi].pf textureType:MTLTextureType3D levels:NSMakeRange(l, 1) slices:NSMakeRange(0, 1)];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:ps3];
        [ce setTexture:sv atIndex:0];
        [ce setTexture:dv atIndex:1];
        [ce setSamplerState:ss atIndex:0];
        [ce dispatchThreads:MTLSizeMake(dv.width, dv.height, dv.depth) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [ce endEncoding];
      }
      [cb commit];
      [cb waitUntilCompleted];
      NSString *name = [NSString stringWithFormat:@"3d_%s_%dx%dx%d", F[fi].n, W, H, D];
      [[NSString stringWithFormat:@"texture3d %lu %d %d %d %d\n", (unsigned long)F[fi].pf, W, H, D, lv]
          writeToFile:[name stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
      [l0 writeToFile:[name stringByAppendingString:@".l0"] atomically:NO];
      for (int l = 1; l < lv; ++l) {
        const NSUInteger w = MAX((NSUInteger)W >> l, 1u), h = MAX((NSUInteger)H >> l, 1u), dd = MAX((NSUInteger)D >> l, 1u);
        NSMutableData *ra = [NSMutableData dataWithLength:w * h * dd * bpp], *rb = [NSMutableData dataWithLength:w * h * dd * bpp];
        const MTLRegion rl = MTLRegionMake3D(0, 0, 0, w, h, dd);
        [a getBytes:ra.mutableBytes bytesPerRow:w * bpp bytesPerImage:w * h * bpp fromRegion:rl mipmapLevel:l slice:0];
        [ra writeToFile:[name stringByAppendingFormat:@".l%d", l] atomically:NO];
        if (b) {
          [b getBytes:rb.mutableBytes bytesPerRow:w * bpp bytesPerImage:w * h * bpp fromRegion:rl mipmapLevel:l slice:0];
          if (![ra isEqualToData:rb]) { printf("  %s level %d: pectin_generate_mip3d differs from Apple's mipmaps\n", name.UTF8String, l); ++kernelBad; }
        }
      }
      ++cases3;
    }
  printf("mip_capture: %d cases written (%d 2D, %d 3D)", cases + cases3, cases, cases3);
  if (ps) printf("; pectin_generate_mip and pectin_generate_mip3d %s Apple's generateMipmapsForTexture: on this GPU", kernelBad ? "DIFFER FROM" : "are bit-exact with");
  printf("\n");
  return kernelBad ? 1 : 0;
}}
