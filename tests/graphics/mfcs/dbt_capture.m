// dbt_capture: the depth bounds test (setDepthTestMinBound:maxBound:) on this Mac's GPU - the
// reference for the V3D render back end's mfrp_draw_state.depth_bounds (2z; before, the selector
// fell to the plug-in's stub and did nothing). test_mfcs test_depth_bounds draws the same on V3D.
// A 16x16 pass, RGBA8 colour cleared to black and Depth32Float cleared to 0.5 (not stored):
//   two draws, compare Always with depth writes, store depth 0.2 in columns 0..7 and 0.8 in 8..15
//   (black, no bounds test: bounds not set yet);
//   then the case's bounds (or none), and two red draws with the case's compare function: depth
//   <zb> in rows 8..15, <zt> in rows 0..7.
// What this Mac's GPU does (measured): the bounds test the depth already in the attachment, not the
// incoming depth, both bounds inclusive; with compare Less the depth test applies as well.
// Writes into the current directory:
//   dbt_vs.bc, dbt_fs.bc   the functions' AIR (vs: buffer 0 float4 rect x0,y0,x1,y1 in NDC, buffer 1
//                          float depth; fs: buffer 0 float4 colour)
//   cases.txt              one case name per line
//   <case>.txt             "<w> <h> <set> <min> <max> <compare> <write> <zb> <zt>"
//   <case>.out             the colour attachment after the pass, tight rows
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct VO { float4 p [[position]]; };\n"
  "vertex VO dbt_vs(uint v [[vertex_id]], constant float4 &q [[buffer(0)]], constant float &z [[buffer(1)]]) { VO o;"
  " float2 t = float2((v == 1 || v == 3 || v == 4) ? 1.0 : 0.0, (v == 2 || v == 4 || v == 5) ? 1.0 : 0.0);"
  " o.p = float4(mix(q.x, q.z, t.x), mix(q.y, q.w, t.y), z, 1); return o; }\n"
  "fragment float4 dbt_fs(VO i [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n";
struct dbt_case { const char *name; unsigned set; float min, max; unsigned compare, write; float zb, zt; };
static const struct dbt_case kCases[] = {
  { "stored_not_incoming", 1, 0.4f, 1.0f, MTLCompareFunctionAlways, 0, 0.3f, 0.6f },
  { "inclusive", 1, 0.2f, 0.8f, MTLCompareFunctionAlways, 0, 0.5f, 0.5f },
  { "low_only", 1, 0.0f, 0.5f, MTLCompareFunctionAlways, 0, 0.9f, 0.9f },
  { "with_depth_test", 1, 0.0f, 1.0f, MTLCompareFunctionLess, 1, 0.1f, 0.9f },
  { "bounds_less", 1, 0.1f, 0.3f, MTLCompareFunctionLess, 1, 0.1f, 0.15f },
  { "not_set", 0, 0.0f, 0.0f, MTLCompareFunctionAlways, 0, 0.3f, 0.6f },
};
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "dbt_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in @[ @"dbt_vs", @"dbt_fs" ]) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "dbt_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = F[@"dbt_vs"]; rd.fragmentFunction = F[@"dbt_fs"];
  rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
  id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
  if (!ps) { fprintf(stderr, "dbt_capture: %s\n", e.description.UTF8String); return 1; }
  const NSUInteger W = 16, H = 16;
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct dbt_case *c = &kCases[ci];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W
                                                                                height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> C = [d newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> D = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = C; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.depthAttachment.texture = D; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.5;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds0 = [d newDepthStencilStateWithDescriptor:dd];
    dd.depthCompareFunction = (MTLCompareFunction)c->compare; dd.depthWriteEnabled = c->write ? YES : NO;
    id<MTLDepthStencilState> ds1 = [d newDepthStencilStateWithDescriptor:dd];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re setDepthStencilState:ds0];
    const float black[4] = { 0, 0, 0, 1 }, red[4] = { 1, 0, 0, 1 };
    const float ql[4] = { -1, -1, 0, 1 }, qr[4] = { 0, -1, 1, 1 }, qb[4] = { -1, -1, 1, 0 }, qt[4] = { -1, 0, 1, 1 };
    const float z2 = 0.2f, z8 = 0.8f;
    [re setFragmentBytes:black length:16 atIndex:0];
    [re setVertexBytes:ql length:16 atIndex:0]; [re setVertexBytes:&z2 length:4 atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [re setVertexBytes:qr length:16 atIndex:0]; [re setVertexBytes:&z8 length:4 atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    if (c->set) [re setDepthTestMinBound:c->min maxBound:c->max];
    [re setDepthStencilState:ds1];
    [re setFragmentBytes:red length:16 atIndex:0];
    [re setVertexBytes:qb length:16 atIndex:0]; [re setVertexBytes:&c->zb length:4 atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [re setVertexBytes:qt length:16 atIndex:0]; [re setVertexBytes:&c->zt length:4 atIndex:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "dbt_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 4];
    [C getBytes:out.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    NSString *cn = @(c->name);
    [out writeToFile:[cn stringByAppendingString:@".out"] atomically:NO];
    [[NSString stringWithFormat:@"%lu %lu %u %g %g %u %u %g %g\n", (unsigned long)W, (unsigned long)H, c->set, c->min, c->max,
                                c->compare, c->write, c->zb, c->zt]
      writeToFile:[cn stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [list appendFormat:@"%s\n", c->name];
    const uint8_t *o = out.bytes;
    printf("dbt_capture: %-20s rows 0/15 red in columns:", c->name);
    for (int r = 0; r < 16; r += 15) {
      printf(" ");
      for (int x = 0; x < 16; x++) putchar(o[(r * W + x) * 4] ? 'R' : '.');
    }
    printf("\n");
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("dbt_capture: %zu cases written\n", sizeof(kCases) / sizeof(kCases[0]));
} return 0; }
