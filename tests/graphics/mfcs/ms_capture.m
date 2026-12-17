// ms_capture: 4x multisampled rendering on this Mac's GPU - the reference for the V3D render back
// end's MSAA (mfrp: the 4x tile buffer, per-sample stores and loads, multisample resolve, sample
// masks, per-sample shading, alpha to coverage, depth per sample, texture2d_ms reads; test_mfcs
// test_msaa runs the same functions and draws on V3D).
// Every case renders into a 4x texture (W x H) and stores it with StoreAndMultisampleResolve (or
// MultisampleResolve only); its samples are read back with a compute kernel (texture2d_ms read).
// Writes into the current directory:
//   ms_vs.bc, ms_full.bc, ms_fs*.bc, ms_read_k.bc, ms_dread_k.bc   the functions' AIR
//   cases.txt     one case name per line
//   <case>.txt    "<fs> <MTLPixelFormat> <w> <h> <blend> <a2c> <depth> <store> <split> <nverts>"
//                 blend: 1 = source-over (src alpha, 1 - src alpha); depth: 1 = Depth32Float 4x,
//                 compare less, not stored (the V3D back end keeps depth in the tile buffer only); store: 3 = StoreAndMultisampleResolve, 2 = resolve only;
//                 split: the draws of pass 1 (the rest is drawn in a second pass that loads the
//                 4x textures; 0 = one pass); the clear colour is (0.1, 0.2, 0.3, 1)
//   <case>.vtx    nverts x (float4 position, float4 colour)
//   <case>.ms     the samples: float4 per sample, (y, x, sample) order (if store 3)
//   <case>.res    the resolve texture, tight rows of the pixel format
//   <case>.rd     ms_fs_read on the case's 4x texture, drawn into an RGBA32F W x H texture (if store 3)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct V { float4 p; float4 c; };\n"
  "struct VO { float4 p [[position]]; float4 c; float2 g; float2 gs; };\n"
  "vertex VO ms_vs(uint v [[vertex_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VO o; o.p = vb[v].p; o.c = vb[v].c; o.g = vb[v].p.xy; o.gs = vb[v].p.xy; return o; }\n"
  "struct VI { float4 p [[position]]; float2 g; float2 gs [[sample_perspective]]; };\n"
  "fragment float4 ms_fs_interp(VI i [[stage_in]]) { return float4(i.g, i.gs); }\n"
  "fragment float4 ms_fs_interp_sid(VI i [[stage_in]], uint s [[sample_id]]) { return float4(i.g, i.gs.x, float(s)); }\n"
  "vertex float4 ms_full(uint v [[vertex_id]]) { float2 q = float2((v << 1) & 2, v & 2); return float4(q * 2.0f - 1.0f, 0.0f, 1.0f); }\n"
  "fragment float4 ms_fs(VO i [[stage_in]]) { return i.c; }\n"
  "struct FM { float4 c [[color(0)]]; uint m [[sample_mask]]; };\n"
  "fragment FM ms_fs_mask(VO i [[stage_in]]) {\n"
  "  FM o; o.c = i.c; uint2 q = uint2(i.p.xy); o.m = 0x5u ^ ((q.x ^ (q.y << 1)) & 15u); return o; }\n"
  "fragment float4 ms_fs_sid(VO i [[stage_in]], uint s [[sample_id]]) {\n"
  "  return float4(i.c.rgb * (0.25f + 0.25f * float(s)), 1.0f); }\n"
  "fragment float4 ms_fs_maskin(VO i [[stage_in]], uint m [[sample_mask]]) {\n"
  "  return float4(float(popcount(m & 15u)) * 0.25f, float(m & 1u), float((m >> 1) & 1u), float((m >> 2) & 3u) / 3.0f); }\n"
  "fragment float4 ms_fs_pos(float4 p [[position]], uint s [[sample_id]]) {\n"
  "  return float4(fract(p.xy), float(s) * 0.25f, 1.0f); }\n"
  "fragment float4 ms_fs_read(float4 p [[position]], texture2d_ms<float, access::read> t [[texture(0)]]) {\n"
  "  uint2 q = uint2(p.xy);\n"
  "  return t.read(q, 0) * 0.1f + t.read(q, 1) * 0.2f + t.read(q, 2) * 0.3f + t.read(q, 3) * 0.4f +\n"
  "         float4(float(t.get_num_samples()) * 0.01f, float(t.get_width()) * 0.001f, float(t.get_height()) * 0.001f, 0.0f); }\n"
  "kernel void ms_read_k(texture2d_ms<float, access::read> t [[texture(0)]], device float4 *o [[buffer(0)]],\n"
  "                      uint2 g [[thread_position_in_grid]]) {\n"
  "  const uint w = t.get_width(), h = t.get_height();\n"
  "  if (g.x >= w || g.y >= h) return;\n"
  "  for (uint s = 0; s < t.get_num_samples(); ++s) o[(g.y * w + g.x) * 4 + s] = t.read(g, s); }\n"
  "kernel void ms_dread_k(depth2d_ms<float, access::read> t [[texture(0)]], device float *o [[buffer(0)]],\n"
  "                       uint2 g [[thread_position_in_grid]]) {\n"
  "  const uint w = t.get_width(), h = t.get_height();\n"
  "  if (g.x >= w || g.y >= h) return;\n"
  "  for (uint s = 0; s < 4; ++s) o[(g.y * w + g.x) * 4 + s] = t.read(g, s); }\n";
