// Host test of 2r2 (layered rendering): render passes with renderTargetArrayLength above 1 pass
// the plug-in's checks for 2D array, cube and 3D attachments whose slices cover the layers (they
// reach the V3D back end, which is not there on this Mac), and are refused where the slices run
// out and for a plain 2D texture. Pipelines writing and reading [[render_target_array_index]] are
// compiled, and what layered passes produce is checked on V3D against Apple's output, by test_mfcs
// test_layered.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static NSString *pass_error(id<MTLCommandQueue> q, MTLRenderPassDescriptor *rp) {
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  [re endEncoding]; [c commit]; [c waitUntilCompleted];
  return c.error.localizedDescription ? c.error.localizedDescription : @"(no error)";
}
static id<MTLTexture> tex(id<MTLDevice> dev, MTLTextureType type, MTLPixelFormat pf, NSUInteger n) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:32 height:32 mipmapped:NO];
  d.textureType = type;
  if (type == MTLTextureType2DArray || type == MTLTextureTypeCubeArray) d.arrayLength = n;
  if (type == MTLTextureType3D) d.depth = n;
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  return [dev newTextureWithDescriptor:d];
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  CHECK(![dev supportsFamily:MTLGPUFamilyCommon2], "Common2 still not claimed (occlusion queries, indirect command buffers)");
  id<MTLTexture> arr = tex(dev, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 4);
  id<MTLTexture> cube = tex(dev, MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, 1);
  id<MTLTexture> t3 = tex(dev, MTLTextureType3D, MTLPixelFormatRGBA8Unorm, 5);
  id<MTLTexture> t2 = tex(dev, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 1);
  id<MTLTexture> darr = tex(dev, MTLTextureType2DArray, MTLPixelFormatDepth32Float, 4);
  CHECK(arr && cube && t3 && t2 && darr, "2D array, cube, 3D, 2D and depth 2D array attachments made");
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = arr; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.renderTargetArrayLength = 4;
  NSString *er = pass_error(q, rp);
  CHECK([er containsString:@"V3D back end unavailable"], "4 layers of a 4-slice 2D array pass the checks (%s)", er.UTF8String);
  rp.colorAttachments[0].slice = 1;
  er = pass_error(q, rp);
  CHECK([er containsString:@"past the attachment texture's slices"], "slice 1 + 4 layers of 4 slices: %s", er.UTF8String);
  rp.renderTargetArrayLength = 3;
  rp.depthAttachment.texture = darr; rp.depthAttachment.slice = 1; rp.depthAttachment.loadAction = MTLLoadActionClear;
  rp.depthAttachment.storeAction = MTLStoreActionDontCare;
  er = pass_error(q, rp);
  CHECK([er containsString:@"V3D back end unavailable"], "slice 1 + 3 layers with a transient depth 2D array (%s)", er.UTF8String);
  rp.depthAttachment.texture = nil;
  rp.colorAttachments[0].texture = cube; rp.colorAttachments[0].slice = 0; rp.renderTargetArrayLength = 6;
  er = pass_error(q, rp);
  CHECK([er containsString:@"V3D back end unavailable"], "the 6 faces of a cube (%s)", er.UTF8String);
  rp.colorAttachments[0].texture = t3; rp.colorAttachments[0].depthPlane = 1; rp.renderTargetArrayLength = 4;
  er = pass_error(q, rp);
  CHECK([er containsString:@"V3D back end unavailable"], "depth planes 1-4 of a 3D texture (%s)", er.UTF8String);
  rp.colorAttachments[0].texture = t2; rp.colorAttachments[0].depthPlane = 0; rp.renderTargetArrayLength = 2;
  er = pass_error(q, rp);
  CHECK([er containsString:@"past the attachment texture's slices"], "2 layers of a 2D texture: %s", er.UTF8String);
  rp.renderTargetArrayLength = 1;
  er = pass_error(q, rp);
  CHECK([er containsString:@"V3D back end unavailable"], "renderTargetArrayLength 1 is a plain pass (%s)", er.UTF8String);
  printf("%s: %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
  return fails ? 1 : 0;
}}
