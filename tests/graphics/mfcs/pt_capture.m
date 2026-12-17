// pt_capture: [[point_size]] and [[point_coord]] on this Mac's GPU - the reference for the V3D
// render back end's points (2t: mfrp has V3D take the size per vertex from the VPM, keys point
// draws so the vertex stage applies Apple's limits and the fragment stage reads V3D's implicit
// point varyings; test_mfcs test_points runs the same functions and draws on V3D).
// Measured on Apple's GPU (M-series, macOS 27):
//   - a vertex function without [[point_size]] draws 1-pixel points;
//   - a point covers the pixel centres inside the square of side <size> around the vertex;
//     sizes from 511 up, +inf and NaN draw 511-pixel squares; sizes below 1/16 (0 included)
//     draw nothing; negative sizes draw a malformed square below and right of the vertex (not
//     captured: mfrp draws nothing for them);
//   - [[point_coord]] is (0, 0) at the square's upper left corner, y growing down the render
//     target: ((pixel centre - corner) / size);
//   - points are not clipped by their centre: the part of a square inside the viewport is
//     drawn even when the vertex lies outside it.
// Points are placed so that no square edge passes through a pixel centre (centres at .3), so
// there is no tie for the two GPUs' rules to settle differently.
// Writes into the current directory:
//   pt_vs.bc, pt_vs_nosz.bc, pt_vs_lay.bc, pt_fs.bc, pt_fs_pc.bc   the functions' AIR
//   cases.txt     one case name per line
//   <case>.txt    "<vs> <fs> <MTLPixelFormat> <w> <h> <slices> <prim> <nverts> <vpx> <vpy> <vpw> <vph>"
//                 every case clears to (0.1, 0.2, 0.3, 0); slices > 1: a 2D array texture rendered
//                 with renderTargetArrayLength = slices; prim: MTLPrimitiveType
//   <case>.vtx    nverts x (float4 position (clip space), float4 colour, float4 (size, layer, 0, 0))
//   <case>.out    every slice after the pass, tight rows
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct V { float4 p; float4 c; float4 s; };\n"
  "struct VO { float4 p [[position]]; float4 c; float s [[point_size]]; };\n"
  "struct VN { float4 p [[position]]; float4 c; };\n"
  "struct VL { float4 p [[position]]; float4 c; uint layer [[render_target_array_index]]; float s [[point_size]]; };\n"
  "vertex VO pt_vs(uint v [[vertex_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VO o; o.p = vb[v].p; o.c = vb[v].c; o.s = vb[v].s.x; return o; }\n"
  "vertex VN pt_vs_nosz(uint v [[vertex_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VN o; o.p = vb[v].p; o.c = vb[v].c; return o; }\n"
  "vertex VL pt_vs_lay(uint v [[vertex_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VL o; o.p = vb[v].p; o.c = vb[v].c; o.s = vb[v].s.x; o.layer = uint(vb[v].s.y); return o; }\n"
  "fragment float4 pt_fs(VN i [[stage_in]]) { return i.c; }\n"
  "fragment float4 pt_fs_pc(VN i [[stage_in]], float2 pc [[point_coord]]) { return float4(pc, i.c.b, 1.0f); }\n";