struct ms_case { const char *name, *fs; unsigned pf, w, h, blend, a2c, depth, store, split; };
static const struct ms_case kCases[] = {
  { "tri_rgba8", "ms_fs", 70, 96, 80, 0, 0, 0, 3, 0 },
  { "tri_bgra8", "ms_fs", 80, 96, 80, 0, 0, 0, 3, 0 },
  { "tri_rgba16f", "ms_fs", 115, 96, 80, 0, 0, 0, 3, 0 },
  { "tri_resolve_only", "ms_fs", 70, 96, 80, 0, 0, 0, 2, 0 },
  { "blend", "ms_fs", 70, 96, 80, 1, 0, 0, 3, 0 },
  { "depth", "ms_fs", 70, 96, 80, 0, 0, 1, 3, 0 },
  { "load", "ms_fs", 70, 96, 80, 0, 0, 0, 3, 2 },
  { "load_blend", "ms_fs", 70, 96, 80, 1, 0, 0, 3, 3 },
  { "mask_out", "ms_fs_mask", 70, 96, 80, 0, 0, 0, 3, 0 },
  { "mask_in", "ms_fs_maskin", 115, 96, 80, 0, 0, 0, 3, 0 },
  { "sample_id", "ms_fs_sid", 70, 96, 80, 0, 0, 0, 3, 0 },
  { "sample_pos", "ms_fs_pos", 115, 96, 80, 0, 0, 0, 3, 0 },
  { "interp", "ms_fs_interp", 125, 96, 80, 0, 0, 0, 3, 0 },
  { "interp_sid", "ms_fs_interp_sid", 125, 96, 80, 0, 0, 0, 3, 0 },
  { "alpha_to_coverage", "ms_fs", 70, 96, 80, 0, 1, 0, 3, 0 },
  { "wide", "ms_fs", 70, 200, 70, 0, 0, 0, 3, 0 },
};
/* four triangles: two that share an edge, one thin sliver, one overlapping (z 0.3 / 0.6) */
static unsigned verts(const struct ms_case *c, float *v) {
  static const float tris[4][3][4] = {
    { { -0.93f, -0.87f, 0.5f, 1 }, { 0.71f, -0.95f, 0.5f, 1 }, { -0.41f, 0.83f, 0.5f, 1 } },
    { { 0.71f, -0.95f, 0.5f, 1 }, { 0.89f, 0.77f, 0.5f, 1 }, { -0.41f, 0.83f, 0.5f, 1 } },
    { { -0.97f, 0.11f, 0.3f, 1 }, { 0.98f, 0.17f, 0.3f, 1 }, { -0.95f, 0.16f, 0.3f, 1 } },
    { { -0.23f, -0.71f, 0.6f, 1 }, { 0.64f, 0.12f, 0.2f, 1 }, { -0.67f, 0.47f, 0.4f, 1 } },
  };
  static const float cols[4][4] = { { 0.9f, 0.2f, 0.1f, 1.0f }, { 0.1f, 0.8f, 0.3f, 1.0f },
                                    { 1.0f, 1.0f, 0.0f, 1.0f }, { 0.2f, 0.3f, 0.95f, 1.0f } };
  unsigned n = 0;
  for (int t = 0; t < 4; ++t)
    for (int k = 0; k < 3; ++k) {
      float *o = v + n * 8;
      memcpy(o, tris[t][k], 16);
      memcpy(o + 4, cols[t], 16);
      if (c->blend) o[7] = 0.5f;
      if (c->a2c) o[7] = k == 0 ? 0.0f : k == 1 ? 0.55f : 1.0f;   /* an alpha gradient */
      ++n;
    }
  return n;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  if (![d supportsTextureSampleCount:4]) { fprintf(stderr, "ms_capture: no 4x MSAA\n"); return 1; }
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "ms_capture: %s\n", e.description.UTF8String); return 1; }
  NSArray *fns = @[ @"ms_vs", @"ms_full", @"ms_fs", @"ms_fs_mask", @"ms_fs_sid", @"ms_fs_pos", @"ms_fs_interp", @"ms_fs_interp_sid", @"ms_fs_maskin", @"ms_fs_read", @"ms_read_k", @"ms_dread_k" ];
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in fns) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "ms_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  id<MTLComputePipelineState> rk = [d newComputePipelineStateWithFunction:F[@"ms_read_k"] error:&e];
  /* ms_dread_k (depth2d_ms reads) is captured for the translator only: depth attachments are not
   * stored by the V3D back end, so there is nothing to compare its results with */
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct ms_case *c = &kCases[ci];
    const NSUInteger W = c->w, H = c->h, bpp = c->pf == 125 ? 16 : c->pf == 115 ? 8 : 4;
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = F[@"ms_vs"]; rd.fragmentFunction = F[@(c->fs)];
    rd.rasterSampleCount = 4;
    rd.colorAttachments[0].pixelFormat = (MTLPixelFormat)c->pf;
    rd.alphaToCoverageEnabled = c->a2c != 0;
    if (c->blend) {
      rd.colorAttachments[0].blendingEnabled = YES;
      rd.colorAttachments[0].sourceRGBBlendFactor = rd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlpha;
      rd.colorAttachments[0].destinationRGBBlendFactor = rd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    if (c->depth) rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> rp = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!rp) { fprintf(stderr, "ms_capture: %s: %s\n", c->name, e.description.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)c->pf width:W height:H mipmapped:NO];
    td.textureType = MTLTextureType2DMultisample; td.sampleCount = 4;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> ms = [d newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float; td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> dms = c->depth ? [d newTextureWithDescriptor:td] : nil;
    MTLTextureDescriptor *rs = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)c->pf width:W height:H mipmapped:NO];
    rs.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; rs.storageMode = MTLStorageModeShared;
    id<MTLTexture> res = [d newTextureWithDescriptor:rs];
    float vtx[12 * 8];
    const unsigned nv = verts(c, vtx);
    id<MTLBuffer> vb = [d newBufferWithBytes:vtx length:nv * 32 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    const unsigned passes = c->split ? 2 : 1;
    for (unsigned p = 0; p < passes; ++p) {
      const BOOL last = p + 1 == passes;
      MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
      pd.colorAttachments[0].texture = ms;
      pd.colorAttachments[0].loadAction = p ? MTLLoadActionLoad : MTLLoadActionClear;
      pd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
      pd.colorAttachments[0].storeAction = !last ? MTLStoreActionStore
                                         : c->store == 2 ? MTLStoreActionMultisampleResolve : MTLStoreActionStoreAndMultisampleResolve;
      if (last) pd.colorAttachments[0].resolveTexture = res;
      if (dms) {
        pd.depthAttachment.texture = dms;
        pd.depthAttachment.loadAction = p ? MTLLoadActionLoad : MTLLoadActionClear;
        pd.depthAttachment.clearDepth = 1.0;
        pd.depthAttachment.storeAction = MTLStoreActionDontCare;
      }
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pd];
      [re setRenderPipelineState:rp];
      if (dms) {
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess; dd.depthWriteEnabled = YES;
        [re setDepthStencilState:[d newDepthStencilStateWithDescriptor:dd]];
      }
      [re setVertexBuffer:vb offset:0 atIndex:0];
      const unsigned first = p ? c->split * 3 : 0, count = c->split ? (p ? nv - c->split * 3 : c->split * 3) : nv;
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:first vertexCount:count];
      [re endEncoding];
    }
    id<MTLBuffer> msb = [d newBufferWithLength:W * H * 64 options:MTLResourceStorageModeShared];
    id<MTLTexture> rdt = nil;
    if (c->store == 3) {
      id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
      [ce setComputePipelineState:rk];
      [ce setTexture:ms atIndex:0];
      [ce setBuffer:msb offset:0 atIndex:0];
      [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
      [ce endEncoding];
      MTLRenderPipelineDescriptor *fd = [MTLRenderPipelineDescriptor new];
      fd.vertexFunction = F[@"ms_full"]; fd.fragmentFunction = F[@"ms_fs_read"];
      fd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
      id<MTLRenderPipelineState> fp = [d newRenderPipelineStateWithDescriptor:fd error:&e];
      MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:W height:H mipmapped:NO];
      od.usage = MTLTextureUsageRenderTarget; od.storageMode = MTLStorageModeShared;
      rdt = [d newTextureWithDescriptor:od];
      MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
      pd.colorAttachments[0].texture = rdt;
      pd.colorAttachments[0].loadAction = MTLLoadActionClear;
      pd.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pd];
      [re setRenderPipelineState:fp];
      [re setFragmentTexture:ms atIndex:0];
      [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      [re endEncoding];
    }
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) { fprintf(stderr, "ms_capture: %s: %s\n", c->name, cb.error.description.UTF8String); return 1; }
    NSString *n = @(c->name);
    [[NSString stringWithFormat:@"%s %u %u %u %u %u %u %u %u %u\n", c->fs, c->pf, c->w, c->h, c->blend, c->a2c, c->depth,
      c->store, c->split, nv] writeToFile:[n stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [[NSData dataWithBytes:vtx length:nv * 32] writeToFile:[n stringByAppendingString:@".vtx"] atomically:NO];
    NSMutableData *rb = [NSMutableData dataWithLength:W * H * bpp];
    [res getBytes:rb.mutableBytes bytesPerRow:W * bpp fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    [rb writeToFile:[n stringByAppendingString:@".res"] atomically:NO];
    if (c->store == 3) {
      [[NSData dataWithBytes:msb.contents length:W * H * 64] writeToFile:[n stringByAppendingString:@".ms"] atomically:NO];
      NSMutableData *od = [NSMutableData dataWithLength:W * H * 16];
      [rdt getBytes:od.mutableBytes bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
      [od writeToFile:[n stringByAppendingString:@".rd"] atomically:NO];
    }
    [list appendFormat:@"%s\n", c->name];
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  /* the sample positions this GPU uses (the V3D back end assumes the standard 4x pattern) */
  MTLSamplePosition sp[4];
  [d getDefaultSamplePositions:sp count:4];
  NSMutableString *pos = [NSMutableString string];
  for (int i = 0; i < 4; ++i) [pos appendFormat:@"%g %g\n", sp[i].x, sp[i].y];
  [pos writeToFile:@"positions.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("ms_capture: %zu cases (4x: RGBA8, BGRA8, RGBA16F, RGBA32F; resolve, blend, depth, load, sample masks, sample_id, alpha to coverage); positions %s",
         sizeof(kCases) / sizeof(kCases[0]), [[pos stringByReplacingOccurrencesOfString:@"\n" withString:@"; "] UTF8String]);
  printf("\n");
  return 0;
}}
