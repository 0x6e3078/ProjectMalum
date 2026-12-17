// pa_capture: private arrays and constant tables indexed at run time in vertex functions, on
// this Mac's GPU - the reference for air2nir's thread-private memory (2z11). test_mfcs
// test_private_arrays draws the same functions on V3D.
// The MSL idioms (each one a vertex function):
//   pa_quad      'float2 c[6] = { ... }; c[vid]' with zero components: clang writes the array with
//                llvm.memset + stores (what air2nir refused before 2z11)
//   pa_zero      'float a[16] = {}', written and read at run-time indices
//   pa_table     program-scope 'constant' tables (float2, ushort, uchar), indexed at run time
//                (SceneKit's ManipulatorInstancedCube_vert idiom: an addrspace(2) global)
//   pa_copy      'M r = m;' a struct with an array member copied from a constant buffer
//                (llvm.memcpy), then written and read at run-time indices
//   pa_pcopy     a private struct of arrays copied to another private one (memcpy private ->
//                private), the copy written, both read
//   pa_struct    an array of structs { float2; float } and a constant index table
//   pa_loop      an array filled and summed in loops with run-time bounds
//   pa_two       two arrays (float2[6], float4[3]) with memset-initialised zeros
//   pa_narrow    half and uchar arrays written at run-time indices (sub-word fields)
//   pa_geom      the par_probe idiom drawn as geometry: two triangles from a private quad table
// Every case but pa_geom draws 256 one-pixel points, vertex v at the centre of pixel (v % 16,
// v / 16) of a 16x16 RGBA32Float target, with the case's results for v as a flat colour; the
// values are small dyadic numbers (exact in fp32 on both GPUs). pa_geom draws 6 vertices
// (2 triangles) whose edges miss the pixel centres.
// Writes into the current directory:
//   pa_*.bc         the functions' AIR (pa_fs: the fragment function)
//   q.bin           buffer 0 of every draw: 8 x float4
//   cases.txt       one case name per line
//   <case>.txt      "<prim> <nverts>" (prim: MTLPrimitiveType; 0 points, 3 triangles)
//   <case>.out      the 16x16 RGBA32Float target after the pass (cleared to (0.1, 0.2, 0.3, 0))
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct VO { float4 p [[position]]; float4 r [[flat]]; };\n"
  "static float4 pix(uint v) { return float4((float(v % 16) + 0.5) / 8.0 - 1.0, 1.0 - (float(v / 16) + 0.5) / 8.0, 0.5, 1.0); }\n"
  "constant float2 kTab[6] = { float2(0.5, 1), float2(2, 0), float2(0, 3.25), float2(-1, 0), float2(4, 0.75), float2(0, 0) };\n"
  "constant ushort kIdx[36] = { 0,3,1, 0,2,3, 6,5,7, 6,4,5, 4,1,5, 4,0,1, 5,3,7, 5,1,3, 7,2,6, 7,3,2, 6,0,4, 6,2,0 };\n"
  "constant uchar kBytes[11] = { 3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5 };\n"
  "struct M { float4 r[4]; };\n"
  "struct S { float2 p; float k; };\n"
  "struct P { float4 a[5]; float b[3]; };\n"
  "vertex VO pa_quad(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  float2 c[6] = { float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1) };\n"
  "  VO o; o.p = pix(v); o.r = float4(c[v % 6], c[(v / 6) % 6] * q[0].x); return o; }\n"
  "vertex VO pa_zero(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  float a[16] = {}; a[v & 15] = q[0].x + float(v); a[(v + 5) & 15] += q[0].y;\n"
  "  VO o; o.p = pix(v); o.r = float4(a[v & 15], a[(v + 5) & 15], a[3], a[(v * 7) & 15]); return o; }\n"
  "vertex VO pa_table(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  float2 t = kTab[kIdx[v % 36] % 6];\n"
  "  VO o; o.p = pix(v); o.r = float4(t, float(kIdx[(v * 5) % 36]), float(kBytes[v % 11]) + q[1].w); return o; }\n"
  "vertex VO pa_copy(uint v [[vertex_id]], constant M &m [[buffer(0)]]) {\n"
  "  M r = m; r.r[v & 3].x += 1.0; r.r[(v >> 2) & 3].w = float(v);\n"
  "  VO o; o.p = pix(v); o.r = r.r[v & 3] + r.r[(v + 1) & 3] * 2.0 + r.r[(v >> 4) & 3] * 4.0; return o; }\n"
  "vertex VO pa_pcopy(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  P a; for (uint i = 0; i < 5; i++) a.a[i] = q[i] + float(v & 7); for (uint i = 0; i < 3; i++) a.b[i] = q[5][i];\n"
  "  P b = a; b.a[v % 5].y = -1.0; b.b[v % 3] = 8.0;\n"
  "  VO o; o.p = pix(v); o.r = b.a[v % 5] + a.a[(v + 2) % 5] + float4(b.b[(v / 3) % 3], a.b[v % 3], 0, 0); return o; }\n"
  "vertex VO pa_struct(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  S s[4] = { {q[0].xy, 0.25}, {q[0].zy, 0.5}, {q[0].xw, 0.75}, {q[0].zw, 1.0} };\n"
  "  const uint m[6] = { 0, 1, 2, 1, 3, 2 };\n"
  "  s[(v >> 3) & 3].k += 2.0;\n"
  "  VO o; o.p = pix(v); o.r = float4(s[m[v % 6]].p, s[m[v % 6]].k, s[v & 3].k); return o; }\n"
  "vertex VO pa_loop(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  float a[8]; for (uint i = 0; i < 8; i++) a[i] = q[1][i & 3] * float(i);\n"
  "  a[v & 7] += 1.0; float s = 0; for (uint i = 0; i <= (v & 7); i++) s += a[i];\n"
  "  VO o; o.p = pix(v); o.r = float4(s, a[(v + 3) & 7], a[(v >> 3) & 7], 1); return o; }\n"
  "vertex VO pa_two(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  float2 t[6] = { float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1) };\n"
  "  float4 col[3] = { float4(1, 0, 0, 1), float4(0, 1, 0, 1), float4(0, 0, 1, 1) };\n"
  "  VO o; o.p = pix(v); o.r = float4(mix(q[0].xy, q[0].zw, t[v % 6]), 0, 0) + col[v % 3] * q[1]; return o; }\n"
  "vertex VO pa_narrow(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  half h[8] = { 0.5h, 1.0h, 1.5h, 2.0h, 2.5h, 3.0h, 3.5h, 4.0h }; uchar u[13] = {};\n"
  "  h[v & 7] = half(q[2].x) + half(v & 15); u[v % 13] = uchar(v); u[(v + 3) % 13] += 7;\n"
  "  VO o; o.p = pix(v); o.r = float4(float(h[v & 7]), float(h[(v + 1) & 7]), float(u[v % 13]), float(u[(v + 3) % 13])); return o; }\n"
  "vertex VO pa_geom(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  float2 c[6] = { float2(0, 0), float2(1, 0), float2(0, 1), float2(1, 0), float2(1, 1), float2(0, 1) };\n"
  "  VO o; o.p = float4(mix(q[3].xy, q[3].zw, c[v]), 0.5, 1); o.r = float4(c[v], 0.25, 1); return o; }\n"
  "fragment float4 pa_fs(VO i [[stage_in]]) { return i.r; }\n";
