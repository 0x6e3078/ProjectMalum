// Host test of what the iOS Simulator's Metal host (SimMetalHost) needs from the device, without
// V3D. Run twice by tests/metal.sh: as itself (an application) and as a copy named like
// CoreSimulator's service ("SimMetalHost (<device>: render-server)").
// - Apple GPU families 1-7 only in SimMetalHost; applications keep Common1 only.
// - A metallib tagged for another platform (as the simulator's are) reaches Metal's library loader
//   retagged as macOS in SimMetalHost (a copy, metallib_retag.h) and untouched in an application.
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
- (BOOL)allowLibrariesFromOtherPlatforms;
@end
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

  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
