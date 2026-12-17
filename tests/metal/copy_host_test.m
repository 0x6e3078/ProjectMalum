// Host test of 2k: the blit copies run on V3D (kernel pectin_copy_bytes), not as CPU memcpy - buffer
// to buffer below the TFU's large aligned blocks, and every texture copy (to a texture, from and to a
// buffer, any level). Without V3D (this Mac) they cannot run: the command buffer ends in Error with
// the reason and the destination is untouched. Regions Metal does not allow are errors with their
// reason; empty regions do nothing; after an unreached wait a copy is recorded and replayed. The
// bytes themselves are checked on V3D by test_mfcs test_copy_bytes.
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
static int bufIs(id<MTLBuffer> b, uint8_t v) { for (NSUInteger i = 0; i < b.length; ++i) if (((uint8_t *)b.contents)[i] != v) return 0; return 1; }
static int texIs(id<MTLTexture> t, NSUInteger level, uint8_t v) {
  const NSUInteger w = t.width >> level ? t.width >> level : 1, h = t.height >> level ? t.height >> level : 1;
  uint8_t *p = malloc(w * h * 4);
  [t getBytes:p bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level];
  int ok = 1;
  for (NSUInteger i = 0; i < w * h * 4; ++i) if (p[i] != v) ok = 0;
  free(p);
  return ok;
}
static void texSet(id<MTLTexture> t, NSUInteger level, uint8_t v) {
  const NSUInteger w = t.width >> level ? t.width >> level : 1, h = t.height >> level ? t.height >> level : 1;
  uint8_t *p = malloc(w * h * 4);
  memset(p, v, w * h * 4);
  [t replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:level withBytes:p bytesPerRow:w * 4];
  free(p);
}
#define ERR(c, what) ((c).status == MTLCommandBufferStatusError && [(c).error.localizedDescription containsString:@what])
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLBuffer> A = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
  id<MTLBuffer> B = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
  memset(A.contents, 0x22, A.length); memset(B.contents, 0x11, B.length);
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:8 mipmapped:YES];
  id<MTLTexture> S = [dev newTextureWithDescriptor:td], D = [dev newTextureWithDescriptor:td];
  CHECK(S && D && D.mipmapLevelCount == 5, "textures (%lu levels)", (unsigned long)D.mipmapLevelCount);
  for (NSUInteger l = 0; l < 5; ++l) { texSet(S, l, 0x33); texSet(D, l, 0x44); }
  id<MTLCommandBuffer> c;
  const MTLSize s4 = MTLSizeMake(4, 4, 1);
  // buffer to buffer: small and unaligned (the old memcpy cases)
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromBuffer:A sourceOffset:1 toBuffer:B destinationOffset:3 size:10]; });
  CHECK(ERR(c, "copyFromBuffer:") && bufIs(B, 0x11), "buffer copy, no V3D: Error, nothing copied (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromBuffer:A sourceOffset:4090 toBuffer:B destinationOffset:0 size:8]; });
  CHECK(ERR(c, "outside") && bufIs(B, 0x11), "source range past the end: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromBuffer:A sourceOffset:0 toBuffer:B destinationOffset:4095 size:2]; });
  CHECK(ERR(c, "destination range"), "destination range past the end: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromBuffer:A sourceOffset:0 toBuffer:B destinationOffset:0 size:0]; });
  CHECK(c.status == MTLCommandBufferStatusCompleted && !c.error, "size 0: Completed");
  // texture to texture, levels 0 and 2
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1, 1, 0) sourceSize:s4
             toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2, 2, 0)]; });
  CHECK(ERR(c, "copyFromTexture:") && texIs(D, 0, 0x44), "texture copy, no V3D: Error, nothing copied (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:2 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(4, 2, 1)
             toTexture:D destinationSlice:0 destinationLevel:2 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "copyFromTexture:") && texIs(D, 2, 0x44), "level 2 copy, no V3D: Error, nothing copied (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(14, 0, 0) sourceSize:s4
             toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "outside level 0"), "region past the source's edge: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:5 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
             toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "no level 5"), "missing level: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:s4
             toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "2D"), "slice 1 of a 2D texture: Error (%s)", c.error.localizedDescription.UTF8String);
  MTLTextureDescriptor *t2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:16 height:8 mipmapped:NO];
  id<MTLTexture> H = [dev newTextureWithDescriptor:t2];
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:s4
             toTexture:H destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "another size"), "pixels of another size: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(0, 4, 1)
             toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(c.status == MTLCommandBufferStatusCompleted && texIs(D, 0, 0x44), "empty region: Completed, nothing copied");
  // buffer to texture, texture to buffer
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromBuffer:A sourceOffset:4 sourceBytesPerRow:64 sourceBytesPerImage:256 sourceSize:s4
            toTexture:D destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(1, 0, 0)]; });
  CHECK(ERR(c, "copyFromBuffer:...toTexture:") && texIs(D, 1, 0x44), "buffer to texture level 1, no V3D: Error, nothing copied (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromBuffer:A sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:32 sourceSize:s4
            toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "less than a row"), "source rows shorter than the region: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromBuffer:A sourceOffset:4000 sourceBytesPerRow:64 sourceBytesPerImage:256 sourceSize:s4
            toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)]; });
  CHECK(ERR(c, "outside the 4096-byte buffer"), "source rows past the buffer's end: Error (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 2, 0) sourceSize:s4
              toBuffer:B destinationOffset:12 destinationBytesPerRow:20 destinationBytesPerImage:80]; });
  CHECK(ERR(c, "copyFromTexture:...toBuffer:") && bufIs(B, 0x11), "texture to buffer, no V3D: Error, nothing copied (%s)", c.error.localizedDescription.UTF8String);
  c = run(q, ^(id<MTLBlitCommandEncoder> e) {
    [e copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:s4
              toBuffer:B destinationOffset:4090 destinationBytesPerRow:16 destinationBytesPerImage:64]; });
  CHECK(ERR(c, "outside the 4096-byte buffer") && bufIs(B, 0x11), "destination rows past the buffer's end: Error (%s)", c.error.localizedDescription.UTF8String);
  // recorded after an unreached wait, replayed after the signal
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  id<MTLCommandBuffer> c2 = [q commandBuffer];
  [c2 encodeWaitForEvent:ev value:1];
  id<MTLBlitCommandEncoder> e2 = [c2 blitCommandEncoder];
  CHECK(!strcmp(class_getName([(id)e2 class]), "MalumV3DRecEncoder"), "unreached wait: recording encoder");
  [e2 copyFromTexture:S sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:s4
            toTexture:D destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
  [e2 endEncoding];
  [c2 commit];
  usleep(20000);
  CHECK(c2.status == MTLCommandBufferStatusCommitted || c2.status == MTLCommandBufferStatusScheduled, "waits for the event (status %lu)", (unsigned long)c2.status);
  ev.signaledValue = 1;
  [c2 waitUntilCompleted];
  CHECK(ERR(c2, "copyFromTexture:") && texIs(D, 0, 0x44), "replayed: Error with the reason (%s)", c2.error.localizedDescription.UTF8String);
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