struct pt_case { const char *name, *vs, *fs; unsigned pf, w, h, slices, prim, vpx, vpy, vpw, vph; };
static const struct pt_case kCases[] = {
  { "sizes", "pt_vs", "pt_fs", 70, 64, 64, 1, 0, 0, 0, 64, 64 },
  { "coord", "pt_vs", "pt_fs_pc", 125, 48, 48, 1, 0, 0, 0, 48, 48 },
  { "default", "pt_vs_nosz", "pt_fs", 70, 32, 32, 1, 0, 0, 0, 32, 32 },
  { "tiny", "pt_vs", "pt_fs", 70, 16, 16, 1, 0, 0, 0, 16, 16 },
  { "max", "pt_vs", "pt_fs", 70, 528, 528, 1, 0, 0, 0, 528, 528 },
  { "inf", "pt_vs", "pt_fs", 70, 528, 528, 1, 0, 0, 0, 528, 528 },
  { "nan", "pt_vs", "pt_fs", 70, 528, 528, 1, 0, 0, 0, 528, 528 },
  { "vp_edge", "pt_vs", "pt_fs", 70, 32, 32, 1, 0, 8, 8, 16, 16 },
  { "vp_out", "pt_vs", "pt_fs", 70, 32, 32, 1, 0, 8, 8, 16, 16 },
  { "tri_psz", "pt_vs", "pt_fs", 70, 32, 32, 1, 3, 0, 0, 32, 32 },
  { "layered", "pt_vs_lay", "pt_fs", 70, 32, 32, 2, 0, 0, 0, 32, 32 },
  { "coord_layered", "pt_vs_lay", "pt_fs_pc", 125, 32, 32, 2, 0, 0, 0, 32, 32 },
};
struct vtx { float p[4], c[4], s[4]; };
static unsigned
mk_vtx(const struct pt_case *c, struct vtx *o)
{
  unsigned n = 0;
  /* (x, y): window position in the viewport's pixels */
#define V(x, y, r, g, b, sz, layer) o[n++] = (struct vtx){ { (x) / (c->vpw * 0.5f) - 1.0f, 1.0f - (y) / (c->vph * 0.5f), 0.5f, 1 }, \
                                                          { r, g, b, 1 }, { sz, layer, 0, 0 } }
  if (!strcmp(c->name, "sizes")) {
    const float sz[9] = { 1, 1.5f, 2, 3, 4, 5.5f, 6, 8, 13 };
    for (int k = 0; k < 9; k++)
      V(8.3f + (k % 3) * 20.0f, 8.3f + (k / 3) * 20.0f, 0.1f * k, 1.0f - 0.1f * k, 0.5f, sz[k], 0);
  } else if (!strcmp(c->name, "coord")) {
    V(8.3f, 8.3f, 0, 0, 0.25f, 4, 0); V(30.3f, 10.3f, 0, 0, 0.5f, 7, 0); V(20.3f, 32.3f, 0, 0, 0.75f, 12, 0);
  } else if (!strcmp(c->name, "default")) {
    for (int k = 0; k < 4; k++)
      V(4.3f + 7.0f * k, 6.3f + 5.0f * k, 1, 0.25f * k, 0, 0, 0);
  } else if (!strcmp(c->name, "tiny")) {
    /* at pixel centres: Apple draws the pixel from 1/16 up */
    V(2.5f, 2.5f, 1, 0, 0, 0.0f, 0); V(6.5f, 2.5f, 0, 1, 0, 0.03f, 0); V(10.5f, 2.5f, 0, 0, 1, 0.0625f, 0);
    V(2.5f, 8.5f, 1, 1, 0, 0.5f, 0); V(6.5f, 8.5f, 1, 0, 1, 0.99f, 0); V(10.5f, 8.5f, 0, 1, 1, -0.0f, 0);
  } else if (!strcmp(c->name, "max")) {
    V(264.3f, 264.3f, 1, 0.5f, 0, 1000.0f, 0);
  } else if (!strcmp(c->name, "inf")) {
    V(264.3f, 264.3f, 0, 0.5f, 1, INFINITY, 0);
  } else if (!strcmp(c->name, "nan")) {
    V(264.3f, 264.3f, 0.5f, 1, 0, NAN, 0);
  } else if (!strcmp(c->name, "vp_edge")) {
    /* viewport (8, 8) 16 x 16: squares across its edges (positions in viewport pixels) */
    V(0.3f, 8.3f, 1, 0, 0, 6, 0); V(15.8f, 4.3f, 0, 1, 0, 5, 0); V(8.3f, 0.2f, 0, 0, 1, 7, 0); V(8.3f, 8.3f, 1, 1, 1, 3, 0);
  } else if (!strcmp(c->name, "vp_out")) {
    /* vertices outside the viewport whose squares reach into it */
    V(-1.7f, 8.3f, 1, 0, 0, 6, 0); V(17.2f, 12.3f, 0, 1, 0, 5, 0); V(8.3f, -2.2f, 0, 0, 1, 7, 0);
  } else if (!strcmp(c->name, "tri_psz")) {
    /* [[point_size]] written for triangles: no effect */
    V(3.3f, 2.3f, 1, 0, 0, 9, 0); V(29.3f, 6.3f, 0, 1, 0, 9, 0); V(10.3f, 28.3f, 0, 0, 1, 9, 0);
  } else if (!strcmp(c->name, "layered")) {
    V(8.3f, 8.3f, 1, 0, 0, 5, 0); V(20.3f, 10.3f, 0, 1, 0, 3, 1); V(14.3f, 22.3f, 0, 0, 1, 8, 1); V(25.3f, 25.3f, 1, 1, 0, 0, 0);
  } else if (!strcmp(c->name, "coord_layered")) {
    V(9.3f, 9.3f, 0, 0, 0.25f, 6, 1); V(22.3f, 20.3f, 0, 0, 0.5f, 9, 0);
  }
