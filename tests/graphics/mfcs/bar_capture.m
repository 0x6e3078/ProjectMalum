// bar_capture: render pass barriers - the functions (compiled by this Mac's Metal front end) and the
// expected output for the V3D render back end's mfrp_pass_barrier (2y: the pass's job ends at the
// barrier and the next one loads the attachments; before, the barriers were no-ops). test_mfcs
// test_barrier draws the same on V3D. Apple's GPUs do not have these barriers - Metal's validation
// layer on this Mac: "-textureBarrier is not supported on this device", "scope cannot contain
// MTLBarrierScopeRenderTargets", "afterStages can not contain MTLRenderStageTile or
// MTLRenderStageFragment on this device", and without it draw 1 reads 0 - so the expected output is
// computed from Metal's definition (the Mac2 family GPUs' behaviour), not read back.
// A 64x16 pass with two RGBA8 colour attachments A (0) and B (1), cleared to (0.1, 0.2, 0.3, 1):
//   draw 0 (bar_fs0, B masked): a gradient into A - red x * 4, green y * 16 - over the whole target;
//   the case's barrier;
//   draw 1 (bar_fs1, A masked): reads A at its own pixel (A bound as fragment texture 0, read())
//           and writes 255 - that into B, over the whole target.
// With the barrier every pixel of B is the inverse of the gradient: (251 - 4x, 247 - 16y, 191, 255)
// (A: 4x + 2, 16y + 8, 64, 255 - no rounding ties). Cases: the barrier selector used. A depth attachment (cleared, not stored) is
// present in the "_depth" cases, carried across the barrier by V3D's split (draw 1 tests less
// against draw 0's depth 0.25 at depth 0.5: nothing of draw 1 passes, so B stays clear there; the
// right half has draw 1 at depth 0.1, which passes).
// Writes into the current directory:
//   bar_vs.bc, bar_fs0.bc, bar_fs1.bc   the functions' AIR
//   cases.txt                           one case name per line
//   <case>.txt                          "<w> <h> <barrier> <depth>"  barrier: 1 textureBarrier,
//                                       2 memoryBarrierWithScope:RenderTargets after/before Fragment,
//                                       3 memoryBarrierWithResources:{A} after/before Fragment
//   <case>.out                          B as Metal defines it after the pass, tight rows
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct VO { float4 p [[position]]; };\n"
  "vertex VO bar_vs(uint v [[vertex_id]], constant float4 &q [[buffer(0)]]) { VO o;"
  " float2 t = float2((v == 1 || v == 3 || v == 4) ? 1.0 : 0.0, (v == 2 || v == 4 || v == 5) ? 1.0 : 0.0);"
  " o.p = float4(mix(q.x, q.z, t.x), mix(-1.0, 1.0, t.y), q.y, 1); return o; }\n"
  "struct F2 { float4 a [[color(0)]]; float4 b [[color(1)]]; };\n"
  "fragment F2 bar_fs0(VO i [[stage_in]]) { F2 o; o.a = float4(i.p.x * 4.0 / 255.0, i.p.y * 16.0 / 255.0, 64.0 / 255.0, 1); o.b = float4(0); return o; }\n"
  "fragment F2 bar_fs1(VO i [[stage_in]], texture2d<float> a [[texture(0)]]) { F2 o;"
  " float4 v = a.read(uint2(i.p.xy)); o.a = float4(0); o.b = float4(1.0 - v.rgb, 1); return o; }\n";
struct bar_case { const char *name; unsigned barrier, depth; };
static const struct bar_case kCases[] = {
  { "texture_barrier", 1, 0 },
  { "scope_rt", 2, 0 },
  { "resources", 3, 0 },
  { "scope_rt_depth", 2, 1 },
};
int main(void) { @autoreleasepool {
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  NSError *e = nil;
  id<MTLLibrary> L = [d newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { fprintf(stderr, "bar_capture: %s\n", e.description.UTF8String); return 1; }
  NSMutableDictionary *F = [NSMutableDictionary dictionary];
  for (NSString *fn in @[ @"bar_vs", @"bar_fs0", @"bar_fs1" ]) {
    id<MTLFunction> f = [L newFunctionWithName:fn];
    NSData *bc = (NSData *)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")];
    if (!bc) { fprintf(stderr, "bar_capture: no AIR for %s\n", fn.UTF8String); return 1; }
    [bc writeToFile:[fn stringByAppendingString:@".bc"] atomically:NO];
    F[fn] = f;
  }
  const NSUInteger W = 64, H = 16;
  NSMutableString *list = [NSMutableString string];
  for (size_t ci = 0; ci < sizeof(kCases) / sizeof(kCases[0]); ++ci) {
    const struct bar_case *c = &kCases[ci];
    /* the pipelines must be valid for Metal (they are what test_barrier builds) */
    for (int k = 0; k < 2; k++) {
      MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
      rd.vertexFunction = F[@"bar_vs"]; rd.fragmentFunction = F[k ? @"bar_fs1" : @"bar_fs0"];
      rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
      rd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
      rd.colorAttachments[k ? 0 : 1].writeMask = MTLColorWriteMaskNone;
      if (c->depth) rd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
      if (![d newRenderPipelineStateWithDescriptor:rd error:&e]) { fprintf(stderr, "bar_capture: %s\n", e.description.UTF8String); return 1; }
    }
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 4];
    uint8_t *o = out.mutableBytes;
    for (unsigned y = 0; y < H; y++)
      for (unsigned x = 0; x < W; x++) {
        uint8_t *px = o + (y * W + x) * 4;
        /* the depth cases: draw 1's left half (depth 0.5) fails "less" against draw 0's 0.25: B clear */
        if (c->depth && x < W / 2) { px[0] = 26; px[1] = 51; px[2] = 77; px[3] = 255; continue; }
        px[0] = (uint8_t)(255 - (4 * x + 2)); px[1] = (uint8_t)(255 - (16 * y + 8)); px[2] = 191; px[3] = 255;
      }
    NSString *cn = @(c->name);
    [out writeToFile:[cn stringByAppendingString:@".out"] atomically:NO];
    [[NSString stringWithFormat:@"%lu %lu %u %u\n", (unsigned long)W, (unsigned long)H, c->barrier, c->depth]
      writeToFile:[cn stringByAppendingString:@".txt"] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    [list appendFormat:@"%s\n", c->name];
    printf("bar_capture: %-16s B (4,4) %u %u %u %u  (40,12) %u %u %u %u\n", c->name, o[(4 * W + 4) * 4], o[(4 * W + 4) * 4 + 1],
           o[(4 * W + 4) * 4 + 2], o[(4 * W + 4) * 4 + 3], o[(12 * W + 40) * 4], o[(12 * W + 40) * 4 + 1], o[(12 * W + 40) * 4 + 2],
           o[(12 * W + 40) * 4 + 3]);
  }
  [list writeToFile:@"cases.txt" atomically:NO encoding:NSUTF8StringEncoding error:nil];
  printf("bar_capture: %zu cases written\n", sizeof(kCases) / sizeof(kCases[0]));
} return 0; }
