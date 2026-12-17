// Compare floating-point classification and rounding with native Metal.
// fm_guard_f and fm_guard_h cover overflow in single precision and on
// conversion to half. fm_nan_bits distinguishes NaNs from infinities.
// fm_inf_min checks a bound after overflow. fm_half_grid exercises half
// additions with finite operands on both sides of the overflow threshold.
// Writes into the current directory:
//   fm_*.bc         the functions' AIR (fm_fs: the fragment function)
//   q.bin           buffer 0 of every draw: 8 x float4 (as pa_capture.m)
//   cases.txt       one case name per line
//   <case>.txt      "<prim> <nverts>"
//   <case>.out      the 16x16 RGBA32Float target after the pass (cleared to (0.1, 0.2, 0.3, 0))
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct VO { float4 p [[position]]; float4 r [[flat]]; };\n"
  "static float4 pix(uint v) { return float4((float(v % 16) + 0.5) / 8.0 - 1.0, 1.0 - (float(v / 16) + 0.5) / 8.0, 0.5, 1.0); }\n"
  "vertex VO fm_guard_f(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  const float a = float(v & 15) * (q[0].w * 6e18), t = a * a;\n"
  "  const bool inf = (as_type<uint>(t) & 0x7f800000) == 0x7f800000;\n"
  "  VO o; o.p = pix(v); o.r = float4(inf ? -1.0 : t * 1e-36, inf ? 1.0 : 0.0, float(v), 1); return o; }\n"
  /* 0 / 0 and an infinity divided by an infinity: NaN, told apart from an infinity by its
   * mantissa bits (only the classification is drawn: the finite quotients' last bits depend on
   * how each GPU divides) */
  "vertex VO fm_nan_bits(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  const float a = float(v & 3) * (q[0].w * 1.5e19), t = a * a, u = t / (t + float(v >> 6));\n"
  "  const uint ub = as_type<uint>(u);\n"
  "  const bool special = (ub & 0x7f800000) == 0x7f800000, nan = special && (ub & 0x007fffff) != 0;\n"
  "  VO o; o.p = pix(v); o.r = float4(special ? 2.0 : 1.0, nan ? 1.0 : 0.0, special ? 1.0 : 0.0, 1); return o; }\n"
  /* the overflowed value itself used afterwards: min with a finite bound */
  "vertex VO fm_inf_min(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  const half a = half(v & 15) * half(q[0].w * 64.0), t = a * a;\n"
  "  VO o; o.p = pix(v); o.r = float4(float(min(t, half(q[2].w * 4096.0))), float(t > half(60000.0)), 0, 1); return o; }\n"
  "vertex VO fm_guard_h(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  const float a = float(v & 15) * (q[0].w * 64.0), b = float(v >> 4) * (q[1].w * 0.25);\n"
  "  const half t = half(a * a + b);\n"
  "  const bool inf = (as_type<ushort>(t) & 0x7c00) == 0x7c00;\n"
  "  VO o; o.p = pix(v); o.r = float4(inf ? -1.0 : float(t) / 1024.0, b, inf ? 1.0 : 0.0, 1); return o; }\n"
  /* The input grid produces 64768 + 64*(x+y). Every finite result is
   * exactly representable. The diagonal x+y=12 is the first overflow. */
  "vertex VO fm_half_grid(uint v [[vertex_id]], constant float4 *q [[buffer(0)]]) {\n"
  "  half step = half(q[0].w * 64.0);\n"
  "  half row = half(q[1].w * 12800.0) + step * half(v >> 4);\n"
  "  half col = half(16384) + step * half(v & 15);\n"
  "  half total = (row + half(16000)) + (col + half(16384));\n"
  "  bool overflow = as_type<ushort>(total) > 0x7bffu;\n"
  "  return {pix(v), float4(float(row), float(col), float(overflow), 1.0)}; }\n"
  "fragment float4 fm_fs(VO i [[stage_in]]) { return i.r; }\n";
struct fm_case { const char *name; unsigned prim, nv; };
static const struct fm_case kCases[] = {
  { "fm_guard_f", 0, 256 }, { "fm_nan_bits", 0, 256 }, { "fm_inf_min", 0, 256 }, { "fm_guard_h", 0, 256 }, { "fm_half_grid", 0, 256 },
};
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> cq = [d newCommandQueue];
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "fm_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  NSMutableArray *names = [NSMutableArray arrayWithObject:@"fm_fs"];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) [names addObject:@(kCases[ci].name)];
  for (NSString *fn in names) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "fm_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  /* buffer 0: q[i] = (i + 0.5, -i - 0.25, 2i + 0.75, i / 4 + 1), the same bytes as pa_capture.m's
   * (the cases use the w components: 1, 1.25, 1.5) */
  float qv[8][4];
  for (unsigned i = 0; i < 8; i++) { qv[i][0] = i + 0.5f; qv[i][1] = -(float)i - 0.25f; qv[i][2] = 2 * i + 0.75f; qv[i][3] = i / 4.0f + 1; }
  qv[3][0] = 2.3f / 8 - 1; qv[3][1] = 1 - 3.4f / 8; qv[3][2] = 12.7f / 8 - 1; qv[3][3] = 1 - 10.6f / 8;
  NSData *qd = [NSData dataWithBytes:qv length:sizeof(qv)];
  [qd writeToFile:@"q.bin" atomically:NO];
  id<MTLBuffer> qb = [d newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
  const NSUInteger W = 16, H = 16;
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct fm_case *c = &kCases[ci];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = F[@(c->name)]; rd.fragmentFunction = F[@"fm_fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    rd.inputPrimitiveTopology = c->prim == 0 ? MTLPrimitiveTopologyClassPoint : MTLPrimitiveTopologyClassUnspecified;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:rd error:&e];
    if (!ps) { fprintf(stderr, "fm_capture: %s: %s\n", c->name, e.description.UTF8String); return 1; }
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
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "fm_capture: %s failed\n", c->name); return 1; }
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 16];
    [t getBytes:out.mutableBytes bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    NSString *cn = @(c->name);
    [out writeToFile:[cn stringByAppendingString:@".out"] atomically:NO];
    [[NSString stringWithFormat:@"%u %u\n", c->prim, c->nv] writeToFile:[cn stringByAppendingString:@".txt"]
                                                              atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [list appendFormat:@"%s\n", c->name];
    const float *o = out.bytes;
    if ([cn isEqualToString:@"fm_half_grid"]) {
      for (unsigned i = 0; i < W * H; ++i) {
        unsigned x = i % W, y = i / W;
        if (o[i*4] != 16000 + 64*y || o[i*4+1] != 16384 + 64*x ||
            o[i*4+2] != (x + y >= 12) || o[i*4+3] != 1) {
          fprintf(stderr, "fm_half_grid: unexpected result at %u,%u\n", x, y);
          return 1;
        }
      }
    }
    printf("fm_capture: %-10s pixel 37: %g %g %g %g\n", c->name, o[37 * 4], o[37 * 4 + 1], o[37 * 4 + 2], o[37 * 4 + 3]);
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("fm_capture: %zu cases written\n", sizeof(kCases) / sizeof(kCases[0]));
} return 0; }
