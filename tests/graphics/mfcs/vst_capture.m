// vst_capture: vertex buffer strides on this Mac's GPU - the reference for the V3D render back end's
// MTLBufferLayoutStrideDynamic layouts (2w: the stride comes from the binding's attributeStride:;
// before, NSUIntegerMax went to the attribute record as 0xffffffff, and the attributeStride:
// setters were not implemented). test_mfcs test_vertex_stride draws the same on V3D.
// The pipeline reads float2 position (offset 0) and float4 colour (offset 8) of buffer 0 through a
// MTLVertexDescriptor ([[stage_in]]). Every case draws 8 triangles (24 vertices) into a 64x16 RGBA8
// target: triangle i covers the pixel centres of column band i (8 pixels wide), coloured
// ((i + 1) * 28, 255 - i * 20, 64, 255). The vertex data is written with the case's record size.
// Measured on Apple's GPU (M-series, macOS 27, scratchpad r2w/dyn*.m): with a fixed layout stride the
// attributeStride is ignored; with a dynamic one the attributeStride is the stride; the plain setters
// (setVertexBuffer:offset:atIndex:, setVertexBufferOffset:atIndex:) leave MTLAttributeStrideStatic,
// read as stride 0 (every vertex is vertex 0: nothing is drawn). Metal's validation layer calls
// that an error; the GPU draws as described.
// Writes into the current directory:
//   vst_vs.bc, vst_fs.bc   the functions' AIR
//   cases.txt              one case name per line
//   <case>.txt             "<w> <h> <nvtx> <record> <layout_stride> <attr_stride>"
//                          layout_stride: 0 = MTLBufferLayoutStrideDynamic; attr_stride: 0 = none
//                          (the plain setter); the draw reads nvtx vertices from offset 0
//   <case>.vtx             the vertex buffer (nvtx records of <record> bytes)
//   <case>.out             the colour target after the pass, tight rows
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct VI { float2 p [[attribute(0)]]; float4 c [[attribute(1)]]; };\n"
  "struct VO { float4 p [[position]]; float4 c; };\n"
  "vertex VO vst_vs(VI i [[stage_in]]) { VO o; o.p = float4(i.p, 0.5, 1); o.c = i.c; return o; }\n"
  "fragment float4 vst_fs(VO i [[stage_in]]) { return i.c; }\n";
/* record: bytes per vertex in the buffer; layout: 0 dynamic; attr: attributeStride (0 = plain
 * setter); how: 0 setVertexBuffer, 1 setVertexBuffer + setVertexBufferOffset:attributeStride:
 * (rebinding with a first stride of 8), 2 setVertexBytes */
struct vst_case { const char *name; unsigned record, layout, attr, how; };
static const struct vst_case kCases[] = {
  { "fixed24", 24, 24, 0, 0 },
  { "fixed48", 48, 48, 0, 0 },
  { "fixed48_attr24", 48, 48, 24, 0 },
  { "dyn24", 24, 0, 24, 0 },
  { "dyn48", 48, 0, 48, 0 },
  { "dyn32_offset_attr", 32, 0, 32, 1 },
  { "dyn40_bytes", 40, 0, 40, 2 },
  { "dyn_static", 24, 0, 0, 0 },
};
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "vst_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in @[ @"vst_vs", @"vst_fs" ]) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "vst_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  const NSUInteger W = 64, H = 16, NV = 24;
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct vst_case *c = &kCases[ci];
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = c->layout ? c->layout : MTLBufferLayoutStrideDynamic;
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = F[@"vst_vs"]; rd.fragmentFunction = F[@"vst_fs"]; rd.vertexDescriptor = vd;
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!ps) { fprintf(stderr, "vst_capture: %s: %s\n", c->name, e.description.UTF8String); return 1; }
    NSMutableData *vtx = [NSMutableData dataWithLength:NV * c->record];
    for (unsigned i = 0; i < 8; i++) {
      /* a triangle over band i: (x0, -3), (x0, 5), (x0 + 3 * width, 1) covers x0..x1 (and some of the
       * next band, which the next triangle draws over) at every row; no pixel centre on an edge */
      const float x0 = -1 + i / 4.0f, wd = 0.25f;
      const float P[3][2] = { { x0, -3.0f }, { x0, 5.0f }, { x0 + 3 * wd, 1.0f } };
      for (unsigned k = 0; k < 3; k++) {
        float *r = (float *)((uint8_t *)vtx.mutableBytes + (i * 3 + k) * c->record);
        r[0] = P[k][0]; r[1] = P[k][1];
        r[2] = (i + 1) * 28 / 255.0f; r[3] = (255 - i * 20) / 255.0f; r[4] = 64 / 255.0f; r[5] = 1;
      }
    }
    id<MTLBuffer> vb = [d newBufferWithBytes:vtx.bytes length:vtx.length options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W
                                                                                height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    if (c->how == 2) {
      [re setVertexBytes:vtx.bytes length:vtx.length attributeStride:c->attr atIndex:0];
    } else if (c->how == 1) {
      [re setVertexBuffer:vb offset:0 attributeStride:8 atIndex:0];
      [re setVertexBufferOffset:0 attributeStride:c->attr atIndex:0];
    } else if (c->attr) {
      [re setVertexBuffer:vb offset:0 attributeStride:c->attr atIndex:0];
    } else {
      [re setVertexBuffer:vb offset:0 atIndex:0];
    }
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:NV];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "vst_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 4];
    [t getBytes:out.mutableBytes bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    NSString *cn = @(c->name);
    [vtx writeToFile:[cn stringByAppendingString:@".vtx"] atomically:NO];
    [out writeToFile:[cn stringByAppendingString:@".out"] atomically:NO];
    [[NSString stringWithFormat:@"%lu %lu %lu %u %u %u\n", (unsigned long)W, (unsigned long)H, (unsigned long)NV, c->record,
                                c->layout, c->attr]
      writeToFile:[cn stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [list appendFormat:@"%s\n", c->name];
    const uint8_t *o = out.bytes;
    printf("vst_capture: %-18s band colours (row 8):", c->name);
    for (unsigned i = 0; i < 8; i++) printf(" %u", o[(8 * W + i * 8 + 4) * 4]);
    printf("\n");
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("vst_capture: %zu cases written\n", sizeof(kCases) / sizeof(kCases[0]));
} return 0; }
