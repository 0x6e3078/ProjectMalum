// Host test of 2y (render pass barriers): which of the app render encoder's barriers end the pass's
// job (-rvBarrier:, which calls mfrp_pass_barrier) - textureBarrier; memoryBarrierWithScope: over
// textures or render targets after the fragment or tile stage; memoryBarrierWithResources: naming a
// texture after the fragment or tile stage - and which order nothing this back end can write
// (after the vertex stage only, buffers only, no before-stages). rvBarrier: is wrapped to log the
// calls. What a split pass draws is checked by test_mfcs test_barrier (bar_capture).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static int gCalls;
static IMP oBar;
static void hBar(id s, SEL c, const char *what) { ++gCalls; ((void (*)(id, SEL, const char *))oBar)(s, c, what); }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  Method m = class_getInstanceMethod(objc_getClass("MalumV3DAppRenderEncoder"), sel_registerName("rvBarrier:"));
  if (m) oBar = method_setImplementation(m, (IMP)hBar);
  CHECK(m != NULL, "app render encoder has rvBarrier: (the pass split)");
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
  id<MTLBuffer> buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  struct { const char *what; int want; void (^call)(void); } cases[] = {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    { "textureBarrier", 1, ^{ [re textureBarrier]; } },
#pragma clang diagnostic pop
    { "scope RenderTargets, Fragment -> Fragment", 1, ^{ [re memoryBarrierWithScope:MTLBarrierScopeRenderTargets afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment]; } },
    { "scope Textures, Fragment -> Vertex", 1, ^{ [re memoryBarrierWithScope:MTLBarrierScopeTextures afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageVertex]; } },
    { "scope Textures, Tile -> Fragment", 1, ^{ [re memoryBarrierWithScope:MTLBarrierScopeTextures afterStages:MTLRenderStageTile beforeStages:MTLRenderStageFragment]; } },
    { "scope Buffers, Fragment -> Fragment (fragment functions cannot write buffers here)", 0, ^{ [re memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment]; } },
    { "scope Textures, Vertex -> Fragment (vertex functions cannot write here)", 0, ^{ [re memoryBarrierWithScope:MTLBarrierScopeTextures afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageFragment]; } },
    { "scope Textures, Fragment -> nothing", 0, ^{ [re memoryBarrierWithScope:MTLBarrierScopeTextures afterStages:MTLRenderStageFragment beforeStages:0]; } },
    { "resources {texture}, Fragment -> Fragment", 1, ^{ id<MTLResource> r[1] = { rt }; [re memoryBarrierWithResources:r count:1 afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment]; } },
    { "resources {buffer}, Fragment -> Fragment", 0, ^{ id<MTLResource> r[1] = { buf }; [re memoryBarrierWithResources:r count:1 afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment]; } },
    { "resources {texture}, Vertex -> Fragment", 0, ^{ id<MTLResource> r[1] = { rt }; [re memoryBarrierWithResources:r count:1 afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageFragment]; } },
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    gCalls = 0;
    cases[i].call();
    CHECK(gCalls == cases[i].want, "%s: %s", cases[i].what, gCalls ? "ends the job" : "nothing to do");
  }
  [re endEncoding];
  printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails);
  return fails ? 1 : 0;
} }