struct pa_case { const char *name; unsigned prim, nv; };
static const struct pa_case kCases[] = {
  { "pa_quad", 0, 256 }, { "pa_zero", 0, 256 }, { "pa_table", 0, 256 }, { "pa_copy", 0, 256 },
  { "pa_pcopy", 0, 256 }, { "pa_struct", 0, 256 }, { "pa_loop", 0, 256 }, { "pa_two", 0, 256 },
  { "pa_narrow", 0, 256 }, { "pa_geom", 3, 6 },
};
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> cq = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "pa_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  NSMutableArray *names = [NSMutableArray arrayWithObject:@"pa_fs"];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) [names addObject:@(kCases[ci].name)];
  for (NSString *fn in names) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "pa_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  /* buffer 0: q[i] = (i + 0.5, -i - 0.25, 2i + 0.75, i / 4 + 1); q[3] is pa_geom's rectangle
   * (x0, y0, x1, y1) in clip space, its edges at x = 2.3, 12.7 and y = 3.4, 10.6 pixels */
  float qv[8][4];
  for (unsigned i = 0; i < 8; i++) { qv[i][0] = i + 0.5f; qv[i][1] = -(float)i - 0.25f; qv[i][2] = 2 * i + 0.75f; qv[i][3] = i / 4.0f + 1; }
  qv[3][0] = 2.3f / 8 - 1; qv[3][1] = 1 - 3.4f / 8; qv[3][2] = 12.7f / 8 - 1; qv[3][3] = 1 - 10.6f / 8;
  NSData *qd = [NSData dataWithBytes:qv length:sizeof(qv)];
  [qd writeToFile:@"q.bin" atomically:NO];
  id<MTLBuffer> qb = [d newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
  const NSUInteger W = 16, H = 16;
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct pa_case *c = &kCases[ci];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = F[@(c->name)]; rd.fragmentFunction = F[@"pa_fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    rd.inputPrimitiveTopology = c->prim == 0 ? MTLPrimitiveTopologyClassPoint : MTLPrimitiveTopologyClassUnspecified;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!ps) { fprintf(stderr, "pa_capture: %s: %s\n", c->name, e.description.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:W
                                                                                height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [cq commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re setVertexBuffer:qb offset:0 atIndex:0];
    [re drawPrimitives:(MTLPrimitiveType)c->prim vertexStart:0 vertexCount:c->nv];
    [re endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "pa_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 16];
    [t getBytes:out.mutableBytes bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    NSString *cn = @(c->name);
    [out writeToFile:[cn stringByAppendingString:@".out"] atomically:NO];
    [[NSString stringWithFormat:@"%u %u\n", c->prim, c->nv] writeToFile:[cn stringByAppendingString:@".txt"]
                                                              atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [list appendFormat:@"%s\n", c->name];
    const float *o = out.bytes;
    printf("pa_capture: %-10s pixel 37: %g %g %g %g\n", c->name, o[37 * 4], o[37 * 4 + 1], o[37 * 4 + 2], o[37 * 4 + 3]);
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("pa_capture: %zu cases written\n", sizeof(kCases) / sizeof(kCases[0]));
} return 0; }
