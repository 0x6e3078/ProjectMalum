// Host test of 2z2 (sweep P4: what pipeline and pass descriptors ask for). Functions are compiled by
// this Mac's Metal (their AIR is what the plug-in translates); objects only Apple's device makes (a
// rasterization rate map, a counter sample buffer) come from it too. Checked:
//  - render pipelines without a vertex function get nil and the reason in applications, however they are
//    asked for; WindowServer's still get a pipeline state ("ws", as a process of that name);
//  - render pipelines with a post-tessellation vertex function, maxVertexAmplificationCount 2, or
//    preloaded dynamic libraries, and mesh render pipelines, are refused with the reason;
//  - compute pipeline descriptors: their linkedFunctions are read (a linked function without AIR is
//    named), binary linked functions and dynamic libraries refused; label and
//    maxTotalThreadsPerThreadgroup kept by the pipeline state;
//  - render passes with a rasterization rate map, custom sample positions or a counter sample
//    buffer fail the command buffer with the reason.
// (On this Mac there is no V3D: pipelines that pass these checks stop at "back end unavailable".)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
@interface NSObject (MalumDevice)
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static const char *es(NSError *e) { return e ? e.localizedDescription.UTF8String : "(no error)"; }
static BOOL has(NSError *e, const char *s) { return e && strstr(e.localizedDescription.UTF8String, s); }
static NSString *kSrc = @"#include <metal_stdlib>\nusing namespace metal;\n"
  "struct CP { float4 p [[attribute(0)]]; };\n"
  "struct VO { float4 p [[position]]; };\n"
  "[[patch(triangle, 3)]] vertex VO tvs(patch_control_point<CP> cp [[stage_in]], float3 b [[position_in_patch]]) {"
  " VO o; o.p = cp[0].p * b.x + cp[1].p * b.y + cp[2].p * b.z; return o; }\n"
  "vertex VO pvs(uint v [[vertex_id]]) { VO o; o.p = float4(0, 0, 0, 1); return o; }\n"
  "fragment float4 pfs() { return float4(1); }\n"
  "[[visible]] float lnk_f(float x);\n"
  "kernel void lnk_k(device float *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = lnk_f(float(i)); }\n"
  "[[visible]] float lnk_f(float x) { return x * 3.0 + 1.0; }\n"
  "[[mesh]] void mfn(metal::mesh<VO, void, 3, 1, topology::triangle> m) { }\n";
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
  NSError *e = nil;
  id<MTLLibrary> L = [apple newLibraryWithSource:kSrc options:nil error:&e];
  if (!L) { printf("FAIL library: %s\n", es(e)); return 2; }
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  const BOOL ws = argc > 2 && !strcmp(argv[2], "ws");

  // 0. no vertex function (Apple's Metal stops the program: "vertexFunction must not be nil")
  if (ws) {
    // The plug-in learns here which process it is in; there is no accelerator to open
    if ([[objc_getClass(MALUM_DEVICE_CLASS) alloc] initWithAcceleratorPort:0]) return 2;
  }
  for (int k = 0; k < 9; ++k) { // nothing, only a fragment function, no descriptor; three ways to ask
    MTLRenderPipelineDescriptor *d = k / 3 == 2 ? nil : [MTLRenderPipelineDescriptor new];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d.label = @"glass";
    if (k / 3 == 1) d.fragmentFunction = [L newFunctionWithName:@"pfs"];
    __block id state = nil; __block NSError *why = nil;
    if (k % 3 == 0) { NSError *x = nil; state = [dev newRenderPipelineStateWithDescriptor:d error:&x]; why = x; }
    if (k % 3 == 1) { NSError *x = nil; MTLRenderPipelineReflection *r = nil; state = [dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionBindingInfo reflection:&r error:&x]; why = x; }
    if (k % 3 == 2) {
      dispatch_semaphore_t done = dispatch_semaphore_create(0);
      [dev newRenderPipelineStateWithDescriptor:d completionHandler:^(id p_, NSError *x) { state = p_; why = x; dispatch_semaphore_signal(done); }];
      if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) why = nil;
    }
    const char *what = k / 3 == 0 ? "no functions" : k / 3 == 1 ? "only a fragment function" : "no descriptor";
    if (ws) CHECK(state && !why, "WindowServer, %s (%d): a pipeline as before", what, k % 3);
    else CHECK(!state && has(why, k / 3 == 2 ? "pipeline descriptor is nil" : "vertexFunction must not be nil"), "%s (%d): %s", what, k % 3, es(why));
  }
  if (ws) { printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails); return fails ? 1 : 0; }

  CHECK([dev respondsToSelector:@selector(supportsVertexAmplificationCount:)],
        "device implements the vertex amplification query");
  CHECK([dev supportsVertexAmplificationCount:1] && ![dev supportsVertexAmplificationCount:2],
        "vertex amplification matches the single-view pipeline limit");

  // 1. render pipelines
  MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
  rd.vertexFunction = [L newFunctionWithName:@"tvs"]; rd.fragmentFunction = [L newFunctionWithName:@"pfs"];
  rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  e = nil; id p = [dev newRenderPipelineStateWithDescriptor:rd error:&e];
  CHECK(!p && has(e, "tessellation"), "post-tessellation vertex function: %s", es(e));
  rd.vertexFunction = [L newFunctionWithName:@"pvs"];
  rd.maxVertexAmplificationCount = 2;
  e = nil; p = [dev newRenderPipelineStateWithDescriptor:rd error:&e];
  CHECK(!p && has(e, "maxVertexAmplificationCount 2"), "maxVertexAmplificationCount 2: %s", es(e));
  rd.maxVertexAmplificationCount = 1;
  rd.fragmentPreloadedLibraries = @[ (id)[NSObject new] ];
  e = nil; p = [dev newRenderPipelineStateWithDescriptor:rd error:&e];
  CHECK(!p && has(e, "fragmentPreloadedLibraries"), "fragmentPreloadedLibraries: %s", es(e));
  rd.fragmentPreloadedLibraries = @[];
  e = nil; p = [dev newRenderPipelineStateWithDescriptor:rd error:&e];
  CHECK(!p && has(e, "V3D back end unavailable"), "plain pipeline gets past the checks: %s", es(e));
  MTLMeshRenderPipelineDescriptor *md = [MTLMeshRenderPipelineDescriptor new];
  md.meshFunction = [L newFunctionWithName:@"mfn"]; md.fragmentFunction = [L newFunctionWithName:@"pfs"];
  md.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  e = nil; p = [dev newRenderPipelineStateWithMeshDescriptor:md options:0 reflection:nil error:&e];
  CHECK(!p && has(e, "mesh render pipelines") && has(e, "mfn"), "mesh render pipeline: %s", es(e));

  // 2. compute pipeline descriptors
  MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
  cd.computeFunction = [L newFunctionWithName:@"lnk_k"];
  MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
  lf.functions = @[ (id)[NSObject new] ];
  cd.linkedFunctions = lf;
  e = nil; p = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&e];
  CHECK(!p && has(e, "linked function") && has(e, "no AIR"), "linkedFunctions are read (one without AIR named): %s", es(e));
  lf.functions = @[ [L newFunctionWithName:@"lnk_f"] ];
  lf.binaryFunctions = @[ (id)[NSObject new] ];
  cd.linkedFunctions = lf;   /* the descriptor keeps a copy */
  e = nil; p = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&e];
  CHECK(!p && has(e, "binary function"), "binary linked functions refused: %s", es(e));
  lf.binaryFunctions = @[];
  cd.linkedFunctions = lf;
  e = nil; p = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&e];
  CHECK(!p && has(e, "back end unavailable"), "lnk_k with lnk_f linked gets to the back end: %s", es(e));
  cd.preloadedLibraries = @[ (id)[NSObject new] ];
  e = nil; p = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&e];
  CHECK(!p && has(e, "preloadedLibraries"), "preloadedLibraries: %s", es(e));
  {
    Class pc = objc_getClass("MalumV3DComputePipelineState");
    Ivar mx = class_getInstanceVariable(pc, "_rvMaxThreads"), lb = class_getInstanceVariable(pc, "_rvLabel");
    id ps = class_createInstance(pc, 0);
    NSUInteger m0 = [ps maxTotalThreadsPerThreadgroup], m1 = 0;
    if (mx) { *(NSUInteger *)((char *)(__bridge void *)ps + ivar_getOffset(mx)) = 64; m1 = [ps maxTotalThreadsPerThreadgroup]; }
    if (lb) object_setIvar(ps, lb, @"lab");
    CHECK(mx && lb && m0 == 1024 && m1 == 64 && [[ps label] isEqualToString:@"lab"],
          "pipeline state: descriptor maxTotalThreadsPerThreadgroup 64 -> %lu (without: %lu), label %s", (unsigned long)m1,
          (unsigned long)m0, [[ps label] UTF8String] ?: "(nil)");
  }

  // 3. render passes
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
  // Built-in pipelines without app functions must treat the label as metadata.
  // Slot 2 holds arbitrary client bytes. A label must never turn them into geometry.
  uint32_t pixels[2][16 * 16] = {0};
  for (int i = 0; i < 2; ++i) {
    // Only WindowServer gets such a pipeline state from the device
    Class states = objc_getClass("MalumV3DRenderPipelineState");
    Ivar named = class_getInstanceVariable(states, "_label");
    NSString *label = i ? @"glass" : @"ordinary";
    id<MTLRenderPipelineState> state = class_createInstance(states, 0);
    if (!named) return 2;
    object_setIvar(state, named, label);
    CHECK([state.label isEqualToString:label], "pipeline label %s", label.UTF8String);
    // App command buffers route to the AIR encoder. Exercise the built-in
    // encoder directly, giving it the same retained attachment as WindowServer.
    Class cls = objc_getClass("MalumV3DRenderCommandEncoder");
    id<MTLRenderCommandEncoder> enc = class_createInstance(cls, 0);
    Ivar attachment = class_getInstanceVariable(cls, "_colorTex");
    if (!attachment || !rt) return 2;
    object_setIvar(enc, attachment, (__bridge id)CFBridgingRetain(rt));
    uint32_t white[16 * 16];
    memset(white, 255, sizeof white);
    [rt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:white bytesPerRow:64];
    const float bytes[12] = {1,1,12,12,2,3,1,0,0,1};
    [enc setRenderPipelineState:state];
    [enc setVertexBytes:bytes length:sizeof bytes atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:1];
    [enc endEncoding];
    [rt getBytes:pixels[i] bytesPerRow:64 fromRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0];
    CHECK(pixels[i][0] == UINT32_MAX,
          "read back corner for %s", label.UTF8String);
  }
  CHECK(!memcmp(pixels[0], pixels[1], sizeof pixels[0]), "pipeline labels leave pixels unchanged");
  MTLRasterizationRateMapDescriptor *rmd = [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(16, 16, 1)];
  MTLRasterizationRateLayerDescriptor *ld = [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(1, 1, 0)];
  [rmd setLayer:ld atIndex:0];
  id<MTLRasterizationRateMap> rmap = [apple newRasterizationRateMapWithDescriptor:rmd];
  id<MTLCounterSampleBuffer> csb = nil;
  for (id<MTLCounterSet> cs in apple.counterSets) {
    if (![cs.name isEqualToString:MTLCommonCounterSetTimestamp]) continue;
    MTLCounterSampleBufferDescriptor *sd = [MTLCounterSampleBufferDescriptor new];
    sd.counterSet = cs; sd.sampleCount = 4; sd.storageMode = MTLStorageModeShared;
    csb = [apple newCounterSampleBufferWithDescriptor:sd error:nil];
  }
  for (int k = 0; k < 3; k++) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    const char *what = k == 0 ? "rasterizationRateMap" : k == 1 ? "custom sample positions" : "sampleBufferAttachments";
    if (k == 0) { if (!rmap) { printf("skip %s: this Mac made no rate map\n", what); continue; } rp.rasterizationRateMap = rmap; }
    if (k == 1) { MTLSamplePosition sp[4] = { { 0.25, 0.25 }, { 0.75, 0.25 }, { 0.25, 0.75 }, { 0.75, 0.75 } }; [rp setSamplePositions:sp count:4]; }
    if (k == 2) { if (!csb) { printf("skip %s: this Mac made no counter sample buffer\n", what); continue; } rp.sampleBufferAttachments[0].sampleBuffer = csb; }
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
    [re endEncoding];
    [c commit]; [c waitUntilCompleted];
    const char *needle = k == 0 ? "rasterizationRateMap" : k == 1 ? "sample positions" : "counter sampling";
    CHECK(c.error && strstr(c.error.localizedDescription.UTF8String, needle), "pass with %s: %s", what,
          c.error ? c.error.localizedDescription.UTF8String : "(no error)");
  }
  printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails);
  return fails ? 1 : 0;
} }
