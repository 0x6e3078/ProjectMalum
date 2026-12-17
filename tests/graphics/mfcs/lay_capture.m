// lay_capture: layered rendering on this Mac's GPU - the reference for the V3D render back end's
// renderTargetArrayLength / [[render_target_array_index]] (mfrp: a pass-through geometry shader
// that hands each primitive on with its layer, and per-layer tile lists; test_mfcs test_layered
// runs the same functions and draws on V3D).
// Every case renders into a 2D array texture of <slices> slices, the pass's attachment slice
// <base>, renderTargetArrayLength <length>, and reads every slice back. Measured on Apple's GPU:
// a primitive goes to the layer of its first (provoking) vertex; a layer at or past the pass's
// length goes to the pass's layer 0; the clear (or load) and store cover the pass's layers only.
// Writes into the current directory:
//   lay_vs.bc, lay_vs_pt.bc, lay_vs_nl.bc, lay_fs.bc, lay_fs_layer.bc   the functions' AIR
//   cases.txt     one case name per line
//   <case>.txt    "<vs> <fs> <MTLPixelFormat> <w> <h> <slices> <base> <length> <load> <depth> <prim>
//                  <nverts> <ninst>"
//                 load: 1 = load (the texture starts as <case>.init), 2 = clear to (0.1, 0.2, 0.3, 0.4);
//                 depth: 1 = a Depth32Float 2D array, cleared to 1, compare less, not stored;
//                 prim: MTLPrimitiveType
//   <case>.vtx    nverts x (float4 position, float4 colour, uint4 (layer, layer step per instance, 0, 0))
//   <case>.init   the texture's slices before the pass (load 1), tight rows
//   <case>.out    every slice after the pass, tight rows
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct V { float4 p; float4 c; uint4 l; };\n"
  "struct VO { float4 p [[position]]; float4 c; uint layer [[render_target_array_index]]; };\n"
  "struct VP { float4 p [[position]]; float4 c; uint layer [[render_target_array_index]]; float s [[point_size]]; };\n"
  "struct VN { float4 p [[position]]; float4 c; };\n"
  "vertex VO lay_vs(uint v [[vertex_id]], uint i [[instance_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VO o; o.p = vb[v].p; o.c = vb[v].c * float4(1.0f - 0.125f * float(i), 1.0f, 1.0f, 1.0f);\n"
  "  o.layer = vb[v].l.x + i * vb[v].l.y; return o; }\n"
  "vertex VP lay_vs_pt(uint v [[vertex_id]], uint i [[instance_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VP o; o.p = vb[v].p; o.c = vb[v].c; o.layer = vb[v].l.x + i * vb[v].l.y; o.s = 1.0f; return o; }\n"
  "vertex VN lay_vs_nl(uint v [[vertex_id]], const device V *vb [[buffer(0)]]) {\n"
  "  VN o; o.p = vb[v].p; o.c = vb[v].c; return o; }\n"
  "fragment float4 lay_fs(VN i [[stage_in]]) { return i.c; }\n"
  "struct FI { float4 p [[position]]; float4 c; uint layer [[render_target_array_index]]; };\n"
  "fragment float4 lay_fs_layer(FI i [[stage_in]]) { return float4(i.c.rg * 0.5f, 0.125f * float(i.layer), 1.0f); }\n";
