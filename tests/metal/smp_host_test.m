// Host test of 2v (sampler LOD clamps and anisotropy): a sampler state keeps lodMinClamp,
// lodMaxClamp and maxAnisotropy and the app render encoder hands them to mfrp; the encoders'
// lodMinClamp:lodMaxClamp: setters replace the sampler's clamps (as on Apple's GPU, r2u/lod.m) and
// the ...SamplerStates:lodMinClamps:lodMaxClamps:withRange: arrays are answered, render and compute.
// What the clamps, bias, min_lod_clamp and anisotropy produce is checked on V3D against Apple's
// output by test_mfcs test_texture_types (tt_lod_*, tt_bias_*, tt_imp_*, tt_fs_*) and the
// SAMPLER_STATE fields by test_v3d71_cl job G.
// build: clang -fobjc-arc -I../../drivers/v3d71/air2v3d/runtime ... smp_host_test.m
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <float.h>
#include "../../drivers/v3d71/air2v3d/runtime/mfcs.h"
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static void *ivar_ptr(id o, const char *name) {
  Ivar iv = class_getInstanceVariable(object_getClass(o), name);
  return iv ? (uint8_t *)(__bridge void *)o + ivar_getOffset(iv) : NULL;
}
static int smp_is(const struct mfcs_sampler *s, float lo, float hi, unsigned aniso) {
  return s && s->valid && s->lod_clamp == 1 && s->lod_min == lo && s->lod_max == hi && s->max_aniso == aniso;
}
static void smp_print(const char *what, const struct mfcs_sampler *s) {
  if (s) printf("     %s: valid %u, lod_clamp %u, %g .. %g, maxAnisotropy %u\n", what, s->valid, s->lod_clamp, s->lod_min, s->lod_max, s->max_aniso);
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
  sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
  sd.lodMinClamp = 1.5f; sd.lodMaxClamp = 2.5f; sd.maxAnisotropy = 8;
  id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd];
  id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
  CHECK(s1 && s0, "sampler states made");

  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  struct mfrp_draw_state *st = re ? (struct mfrp_draw_state *)ivar_ptr(re, "_st") : NULL;
  CHECK(st != NULL, "app render encoder (%s) with its mfrp draw state", re ? class_getName(object_getClass(re)) : "nil");
  if (st) {
    [re setFragmentSamplerState:s1 atIndex:0];
    smp_print("fragment 0", &st->fs.samplers[0]);
    CHECK(smp_is(&st->fs.samplers[0], 1.5f, 2.5f, 8), "the sampler's lodMinClamp 1.5, lodMaxClamp 2.5, maxAnisotropy 8 reach mfrp");
    [re setFragmentSamplerState:s0 atIndex:1];
    smp_print("fragment 1", &st->fs.samplers[1]);
    CHECK(smp_is(&st->fs.samplers[1], 0.0f, FLT_MAX, 1), "a default sampler: 0 .. FLT_MAX, maxAnisotropy 1");
    [re setVertexSamplerState:s1 lodMinClamp:0.25f lodMaxClamp:1.25f atIndex:2];
    smp_print("vertex 2", &st->vs.samplers[2]);
    CHECK(smp_is(&st->vs.samplers[2], 0.25f, 1.25f, 8), "setVertexSamplerState:lodMinClamp:lodMaxClamp: replaces the sampler's clamps");
    [re setFragmentSamplerState:s0 lodMinClamp:3.0f lodMaxClamp:4.0f atIndex:3];
    CHECK(smp_is(&st->fs.samplers[3], 3.0f, 4.0f, 1), "setFragmentSamplerState:lodMinClamp:lodMaxClamp: replaces the sampler's clamps");
    [re setFragmentSamplerState:s1 atIndex:3];
    CHECK(smp_is(&st->fs.samplers[3], 1.5f, 2.5f, 8), "binding again without clamps: the sampler's own");
    const SEL fa = @selector(setFragmentSamplerStates:lodMinClamps:lodMaxClamps:withRange:);
    const SEL va = @selector(setVertexSamplerStates:lodMinClamps:lodMaxClamps:withRange:);
    const BOOL hasArrays = [re respondsToSelector:fa] && [re respondsToSelector:va] &&
                           class_getInstanceMethod(object_getClass(re), fa) && class_getInstanceMethod(object_getClass(re), va);
    CHECK(hasArrays, "render encoder implements set{Vertex,Fragment}SamplerStates:lodMinClamps:lodMaxClamps:withRange:");
    if (hasArrays) {
      __unsafe_unretained id ss[2] = { s0, s1 };
      const float lo[2] = { 0.5f, 2.0f }, hi[2] = { 0.75f, 3.0f };
      [re setFragmentSamplerStates:ss lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(4, 2)];
      [re setVertexSamplerStates:ss lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(6, 2)];
      smp_print("fragment 5", &st->fs.samplers[5]);
      CHECK(smp_is(&st->fs.samplers[4], 0.5f, 0.75f, 1) && smp_is(&st->fs.samplers[5], 2.0f, 3.0f, 8) &&
            smp_is(&st->vs.samplers[6], 0.5f, 0.75f, 1) && smp_is(&st->vs.samplers[7], 2.0f, 3.0f, 8),
            "the array setters land at their indices with their clamps");
    }
  }
  [re endEncoding];

  id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
  const SEL ca = @selector(setSamplerStates:lodMinClamps:lodMaxClamps:withRange:);
  CHECK(ce && class_getInstanceMethod(object_getClass(ce), ca),
        "compute encoder implements setSamplerStates:lodMinClamps:lodMaxClamps:withRange:");
  uint8_t *set = ce ? ivar_ptr(ce, "_sampLodSet") : NULL;
  float *mn = ce ? ivar_ptr(ce, "_sampLodMin") : NULL, *mx = ce ? ivar_ptr(ce, "_sampLodMax") : NULL;
  CHECK(set && mn && mx, "compute encoder keeps per-slot LOD clamps");
  if (set && mn && mx) {
    [ce setSamplerState:s1 lodMinClamp:0.25f lodMaxClamp:1.0f atIndex:1];
    CHECK(set[1] == 1 && mn[1] == 0.25f && mx[1] == 1.0f, "setSamplerState:lodMinClamp:lodMaxClamp: kept for the dispatch");
    [ce setSamplerState:s1 atIndex:1];
    CHECK(set[1] == 0, "setSamplerState: drops the override (the sampler's clamps again)");
    if (class_getInstanceMethod(object_getClass(ce), ca)) {
      __unsafe_unretained id ss[2] = { s0, s1 };
      const float lo[2] = { 0.5f, 2.0f }, hi[2] = { 0.75f, 3.0f };
      [ce setSamplerStates:ss lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(2, 2)];
      CHECK(set[2] && set[3] && mn[2] == 0.5f && mx[2] == 0.75f && mn[3] == 2.0f && mx[3] == 3.0f,
            "compute array setter lands at its indices with its clamps");
    }
  }
  [ce endEncoding];
  printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails);
  return fails ? 1 : 0;
} }
