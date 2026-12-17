// Host test of 2g: -generateMipmapsForTexture: is implemented by the blit encoder (no longer the
// zero-returning forwarder, which left the levels unwritten and the command buffer Completed).
// Without V3D (this Mac) the GPU kernel cannot run, so the command buffer must end in Error
// with the reason; a one-level texture is a no-op; after an unreached wait the call is recorded
// and replayed in order. 2r: 3D textures run kernel pectin_generate_mip3d, cube arrays the 2D kernel
// per face. The levels themselves are checked on V3D by test_mfcs test_generate_mip.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  Class BlitC = objc_getClass("MalumV3DBlitCommandEncoder");
  Method m = class_getInstanceMethod(BlitC, @selector(generateMipmapsForTexture:));
  CHECK(m != NULL, "blit encoder implements generateMipmapsForTexture:");
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:32 mipmapped:YES];
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  CHECK(t && t.mipmapLevelCount == 7, "mipmapped texture (%lu levels)", (unsigned long)t.mipmapLevelCount);
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLBlitCommandEncoder> b = [c blitCommandEncoder];
  [b generateMipmapsForTexture:t];
  [b endEncoding];
  [c commit];
  [c waitUntilCompleted];
  NSString *why = c.error.localizedDescription ?: @"";
  CHECK(c.status == MTLCommandBufferStatusError && [why containsString:@"generateMipmapsForTexture:"],
        "no V3D: command buffer Error with the reason (status %lu: %s)", (unsigned long)c.status, why.UTF8String);
  // 3D (2r): the GPU kernel pectin_generate_mip3d, not a refusal of 3D textures; without V3D its
  // pipeline cannot be made, so Error with that reason
  MTLTextureDescriptor *t3d = [MTLTextureDescriptor new];
  t3d.textureType = MTLTextureType3D; t3d.pixelFormat = MTLPixelFormatRGBA8Unorm; t3d.width = 8; t3d.height = 8; t3d.depth = 8;
  t3d.mipmapLevelCount = 4;
  id<MTLTexture> t3 = [dev newTextureWithDescriptor:t3d];
  id<MTLCommandBuffer> c3 = [q commandBuffer];
  id<MTLBlitCommandEncoder> b3 = [c3 blitCommandEncoder];
  [b3 generateMipmapsForTexture:t3];
  [b3 endEncoding];
  [c3 commit];
  [c3 waitUntilCompleted];
  why = c3.error.localizedDescription ?: @"";
  CHECK(t3 && t3.depth == 8 && c3.status == MTLCommandBufferStatusError && [why containsString:@"pectin_generate_mip3d"] &&
        ![why containsString:@"3D textures:"], "3D: the 3D kernel, no V3D: Error (%s)", why.UTF8String);
  // cube array (2r): its 12 faces through the 2D kernel
  MTLTextureDescriptor *tcd = [MTLTextureDescriptor new];
  tcd.textureType = MTLTextureTypeCubeArray; tcd.pixelFormat = MTLPixelFormatRGBA8Unorm; tcd.width = 8; tcd.height = 8;
  tcd.arrayLength = 2; tcd.mipmapLevelCount = 4;
  id<MTLTexture> tc = [dev newTextureWithDescriptor:tcd];
  id<MTLCommandBuffer> c4 = [q commandBuffer];
  id<MTLBlitCommandEncoder> b4 = [c4 blitCommandEncoder];
  [b4 generateMipmapsForTexture:tc];
  [b4 endEncoding];
  [c4 commit];
  [c4 waitUntilCompleted];
  why = c4.error.localizedDescription ?: @"";
  CHECK(tc && c4.status == MTLCommandBufferStatusError && [why containsString:@"pectin_generate_mip:"] && ![why containsString:@"no view"],
        "cube array: the 2D kernel per face, no V3D: Error (%s)", why.UTF8String);
  // one level: nothing to do, Completed
  MTLTextureDescriptor *t1d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  id<MTLTexture> t1 = [dev newTextureWithDescriptor:t1d];
  id<MTLCommandBuffer> c1 = [q commandBuffer];
  id<MTLBlitCommandEncoder> b1 = [c1 blitCommandEncoder];
  [b1 generateMipmapsForTexture:t1];
  [b1 endEncoding];
  [c1 commit];
  [c1 waitUntilCompleted];
  CHECK(c1.status == MTLCommandBufferStatusCompleted && !c1.error, "one level: Completed (status %lu)", (unsigned long)c1.status);
  // after an unreached wait: recorded, then replayed (and fails the same way) once signalled
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  id<MTLCommandBuffer> c2 = [q commandBuffer];
  [c2 encodeWaitForEvent:ev value:1];
  id<MTLBlitCommandEncoder> b2 = [c2 blitCommandEncoder];
  CHECK(!strcmp(class_getName([(id)b2 class]), "MalumV3DRecEncoder"), "unreached wait: recording encoder (%s)", class_getName([(id)b2 class]));
  [b2 generateMipmapsForTexture:t];
  [b2 endEncoding];
  [c2 commit];
  usleep(20000);
  CHECK(c2.status != MTLCommandBufferStatusCompleted && c2.status != MTLCommandBufferStatusError, "waits for the event (status %lu)", (unsigned long)c2.status);
  ev.signaledValue = 1;
  [c2 waitUntilCompleted];
  why = c2.error.localizedDescription ?: @"";
  CHECK(c2.status == MTLCommandBufferStatusError && [why containsString:@"generateMipmapsForTexture:"],
        "replayed after the signal: Error with the reason (status %lu: %s)", (unsigned long)c2.status, why.UTF8String);
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