struct lay_case { const char *name, *vs, *fs; unsigned pf, w, h, slices, base, length, load, depth, prim, ninst; };
static const struct lay_case kCases[] = {
  { "inst4", "lay_vs", "lay_fs", 70, 40, 32, 4, 0, 4, 2, 0, 3, 4 },
  { "provoking", "lay_vs", "lay_fs", 70, 40, 32, 4, 0, 4, 2, 0, 3, 1 },
  { "out_of_range", "lay_vs", "lay_fs", 70, 40, 32, 4, 1, 2, 2, 0, 3, 1 },
  { "fs_layer", "lay_vs", "lay_fs_layer", 70, 40, 32, 4, 0, 4, 2, 0, 3, 4 },
  { "strip", "lay_vs", "lay_fs", 70, 40, 32, 3, 0, 3, 2, 0, 4, 3 },
  { "lines", "lay_vs", "lay_fs", 70, 40, 32, 3, 0, 3, 2, 0, 1, 3 },
  { "points", "lay_vs_pt", "lay_fs", 70, 40, 32, 3, 0, 3, 2, 0, 0, 3 },
  { "depth", "lay_vs", "lay_fs", 70, 40, 32, 3, 0, 3, 2, 1, 3, 3 },
  { "load", "lay_vs", "lay_fs", 70, 40, 32, 4, 0, 4, 1, 0, 3, 4 },
  { "no_layer", "lay_vs_nl", "lay_fs", 70, 40, 32, 3, 0, 3, 2, 0, 3, 1 },
  { "big_bgra8", "lay_vs", "lay_fs", 80, 200, 136, 6, 0, 6, 2, 0, 3, 6 },
  { "rgba16f", "lay_vs", "lay_fs", 115, 40, 32, 3, 1, 2, 2, 0, 3, 2 },
  { "many", "lay_vs", "lay_fs", 70, 16, 16, 24, 2, 20, 2, 0, 3, 22 },
};
struct vtx { float p[4], c[4]; uint32_t l[4]; };
static unsigned
mk_vtx(const struct lay_case *c, struct vtx *o)
{
  unsigned n = 0;
#define V(x, y, z, r, g, b, a, l0, ls) o[n++] = (struct vtx){ { x, y, z, 1 }, { r, g, b, a }, { l0, ls, 0, 0 } }
  if (!strcmp(c->name, "provoking")) {
    /* one triangle per first-vertex layer; the other vertices name other layers */
    V(-0.9f, -0.9f, 0, 1, 0, 0, 1, 1, 0); V(0.1f, -0.9f, 0, 1, 0, 0, 1, 3, 0); V(-0.9f, 0.1f, 0, 1, 0, 0, 1, 0, 0);
    V(0.9f, 0.9f, 0, 0, 1, 0, 1, 3, 0); V(-0.1f, 0.9f, 0, 0, 1, 0, 1, 1, 0); V(0.9f, -0.1f, 0, 0, 1, 0, 1, 2, 0);
    V(-0.5f, 0.0f, 0, 0, 0, 1, 1, 0, 0); V(0.5f, 0.0f, 0, 0, 0, 1, 1, 2, 0); V(0.0f, 0.8f, 0, 0, 0, 1, 1, 3, 0);
  } else if (!strcmp(c->name, "out_of_range")) {
    V(-1, -1, 0, 1, 1, 0, 1, 7, 0); V(3, -1, 0, 1, 1, 0, 1, 7, 0); V(-1, 3, 0, 1, 1, 0, 1, 7, 0);
    V(-0.5f, -0.5f, 0, 0, 1, 1, 1, 1, 0); V(0.5f, -0.5f, 0, 0, 1, 1, 1, 1, 0); V(0, 0.5f, 0, 0, 1, 1, 1, 1, 0);
  } else if (!strcmp(c->name, "strip")) {
    V(-0.8f, -0.8f, 0, 1, 0, 0, 1, 0, 1); V(-0.8f, 0.8f, 0, 0, 1, 0, 1, 2, 1); V(0.0f, -0.6f, 0, 0, 0, 1, 1, 1, 1);
    V(0.2f, 0.7f, 0, 1, 1, 0, 1, 0, 1); V(0.8f, -0.8f, 0, 1, 0, 1, 1, 2, 1);
  } else if (!strcmp(c->name, "lines")) {
    V(-0.9f, -0.7f, 0, 1, 0, 0, 1, 0, 1); V(0.9f, 0.6f, 0, 0, 1, 0, 1, 0, 1);
    V(-0.8f, 0.8f, 0, 0, 0, 1, 1, 1, 1); V(0.7f, -0.9f, 0, 1, 1, 1, 1, 0, 1);
  } else if (!strcmp(c->name, "points")) {
    for (int k = 0; k < 6; k++)
      V(-0.75f + 0.3f * k, -0.6f + 0.25f * k, 0, 0.2f * k, 1, 1 - 0.15f * k, 1, (uint32_t)(k % 2), 1);
  } else if (!strcmp(c->name, "depth")) {
    /* per layer: a near triangle then a far one over it (the far one fails the test where they overlap) */
    V(-0.9f, -0.9f, 0.3f, 1, 0, 0, 1, 0, 1); V(0.6f, -0.9f, 0.3f, 1, 0, 0, 1, 0, 1); V(-0.9f, 0.6f, 0.3f, 1, 0, 0, 1, 0, 1);
    V(-0.6f, -0.6f, 0.7f, 0, 1, 0, 1, 0, 1); V(0.9f, -0.6f, 0.7f, 0, 1, 0, 1, 0, 1); V(-0.6f, 0.9f, 0.7f, 0, 1, 0, 1, 0, 1);
  } else if (!strcmp(c->name, "no_layer")) {
    V(-1, -1, 0, 0.5f, 0.25f, 1, 1, 0, 0); V(3, -1, 0, 0.5f, 0.25f, 1, 1, 0, 0); V(-1, 3, 0, 0.5f, 0.25f, 1, 1, 0, 0);
  } else {
    /* a triangle per instance on the instance's layer; fs_layer and the formats too */
    V(-0.9f, -0.8f, 0, 1, 0.5f, 0, 1, 0, 1); V(0.8f, -0.4f, 0, 0, 1, 0.5f, 1, 0, 1); V(-0.3f, 0.9f, 0, 0.5f, 0, 1, 1, 0, 1);
  }
#undef V
  return n;
}
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "lay_capture: %s\n", e.description.UTF8String); return 1; }
  NSArray *fns = @[ @"lay_vs", @"lay_vs_pt", @"lay_vs_nl", @"lay_fs", @"lay_fs_layer" ];
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in fns) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "lay_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct lay_case *c = &kCases[ci];
    const NSUInteger W = c->w, H = c->h, bpp = c->pf == 115 ? 8 : 4, img = W * H * bpp;
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = F[@(c->vs)]; rd.fragmentFunction = F[@(c->fs)];
    rd.colorAttachments[0].pixelFormat = (MTLPixelFormat)c->pf;
    if (c->depth) rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    rd.inputPrimitiveTopology = c->prim == 0 ? MTLPrimitiveTopologyClassPoint
                                : c->prim <= 2 ? MTLPrimitiveTopologyClassLine : MTLPrimitiveTopologyClassTriangle;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!ps) { fprintf(stderr, "lay_capture: %s: %s\n", c->name, e.description.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = MTLTextureType2DArray; td.pixelFormat = (MTLPixelFormat)c->pf;
    td.width = W; td.height = H; td.arrayLength = c->slices;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    /* every slice starts with a pattern: slices outside the pass must keep it */
    NSMutableData *init = [NSMutableData dataWithLength:img * c->slices];
    uint8_t *ib = init.mutableBytes;
    for (NSUInteger i = 0; i < img * c->slices; i++)
      ib[i] = (uint8_t)((i * 7 + (i / img) * 61) & 0xff);
    if (c->pf == 115)   /* half floats in [0, 1): 0x3xxx exponents only */
      for (NSUInteger i = 1; i < img * c->slices; i += 2)
        ib[i] = (uint8_t)(0x30 | (ib[i] & 0x07));
    for (NSUInteger s = 0; s < c->slices; s++)
      [t replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 slice:s withBytes:ib + s * img
           bytesPerRow:W * bpp bytesPerImage:img];
    id<MTLTexture> dt = nil;
    if (c->depth) {
      MTLTextureDescriptor *dd = [MTLTextureDescriptor new];
      dd.textureType = MTLTextureType2DArray; dd.pixelFormat = MTLPixelFormatDepth32Float;
      dd.width = W; dd.height = H; dd.arrayLength = c->slices;
      dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
      dt = [d newTextureWithDescriptor:dd];
    }
    struct vtx v[16];
    const unsigned nv = mk_vtx(c, v);
    id<MTLBuffer> vb = [d newBufferWithBytes:v length:nv * sizeof(struct vtx) options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].slice = c->base;
    rp.colorAttachments[0].loadAction = c->load == 1 ? MTLLoadActionLoad : MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.4);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (dt) {
      rp.depthAttachment.texture = dt; rp.depthAttachment.slice = c->base;
      rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
      rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    }
    rp.renderTargetArrayLength = c->length;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    if (dt) {
      MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
      dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
      [re setDepthStencilState:[d newDepthStencilStateWithDescriptor:dsd]];
    }
    [re setVertexBuffer:vb offset:0 atIndex:0];
    [re drawPrimitives:(MTLPrimitiveType)c->prim vertexStart:0 vertexCount:nv instanceCount:c->ninst];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "lay_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:img * c->slices];
    for (NSUInteger s = 0; s < c->slices; s++)
      [t getBytes:(uint8_t *)out.mutableBytes + s * img bytesPerRow:W * bpp bytesPerImage:img
       fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 slice:s];
    NSString *n = @(c->name);
    [[NSString stringWithFormat:@"%s %s %u %u %u %u %u %u %u %u %u %u %u\n", c->vs, c->fs, c->pf, c->w, c->h, c->slices,
      c->base, c->length, c->load, c->depth, c->prim, nv, c->ninst]
      writeToFile:[n stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [[NSData dataWithBytes:v length:nv * sizeof(struct vtx)] writeToFile:[n stringByAppendingString:@".vtx"] atomically:NO];
    [init writeToFile:[n stringByAppendingString:@".init"] atomically:NO];
    [out writeToFile:[n stringByAppendingString:@".out"] atomically:NO];
    [list appendFormat:@"%@\n", n];
    unsigned changed = 0;
    for (NSUInteger s = 0; s < c->slices; s++)
      changed += memcmp(ib + s * img, (uint8_t *)out.bytes + s * img, img) != 0;
    printf("%-14s %u of %u slices changed\n", c->name, changed, c->slices);
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
}}
