// Host test of what the iOS Simulator's Metal host (SimMetalHost) needs from the device, without
// V3D. Run twice by tests/metal.sh: as itself (an application) and as a copy named like
// CoreSimulator's service ("SimMetalHost (<device>: render-server)").
// - Apple GPU families 1-7 only in SimMetalHost; applications keep Common1 only.
// - A metallib tagged for another platform (as the simulator's are) reaches Metal's library loader
//   retagged as macOS in SimMetalHost (a copy, metallib_retag.h) and untouched in an application.
// - Shared textures: -newSharedTextureWithDescriptor: makes an IOSurface texture whose
//   -newSharedTextureHandle opens again with -newSharedTextureWithHandle: on the same memory.
// - -encodeWaitForEvent:value:timeout: defers like -encodeWaitForEvent:value: and runs the work
//   after it once the time is up.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
static uint8_t gSeen[16]; /* the header Metal's base -newLibraryWithData:error: was given */
static int gCalls;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
@interface NSObject (SPI)
- (id)newSharedTextureHandle;
- (id)newSharedTextureWithHandle:(id)h;
- (id)newSharedTextureWithDescriptor:(id)d;
- (IOSurfaceRef)ioSurface;
- (BOOL)allowLibrariesFromOtherPlatforms;
- (void)encodeWaitForEvent:(id)ev value:(uint64_t)v timeout:(uint32_t)ms;
@end
static void tcopy(id enc, id src, NSUInteger so, id dst, NSUInteger dof, NSUInteger n) {
  ((void (*)(id, SEL, id, NSUInteger, id, NSUInteger, NSUInteger))objc_msgSend)(enc, sel_registerName("rvTestCopy:from:to:at:size:"), src, so, dst, dof, n);
}
static id<MTLBuffer> mkbuf(id dev) {
  IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @4,
      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
  id<MTLBuffer> b = ((id (*)(id, SEL, IOSurfaceRef))objc_msgSend)(dev, sel_registerName("newBufferWithIOSurface:"), s);
  CFRelease(s);
  memset(b.contents, 0, b.length);
  return b;
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  const char *prog = getprogname();
  const BOOL sim = strncmp(prog, "SimMetalHost", 12) == 0;
  Class DevC = objc_getClass(MALUM_DEVICE_CLASS);
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(DevC, 0));

  /* GPU families */
  BOOL apple17 = YES;
  for (NSInteger f = MTLGPUFamilyApple1; f <= MTLGPUFamilyApple7; ++f) apple17 = apple17 && [dev supportsFamily:f] == sim;
  CHECK(apple17, "%s: Apple1-Apple7 %s", prog, sim ? "supported" : "unsupported");
  CHECK(![dev supportsFamily:MTLGPUFamilyApple8] && ![dev supportsFamily:(MTLGPUFamily)2002 /* Mac2 */] &&
        ![dev supportsFamily:(MTLGPUFamily)3002 /* Common2 */] && [dev supportsFamily:(MTLGPUFamily)3001 /* Common1 */],
        "%s: Apple8, Mac2 and Common2 unsupported, Common1 supported", prog);
  CHECK([dev allowLibrariesFromOtherPlatforms] == sim, "%s: libraries from other platforms %s", prog, sim ? "allowed" : "as set");

  /* a metallib without the macOS platform bit: one of Core Image's single-platform metallibs */
  NSString *ciDir = @"/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources";
  NSData *lib = nil;
  for (NSString *n in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:ciDir error:nil]) {
    if (![n hasSuffix:@".metallib"]) continue;
    NSData *d = [NSData dataWithContentsOfFile:[ciDir stringByAppendingPathComponent:n]];
    const uint8_t *p = d.bytes;
    if (d.length >= 16 && !memcmp(p, "MTLB", 4) && (p[5] & 0x80) && (p[11] & 0x7f) == 1 &&
        (!lib || d.length < lib.length))
      lib = d;
  }
  /* The libraries come from Metal's base device class (_MTLDevice), which needs its own -init.
   * Metal on this Mac loads such libraries either way (the refusal was seen on the Pi), so the
   * test looks at the header Metal's loader is given. */
  id ldev = (__bridge id)CFBridgingRetain(class_createInstance(DevC, 0));
  struct objc_super sup = { ldev, (Class)objc_getClass("_MTLDevice") };
  ldev = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
  Method base = class_getInstanceMethod((Class)objc_getClass("_MTLDevice"), @selector(newLibraryWithData:error:));
  IMP baseImp = base ? method_getImplementation(base) : NULL;
  uint8_t *seen = gSeen;
  if (base)
    method_setImplementation(base, imp_implementationWithBlock(^id(id self, dispatch_data_t d, NSError * __autoreleasing *err) {
      const void *p = NULL;
      size_t n = 0;
      dispatch_data_t map = dispatch_data_create_map(d, &p, &n);
      if (map && n >= 16) memcpy(gSeen, p, 16);
      ++gCalls;
      return ((id (*)(id, SEL, id, NSError * __autoreleasing *))baseImp)(self, @selector(newLibraryWithData:error:), d, err);
    }));
  if (lib && ldev && base) {
    const uint8_t *lb = lib.bytes;
    for (int v = 0; v < 3; ++v) {
      /* 0: the simulator's platform word (0x0001); 1: iOS Simulator target OS; 2: both */
      NSMutableData *m = [lib mutableCopy];
      uint8_t *hb = m.mutableBytes;
      if (v != 1) hb[5] &= 0x7f;
      if (v != 0) hb[11] = (uint8_t)((hb[11] & 0x80) | 0x07);
      uint8_t sent[16];
      memcpy(sent, hb, 16);
      dispatch_data_t dd = dispatch_data_create(m.bytes, m.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
      NSError *e = nil;
      gCalls = 0;
      memset(gSeen, 0, sizeof(gSeen));
      id<MTLLibrary> L = [ldev newLibraryWithData:dd error:&e];
      CHECK(L && L.functionNames.count > 0 && gCalls == 1, "%s: library %d loads (%s)", prog, v, e.localizedDescription.UTF8String);
      if (sim)
        CHECK(seen[5] == (lb[5] | 0x80) && (seen[11] & 0x7f) == 1 && !memcmp(seen + 6, sent + 6, 5) &&
              (v == 0 ? !memcmp(seen + 12, sent + 12, 4) : seen[14] == 0 && seen[15] == 0),
              "SimMetalHost: library %d reaches Metal retagged as macOS (platform %02x%02x, OS %02x %u.%u)", v,
              seen[4], seen[5], seen[11], seen[12] | seen[13] << 8, seen[14] | seen[15] << 8);
      else
        CHECK(!memcmp(seen, sent, 16), "application: library %d reaches Metal as it is", v);
      const void *mp = NULL;
      size_t mn = 0;
      dispatch_data_t mapped = dispatch_data_create_map(dd, &mp, &mn);
      CHECK(mapped && mn == lib.length && !memcmp(mp, sent, 16), "library %d: the caller's data is not changed", v);
    }
    NSError *e = nil;
    gCalls = 0;
    dispatch_data_t orig = dispatch_data_create(lib.bytes, lib.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    CHECK([ldev newLibraryWithData:orig error:&e] != nil && gCalls == 1 && !memcmp(seen, lb, 16),
          "%s: a macOS metallib reaches Metal as it is (%s)", prog, e.localizedDescription.UTF8String);
  } else {
    CHECK(0, "a macOS metallib in %s and Metal's base -newLibraryWithData:error:", ciDir.UTF8String);
  }
  if (base) method_setImplementation(base, baseImp);

  /* shared textures. MTLSharedTextureHandle looks the handle's device up among MTLCopyAllDevices
   * by the registry ID in the surface: the test device stands in for this Mac's GPU's ID. */
  id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
  const uint64_t rid = apple.registryID;
  class_replaceMethod(DevC, @selector(registryID), imp_implementationWithBlock(^uint64_t(id self) { (void)self; return rid; }), "Q16@0:8");
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:40 height:24 mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
  id<MTLTexture> st = [dev newSharedTextureWithDescriptor:td];
  CHECK(st && st.iosurface && st.width == 40 && st.height == 24 && st.pixelFormat == MTLPixelFormatBGRA8Unorm,
        "shared texture: 40x24 BGRA8 over an IOSurface");
  st.label = @"shared";
  id h = [(id)st newSharedTextureHandle];
  CHECK(h && [h ioSurface] == st.iosurface && [[h label] isEqual:@"shared"], "handle to the texture's surface, with its label");
  id<MTLTexture> st2 = h ? [dev newSharedTextureWithHandle:h] : nil;
  CHECK(st2 && st2 != st && st2.iosurface == st.iosurface && st2.width == 40 && st2.height == 24 &&
        st2.pixelFormat == MTLPixelFormatBGRA8Unorm && [st2.label isEqual:@"shared"],
        "texture from the handle: same surface, size, format and label");
  uint32_t px[40 * 24], got[40 * 24];
  for (int i = 0; i < 40 * 24; ++i) px[i] = 0x01020304u * (uint32_t)i;
  memset(got, 0, sizeof(got));
  [st replaceRegion:MTLRegionMake2D(0, 0, 40, 24) mipmapLevel:0 withBytes:px bytesPerRow:40 * 4];
  [st2 getBytes:got bytesPerRow:40 * 4 fromRegion:MTLRegionMake2D(0, 0, 40, 24) mipmapLevel:0];
  CHECK(!memcmp(px, got, sizeof(px)), "pixels written through one texture read back through the other");
  id h2 = st2 ? [(id)st2 newSharedTextureHandle] : nil;
  CHECK(h2 && [h2 ioSurface] == st.iosurface, "the imported texture shares again");
  IOSurfaceRef cs = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @8, (id)kIOSurfaceHeight: @8,
      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
  MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
  id<MTLTexture> ct = [dev newTextureWithDescriptor:cd iosurface:cs plane:0];
  CHECK(ct && ![(id)ct newSharedTextureHandle], "a texture on the client's own IOSurface has no handle (as on Apple's GPU)");
  CFRelease(cs);
  CHECK(![(id)[dev newTextureWithDescriptor:cd] newSharedTextureHandle], "a plain texture has no handle");
  CHECK(![dev newSharedTextureWithDescriptor:[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:32 height:32 mipmapped:YES]], "mipmapped shared texture refused (as on Apple's GPU)");
  id noHandle = nil;
  CHECK(![dev newSharedTextureWithHandle:noHandle], "no handle: nil");

  /* encodeWaitForEvent:value:timeout: */
  class_addMethod(objc_getClass("MalumV3DBlitCommandEncoder"), sel_registerName("rvTestCopy:from:to:at:size:"),
                  imp_implementationWithBlock(^(id self, id src, NSUInteger so, id dst, NSUInteger dof, NSUInteger n) {
                    (void)self; memcpy((uint8_t *)[dst contents] + dof, (const uint8_t *)[src contents] + so, n); }), "v@:@Q@QQ");
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLBuffer> V = mkbuf(dev), A = mkbuf(dev);
  for (int i = 0; i < 256; ++i) ((uint8_t *)V.contents)[i] = (uint8_t)(i / 16);
  uint8_t *a = A.contents;
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  id<MTLCommandBuffer> c0 = [q commandBuffer];
  CHECK([(id)c0 respondsToSelector:@selector(encodeWaitForEvent:value:timeout:)], "command buffer answers encodeWaitForEvent:value:timeout:");
  [(id)c0 encodeWaitForEvent:ev value:1 timeout:80];
  id<MTLBlitCommandEncoder> e0 = [c0 blitCommandEncoder];
  tcopy(e0, V, 5 * 16, A, 0, 4);
  [e0 endEncoding];
  CHECK(a[0] == 0, "unreached bounded wait: the work after it is recorded");
  const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
  [c0 commit];
  [c0 waitUntilCompleted];
  const double el = CFAbsoluteTimeGetCurrent() - t0;
  CHECK(c0.status == MTLCommandBufferStatusCompleted && a[0] == 5 && el >= 0.075 && el < 2.0,
        "timeout 80 ms, never signalled: the work ran after %.0f ms", el * 1000.0);
  id<MTLCommandBuffer> c1 = [q commandBuffer];
  [(id)c1 encodeWaitForEvent:ev value:2 timeout:5000];
  id<MTLBlitCommandEncoder> e1 = [c1 blitCommandEncoder];
  tcopy(e1, V, 6 * 16, A, 4, 4);
  [e1 endEncoding];
  [c1 commit];
  usleep(20000);
  CHECK(a[4] == 0, "timeout 5 s: nothing ran before the signal");
  const CFAbsoluteTime t1 = CFAbsoluteTimeGetCurrent();
  ev.signaledValue = 2;
  [c1 waitUntilCompleted];
  const double el1 = CFAbsoluteTimeGetCurrent() - t1;
  CHECK(a[4] == 6 && el1 < 1.0, "signal before the timeout: the work ran %.0f ms after it", el1 * 1000.0);
  id<MTLCommandBuffer> c2 = [q commandBuffer];
  [(id)c2 encodeWaitForEvent:ev value:3 timeout:0];
  id<MTLBlitCommandEncoder> e2 = [c2 blitCommandEncoder];
  tcopy(e2, V, 7 * 16, A, 8, 4);
  [e2 endEncoding];
  [c2 commit];
  usleep(150000);
  CHECK(a[8] == 0 && c2.status == MTLCommandBufferStatusCommitted, "timeout 0: waits without a limit");
  ev.signaledValue = 3;
  [c2 waitUntilCompleted];
  CHECK(a[8] == 7, "timeout 0: runs after the signal");
  id<MTLCommandBuffer> c3 = [q commandBuffer];
  [(id)c3 encodeWaitForEvent:ev value:3 timeout:10];
  id<MTLBlitCommandEncoder> e3 = [c3 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)e3 class]), "MalumV3DBlitCommandEncoder") == 0, "reached bounded wait: runs at encoding");
  [e3 endEncoding];
  [c3 commit];
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