#undef V
  return n;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "pt_capture: %s\n", e.description.UTF8String); return 1; }
  NSArray *fns = @[ @"pt_vs", @"pt_vs_nosz", @"pt_vs_lay", @"pt_fs", @"pt_fs_pc" ];
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in fns) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "pt_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct pt_case *c = &kCases[ci];
    const NSUInteger W = c->w, H = c->h, bpp = c->pf == 125 ? 16 : 4, img = W * H * bpp;
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = F[@(c->vs)]; rd.fragmentFunction = F[@(c->fs)];
    rd.colorAttachments[0].pixelFormat = (MTLPixelFormat)c->pf;
    /* a vertex function writing [[point_size]] is refused with the triangle class (AGX: "Vertex
     * shader writes point size but inputPrimitiveTopology is MTLPrimitiveTopologyClassTriangle");
     * the unspecified class draws triangles with it */
    rd.inputPrimitiveTopology = c->prim == 0 ? MTLPrimitiveTopologyClassPoint : MTLPrimitiveTopologyClassUnspecified;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!ps) { fprintf(stderr, "pt_capture: %s: %s\n", c->name, e.description.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = c->slices > 1 ? MTLTextureType2DArray : MTLTextureType2D; td.pixelFormat = (MTLPixelFormat)c->pf;
    td.width = W; td.height = H; td.arrayLength = c->slices;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    struct vtx v[16];
    const unsigned nv = mk_vtx(c, v);
    id<MTLBuffer> vb = [d newBufferWithBytes:v length:nv * sizeof(struct vtx) options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (c->slices > 1)
      rp.renderTargetArrayLength = c->slices;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re setViewport:(MTLViewport){ c->vpx, c->vpy, c->vpw, c->vph, 0, 1 }];
    [re setVertexBuffer:vb offset:0 atIndex:0];
    [re drawPrimitives:(MTLPrimitiveType)c->prim vertexStart:0 vertexCount:nv];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "pt_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:img * c->slices];
    for (NSUInteger s = 0; s < c->slices; s++)
      [t getBytes:(uint8_t *)out.mutableBytes + s * img bytesPerRow:W * bpp bytesPerImage:img
       fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 slice:s];
    NSString *n = @(c->name);
    [[NSString stringWithFormat:@"%s %s %u %u %u %u %u %u %u %u %u %u\n", c->vs, c->fs, c->pf, c->w, c->h, c->slices,
      c->prim, nv, c->vpx, c->vpy, c->vpw, c->vph]
      writeToFile:[n stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [[NSData dataWithBytes:v length:nv * sizeof(struct vtx)] writeToFile:[n stringByAppendingString:@".vtx"] atomically:NO];
    [out writeToFile:[n stringByAppendingString:@".out"] atomically:NO];
    [list appendFormat:@"%@\n", n];
    /* pixels drawn (alpha 1: the clear's is 0) */
    unsigned drawn = 0;
    for (NSUInteger i = 0; i < W * H * c->slices; i++) {
      const uint8_t *px = (const uint8_t *)out.bytes + i * bpp;
      float a;
      if (bpp == 16) memcpy(&a, px + 12, 4); else a = px[3] / 255.0f;
      drawn += a > 0.5f;
    }
    printf("%-14s %u pixels drawn\n", c->name, drawn);
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
}}
