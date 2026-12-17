// dep_capture: depth bias with its clamp (setDepthBias:slopeScale:clamp:) on this Mac's GPU - the
// reference for the V3D render back end's DEPTH_OFFSET packet (2u: the clamp goes to its Limit
// field; before, it was dropped; test_mfcs test_depth_state draws the same on V3D).
// Every case renders a 64x16 RGBA8 target with a Depth32Float attachment cleared to 1:
//   draw 0: a full-target quad at depth 0.75 (compare always, depth written, no bias), black;
//   draw 1: eight 8-pixel-wide strips, strip i at 0.75 - (i + 0.25) / 1000 (compare less) or at
//           0.75 + (i + 0.25) / 1000 (compare greater), depth not written, with the case's bias,
//           slope scale and clamp; strip i is coloured (i + 1) * 28 in red.
// A strip is drawn where its biased depth still passes the test against 0.75, so the strips
// drawn give the applied offset to 1/1000 (and the slope cases its change down the strip).
// Values are chosen so that no pixel centre lies on a threshold.
// Measured on Apple's GPU (M-series, macOS 27): the clamp limits the offset to [clamp, 0] for a
// negative clamp and [0, clamp] for a positive one; 0 does not clamp; a clamp of the other sign
// than the offset leaves the offset as it is.
// Writes into the current directory:
//   dep_vs.bc, dep_fs.bc   the functions' AIR
//   cases.txt              one case name per line
//   <case>.txt             "<w> <h> <nref> <nprobe> <compare> <bias> <slope> <clamp>"
//                          compare: MTLCompareFunction of draw 1; bias, slope, clamp: %.9g
//   <case>.vtx             (nref + nprobe) x (float4 position (clip space), float4 colour)
//   <case>.out             the colour target after the pass, tight rows
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct V { float4 p; float4 c; };\n"
  "struct VO { float4 p [[position]]; float4 c; };\n"
  "vertex VO dep_vs(uint v [[vertex_id]], const device V *vb [[buffer(0)]]) { VO o; o.p = vb[v].p; o.c = vb[v].c; return o; }\n"
  "fragment float4 dep_fs(VO i [[stage_in]]) { return i.c; }\n";
struct dep_case { const char *name; unsigned cmp; float bias, slope, clamp; float tilt; };
/* tilt: a strip's depth change from its top to its bottom row (0: flat) */
static const struct dep_case kCases[] = {
  { "none", 1, 0, 0, 0, 0 },
  /* Depth32Float near 0.75: r = 2^(-1 - 23); 75497 r = 0.0045 */
  { "units", 1, 75497.0f, 0, 0, 0 },
  { "units_noclamp", 1, 1.0e7f, 0, 0, 0 },
  { "units_clamp", 1, 1.0e7f, 0, 0.0045f, 0 },
  { "units_clamp_wide", 1, 75497.0f, 0, 0.1f, 0 },
  { "neg_clamp", 4, -1.0e7f, 0, -0.0045f, 0 },
  { "neg_posclamp", 4, -1.0e7f, 0, 0.0045f, 0 },
  { "pos_negclamp", 1, 1.0e7f, 0, -0.0045f, 0 },
  { "slope", 1, 0, 40.0f, 0, 0.001f },
  { "slope_clamp", 1, 0, 1.0e4f, 0.0045f, 0.001f },
  { "both_clamp", 1, 40000.0f, 20.0f, 0.0035f, 0.001f },
};
struct vtx { float p[4], c[4]; };
static unsigned quad(struct vtx *o, float x0, float x1, float z0, float z1, float r, float g, float b)
{
  /* NDC y +1 is the top row: z0 at the top, z1 at the bottom */
  const float P[6][3] = { { x0, 1, z0 }, { x1, 1, z0 }, { x0, -1, z1 }, { x1, 1, z0 }, { x1, -1, z1 }, { x0, -1, z1 } };
  for (int i = 0; i < 6; i++)
    o[i] = (struct vtx){ { P[i][0], P[i][1], P[i][2], 1 }, { r, g, b, 1 } };
  return 6;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "dep_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in @[ @"dep_vs", @"dep_fs" ]) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "dep_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = F[@"dep_vs"]; rd.fragmentFunction = F[@"dep_fs"];
  rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
  id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
  if (!ps) { fprintf(stderr, "dep_capture: %s\n", e.description.UTF8String); return 1; }
  const NSUInteger W = 64, H = 16;
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct dep_case *c = &kCases[ci];
    struct vtx v[6 + 48];
    unsigned nref = quad(v, -1, 1, 0.75f, 0.75f, 0, 0, 0), np = 0;
    const float sgn = c->cmp == 4 ? 1.0f : -1.0f;
    for (int i = 0; i < 8; i++) {
      const float z = 0.75f + sgn * (i + 0.25f) / 1000.0f;
      np += quad(v + nref + np, -1 + i / 4.0f, -1 + (i + 1) / 4.0f, z - c->tilt / 2, z + c->tilt / 2, (i + 1) * 28 / 255.0f,
                 0, 0);
    }
    id<MTLBuffer> vb = [d newBufferWithBytes:v length:(nref + np) * sizeof(struct vtx) options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W
                                                                                height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    td.pixelFormat = MTLPixelFormatDepth32Float; td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> z = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.depthAttachment.texture = z;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.clearDepth = 1.0;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds0 = [d newDepthStencilStateWithDescriptor:dd];
    dd.depthCompareFunction = (MTLCompareFunction)c->cmp; dd.depthWriteEnabled = NO;
    id<MTLDepthStencilState> ds1 = [d newDepthStencilStateWithDescriptor:dd];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re setVertexBuffer:vb offset:0 atIndex:0];
    [re setDepthStencilState:ds0];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:nref];
    [re setDepthStencilState:ds1];
    [re setDepthBias:c->bias slopeScale:c->slope clamp:c->clamp];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:nref vertexCount:np];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "dep_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 4];
    [t getBytes:out.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    NSString *n = @(c->name);
    [[NSString stringWithFormat:@"%u %u %u %u %u %.9g %.9g %.9g\n", (unsigned)W, (unsigned)H, nref, np, c->cmp, c->bias,
      c->slope, c->clamp] writeToFile:[n stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [[NSData dataWithBytes:v length:(nref + np) * sizeof(struct vtx)] writeToFile:[n stringByAppendingString:@".vtx"]
                                                                       atomically:NO];
    [out writeToFile:[n stringByAppendingString:@".out"] atomically:NO];
    [list appendFormat:@"%@\n", n];
    /* per strip: the rows drawn */
    printf("%-17s", c->name);
    for (int i = 0; i < 8; i++) {
      unsigned rows = 0;
      for (NSUInteger y = 0; y < H; y++)
        rows += ((const uint8_t *)out.bytes)[(y * W + i * 8 + 4) * 4] != 0;
      printf(" %2u", rows);
    }
    printf("   (rows drawn of strips 0..7)\n");
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
}}
