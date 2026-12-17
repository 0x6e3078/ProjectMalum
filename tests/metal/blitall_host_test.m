// Host test of 2u: -copyFromTexture:toTexture: and the sliceCount/levelCount variant are copies,
// not MALUM_RESOLVE_FALLBACK's silent no-op (before: the command buffer Completed with nothing
// copied). On this Mac (no V3D) each run of copies reaches the region copy, which ends the command
// buffer in Error with its reason and leaves the destination untouched; counts past the textures
// are errors naming the selector; texture sizes without a common level are errors. The pairing of
// levels and slices is Apple's (r2u/cp.m: the common slices and levels, the destination's level 0
// taking the source level of its size). The bytes are checked on V3D by test_mfcs test_copy_bytes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
typedef void (^Enc)(id<MTLBlitCommandEncoder> e);
static id<MTLCommandBuffer> run(id<MTLCommandQueue> q, Enc enc) {
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
  enc(e);
  [e endEncoding];
  [c commit];
  [c waitUntilCompleted];
  return c;
}
static id<MTLTexture> mk(id dev, NSUInteger w, NSUInteger levels, NSUInteger slices, uint8_t v) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:w mipmapped:levels > 1];
  td.textureType = MTLTextureType2DArray; td.arrayLength = slices; td.mipmapLevelCount = levels;
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  for (NSUInteger l = 0; l < levels; ++l)
    for (NSUInteger s = 0; s < slices; ++s) {
      const NSUInteger lw = w >> l ? w >> l : 1;
      uint8_t *p = malloc(lw * lw * 4); memset(p, v, lw * lw * 4);
      [t replaceRegion:MTLRegionMake2D(0, 0, lw, lw) mipmapLevel:l slice:s withBytes:p bytesPerRow:lw * 4 bytesPerImage:0];
      free(p);
    }
  return t;
}
static int untouched(id<MTLTexture> t, uint8_t v) {
  for (NSUInteger l = 0; l < t.mipmapLevelCount; ++l)
    for (NSUInteger s = 0; s < t.arrayLength; ++s) {
      const NSUInteger lw = t.width >> l ? t.width >> l : 1;
      uint8_t *p = malloc(lw * lw * 4);
      [t getBytes:p bytesPerRow:lw * 4 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, lw, lw) mipmapLevel:l slice:s];
      for (NSUInteger i = 0; i < lw * lw * 4; ++i) if (p[i] != v) { free(p); return 0; }
      free(p);
    }
  return 1;
}
#define ERR(c, what) ((c).status == MTLCommandBufferStatusError && [(c).error.localizedDescription containsString:@what])
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  Class enc = objc_getClass("MalumV3DBlitCommandEncoder");
  CHECK(class_getInstanceMethod(enc, @selector(copyFromTexture:toTexture:)) &&
        class_getInstanceMethod(enc, @selector(copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount:)),
        "the blit encoder implements both texture-to-texture copies");
  id<MTLTexture> S = mk(dev, 16, 4, 3, 0x40), D = mk(dev, 16, 4, 3, 0x11), D8 = mk(dev, 8, 2, 2, 0x11), D5 = mk(dev, 5, 1, 1, 0x11);
  id<MTLCommandBuffer> c;
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromTexture:S toTexture:D]; });
  CHECK(ERR(c, "copyFromTexture:") && untouched(D, 0x11), "whole texture, no V3D: Error, nothing copied (%s)",
        c.status == MTLCommandBufferStatusError ? c.error.localizedDescription.UTF8String : "Completed");
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromTexture:S toTexture:D8]; });
  CHECK(ERR(c, "copyFromTexture:") && untouched(D8, 0x11), "whole texture into a smaller one, no V3D: Error (%s)",
        c.status == MTLCommandBufferStatusError ? c.error.localizedDescription.UTF8String : "Completed");
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromTexture:S toTexture:D5]; });
  CHECK(ERR(c, "no level of the same size"), "16x16 into 5x5: Error (%s)",
        c.status == MTLCommandBufferStatusError ? c.error.localizedDescription.UTF8String : "Completed");
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:1 sourceLevel:1 toTexture:D destinationSlice:0 destinationLevel:1 sliceCount:2 levelCount:2]; });
  CHECK(ERR(c, "copyFromTexture:") && untouched(D, 0x11), "slices 1-2 levels 1-2, no V3D: Error, nothing copied (%s)",
        c.status == MTLCommandBufferStatusError ? c.error.localizedDescription.UTF8String : "Completed");
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:2 toTexture:D destinationSlice:0 destinationLevel:2 sliceCount:1 levelCount:3]; });
  CHECK(ERR(c, "levelCount:") && ERR(c, "levels 2-4") && untouched(D, 0x11), "levels past the end: Error naming the selector (%s)",
        c.status == MTLCommandBufferStatusError ? c.error.localizedDescription.UTF8String : "Completed");
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:2 sourceLevel:0 toTexture:D destinationSlice:2 destinationLevel:0 sliceCount:2 levelCount:1]; });
  CHECK(ERR(c, "sliceCount:") && ERR(c, "slices 2-3") && untouched(D, 0x11), "slices past the end: Error naming the selector, nothing copied (%s)",
        c.status == MTLCommandBufferStatusError ? c.error.localizedDescription.UTF8String : "Completed");
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 toTexture:D destinationSlice:0 destinationLevel:0 sliceCount:0 levelCount:0]; });
  CHECK(c.status == MTLCommandBufferStatusCompleted && !c.error, "zero counts: Completed");
  printf("%s: %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
  return fails ? 1 : 0;
}}
