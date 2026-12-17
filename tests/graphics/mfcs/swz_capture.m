// swz_capture: what texture channel swizzles (MTLTextureDescriptor.swizzle, the swizzle of a texture
// view) make reads and samples return on this Mac's GPU - the reference for the Metal plug-in's
// swizzle support (METAL-GAPS C5; test_mfcs test_swizzle runs the same functions on V3D).
// For pixel formats on V3D's TMU path (RGBA8, BGRA8, A8, R8, RG8, RGBA16F, RGBA32F nearest) and on
// its memory path (RGBA16Unorm, RGBA32F linear), five swizzles, a compute kernel that reads, a
// compute kernel that samples (4 samplers: nearest / clamp to zero, linear / clamp to edge,
// linear / opaque white border, nearest / repeat, partly outside the texture) and a fragment
// function that samples. Writes into the current directory:
//   swz_read.bc, swz_sample.bc, swz_vs.bc, swz_fs.bc   the functions' AIR (-[MTLFunction bitcodeData])
//   cases.txt                                          one case name per line
//   <case>.txt   "<kind> <MTLPixelFormat> <w> <h> <swizzle hex> <sampler> <out w> <out h>"
//                kind: read | sample | frag; swizzle: red | green << 8 | blue << 16 | alpha << 24
//   <case>.tex   the texels (tight rows), <case>.ref  the output: float4 per pixel
// It also checks on this GPU that a view made with the swizzle reads as the texture made with it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "swz_cases.h"
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "kernel void swz_read(texture2d<float, access::read> t [[texture(0)]], device float4 *o [[buffer(0)]],\n"
  "                     uint2 g [[thread_position_in_grid]]) { o[g.y * t.get_width() + g.x] = t.read(g); }\n"
  "kernel void swz_sample(texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], device float4 *o [[buffer(0)]],\n"
  "                       constant uint2 &n [[buffer(1)]], uint2 g [[thread_position_in_grid]]) {\n"
  "  float2 uv = (float2(g) * 0.71f - 1.3f) / float2(t.get_width(), t.get_height());\n"
  "  o[g.y * n.x + g.x] = t.sample(s, uv); }\n"
  "struct VO { float4 p [[position]]; float2 uv; };\n"
  "vertex VO swz_vs(uint v [[vertex_id]]) { VO o; float2 q = float2((v << 1) & 2, v & 2);\n"
  "  o.p = float4(q * 2.0f - 1.0f, 0.0f, 1.0f); o.uv = float2(q.x, 1.0f - q.y) * 1.37f - 0.213f; return o; }\n"
  "fragment float4 swz_fs(VO i [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
  "  return t.sample(s, i.uv); }\n";
static void fill(uint8_t *p, size_t n, unsigned pf, unsigned seed) {
  uint32_t h = 2166136261u ^ seed * 16777619u;
  for (size_t i = 0; i < n; ++i) { h = (h ^ (uint32_t)i) * 16777619u; h ^= h >> 13; p[i] = (uint8_t)(h >> 5); }
  if (pf == 115) for (size_t i = 0; i < n / 2; ++i) ((__fp16 *)p)[i] = (__fp16)(((const uint16_t *)p)[i] % 1000 / 1000.0f);
  if (pf == 125) for (size_t i = 0; i < n / 4; ++i) ((float *)p)[i] = ((const uint32_t *)p)[i] % 10000 / 10000.0f;
}
static id<MTLSamplerState> sampler(id<MTLDevice> d, unsigned i) {
  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  sd.minFilter = sd.magFilter = kSwzSmp[i].linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
  sd.sAddressMode = sd.tAddressMode = (MTLSamplerAddressMode)kSwzSmp[i].addr;
  sd.borderColor = (MTLSamplerBorderColor)kSwzSmp[i].border;
  return [d newSamplerStateWithDescriptor:sd];
}
static MTLTextureSwizzleChannels chans(uint32_t s) {
  return MTLTextureSwizzleChannelsMake((MTLTextureSwizzle)(s & 255), (MTLTextureSwizzle)(s >> 8 & 255),
                                       (MTLTextureSwizzle)(s >> 16 & 255), (MTLTextureSwizzle)(s >> 24));
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "swz_capture: %s\n", e.description.UTF8String); return 1; }
  const char *fns[4] = { "swz_read", "swz_sample", "swz_vs", "swz_fs" };
  id<MTLFunction> F[4];
  for (int i = 0; i < 4; ++i) {
    F[i] = [L newFunctionWithName:@(fns[i])];
    NSData *bc = (NSData *)[(id)F[i] performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "swz_capture: no AIR for %s\n", fns[i]); return 1; }
    [bc writeToFile:[NSString stringWithFormat:@"%s.bc", fns[i]] atomically:NO];
  }
  id<MTLComputePipelineState> PR = [d newComputePipelineStateWithFunction:F[0] error:&e];
  id<MTLComputePipelineState> PS = [d newComputePipelineStateWithFunction:F[1] error:&e];
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = F[2]; rd.fragmentFunction = F[3];
  rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
  id<MTLRenderPipelineState> PF = [d newRenderPipelineStateWithDescriptor:rd error:&e];
  if (!PR || !PS || !PF) { fprintf(stderr, "swz_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableString *cases = [NSMutableString string];
  int n = 0, viewBad = 0;
  for (unsigned fi = 0; fi < SWZ_NFMT; ++fi)
    for (unsigned si = 0; si < SWZ_NSWZ; ++si) {
      const unsigned pf = kSwzFmt[fi].pf, bpp = kSwzFmt[fi].bpp, W = SWZ_W, H = SWZ_H;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)pf width:W height:H mipmapped:NO];
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
      td.storageMode = MTLStorageModeShared;
      NSMutableData *px = [NSMutableData dataWithLength:W * H * bpp];
      fill(px.mutableBytes, px.length, pf, fi * 16 + si);
      MTLTextureDescriptor *tdp = [td copy];
      td.swizzle = chans(kSwz[si]);
      id<MTLTexture> t = [d newTextureWithDescriptor:td], plain = [d newTextureWithDescriptor:tdp];
      [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px.bytes bytesPerRow:W * bpp];
      [plain replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px.bytes bytesPerRow:W * bpp];
      id<MTLTexture> view = [plain newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:MTLTextureType2D
                                                          levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:chans(kSwz[si])];
      for (unsigned k = 0; k < 1 + 2 * SWZ_NSMP; ++k) {
        /* k 0: read; 1..: sample with sampler k-1; then frag with sampler k-1-SWZ_NSMP */
        const int frag = k > SWZ_NSMP, smp = k == 0 ? 0 : frag ? (int)(k - 1 - SWZ_NSMP) : (int)k - 1;
        if (kSwzFmt[fi].pf == 125 && k && kSwzSmp[smp].linear && !d.supports32BitFloatFiltering) continue;
        const unsigned ow = k == 0 ? W : SWZ_OW, oh = k == 0 ? H : SWZ_OH;
        NSData *out[2];
        for (int v = 0; v < 2; ++v) {
          id<MTLTexture> src = v ? view : t;
          id<MTLCommandBuffer> cb = [q commandBuffer];
          id<MTLBuffer> o = [d newBufferWithLength:ow * oh * 16 options:MTLResourceStorageModeShared];
          id<MTLTexture> rt = nil;
          if (frag) {
            MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:ow height:oh mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget; rtd.storageMode = MTLStorageModeShared;
            rt = [d newTextureWithDescriptor:rtd];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:PF];
            [re setFragmentTexture:src atIndex:0];
            [re setFragmentSamplerState:sampler(d, smp) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding];
          } else {
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:k ? PS : PR];
            [ce setTexture:src atIndex:0];
            [ce setBuffer:o offset:0 atIndex:0];
            if (k) { uint32_t nn[2] = { ow, oh }; [ce setBytes:nn length:8 atIndex:1]; [ce setSamplerState:sampler(d, smp) atIndex:0]; }
            [ce dispatchThreads:MTLSizeMake(ow, oh, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding];
          }
          [cb commit];
          [cb waitUntilCompleted];
          if (cb.error) { fprintf(stderr, "swz_capture: %s\n", cb.error.description.UTF8String); return 1; }
          if (rt) [rt getBytes:o.contents bytesPerRow:ow * 16 fromRegion:MTLRegionMake2D(0, 0, ow, oh) mipmapLevel:0];
          out[v] = [NSData dataWithBytes:o.contents length:ow * oh * 16];
        }
        if (![out[0] isEqualToData:out[1]]) ++viewBad;
        NSString *cn = [NSString stringWithFormat:@"%s_%s_%08x_%s%d", k == 0 ? "read" : frag ? "frag" : "sample",
                        kSwzFmt[fi].name, kSwz[si], k ? "s" : "", k ? smp : 0];
        [[NSString stringWithFormat:@"%s %u %u %u %08x %d %u %u\n", k == 0 ? "read" : frag ? "frag" : "sample", pf, W, H,
                                    kSwz[si], smp, ow, oh]
            writeToFile:[cn stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
        [px writeToFile:[cn stringByAppendingString:@".tex"] atomically:NO];
        [out[0] writeToFile:[cn stringByAppendingString:@".ref"] atomically:NO];
        [cases appendFormat:@"%@\n", cn];
        ++n;
      }
    }
  [cases writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("swz_capture: %d cases written; a view made with the swizzle %s the texture made with it on this GPU%s\n", n,
         viewBad ? "DIFFERS FROM" : "reads as", viewBad ? "" : "");
  return viewBad ? 1 : 0;
}}
