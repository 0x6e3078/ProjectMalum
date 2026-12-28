// Host test: a texture smaller than its IOSurface has the size that was asked for, with the surface's rows. Run as itself
// (an application) and from a copy named WindowServer. "off" as second argument: the word surfacesize is in malum_off.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include "../../drivers/v3d71/metal/surface_size.h"
static int fails = 0;
#define CHECK(c, ...) do { BOOL passed = !!(c); printf(passed ? "ok   " : "FAIL "); printf(__VA_ARGS__); printf("\n"); if (!passed) ++fails; } while (0)
static NSUInteger iv(id o, const char *n) {
  Ivar v = class_getInstanceVariable(object_getClass(o), n);
  return v ? *(NSUInteger *)((uint8_t *)(__bridge void *)o + ivar_getOffset(v)) : 0;
}
@interface NSObject (SPI)
- (id)initWithAcceleratorPort:(mach_port_t)p;
- (id)newTextureWithDescriptor:(id)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)p;
@end
enum { W = 64, H = 48, STRIDE = 512 }; // rows padded beyond the surface's width
static uint32_t at(int x, int y) { return 0xff000000u | (uint32_t)(y << 8 | x); }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed\n"); return 2; }
  const BOOL server = !strcmp(getprogname(), "WindowServer"), off = argc > 2 && !strcmp(argv[2], "off");
  Class V = objc_getClass(MALUM_DEVICE_CLASS);
  CHECK([[V alloc] initWithAcceleratorPort:MACH_PORT_NULL] == nil, "%s: no V3D here", getprogname());
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(V, 0));
  IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{
    (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfaceBytesPerElement: @4,
    (id)kIOSurfaceBytesPerRow: @(STRIDE), (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
  IOSurfaceLock(io, 0, NULL);
  uint8_t *base = IOSurfaceGetBaseAddress(io);
  for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) ((uint32_t *)(base + y * STRIDE))[x] = at(x, y);
  IOSurfaceUnlock(io, 0, NULL);
  const struct { const char *name; NSUInteger w, h; } cases[] = {
    {"same size", W, H}, {"smaller width", 60, H}, {"smaller height", W, 44}, {"smaller both", 60, 44}, {"one pixel", 1, 1} };
  for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) @autoreleasepool {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:cases[i].w height:cases[i].h mipmapped:NO];
    id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:io plane:0];
    const NSUInteger w = server && off ? W : cases[i].w, h = server && off ? H : cases[i].h;
    CHECK(t && t.width == w && t.height == h, "%s: %lux%lu", cases[i].name, (unsigned long)t.width, (unsigned long)t.height);
    if (!t) continue;
    CHECK(iv(t, "_pitch") == STRIDE, "  rows %lu bytes apart, as in the surface", iv(t, "_pitch"));
    CHECK(iv(t, "_contents") == (NSUInteger)base, "  the surface's own memory");
    uint32_t *px = calloc(W * H, 4);
    [t getBytes:px bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    NSUInteger bad = 0;
    for (NSUInteger y = 0; y < h; y++) for (NSUInteger x = 0; x < w; x++) bad += px[y * w + x] != at((int)x, (int)y);
    CHECK(!bad, "  every pixel from its place in the surface (%lu wrong)", (unsigned long)bad);
    // a write to the last row lands in the surface's last asked row
    const uint32_t mark = 0xff123456u;
    [t replaceRegion:MTLRegionMake2D(w - 1, h - 1, 1, 1) mipmapLevel:0 withBytes:&mark bytesPerRow:4];
    uint32_t *last = (uint32_t *)(base + (h - 1) * STRIDE) + (w - 1);
    CHECK(*last == mark, "  a write to the last pixel lands at its place");
    *last = at((int)w - 1, (int)h - 1);
    free(px);
  }
  CFRelease(io);

  static struct malum_size_pair seen[MALUM_SIZE_PAIRS];
  unsigned n = 0;
  struct malum_size_pair p = {60, 44, 64, 64, 1};
  CHECK(malum_size_smaller(&p) && malum_size_first(seen, &n, &p) && !malum_size_first(seen, &n, &p), "a pair is logged once");
  p.used = 0;
  CHECK(malum_size_first(seen, &n, &p), "and once more with the switch the other way");
  CHECK(!malum_size_smaller(&(struct malum_size_pair){64, 64, 64, 64, 0}) && !malum_size_smaller(&(struct malum_size_pair){0, 0, 64, 64, 0}) &&
        !malum_size_smaller(&(struct malum_size_pair){65, 10, 64, 64, 0}), "same size, no size and larger are not smaller");
  unsigned logged = n;
  for (uint32_t i = 1; i < 1000; i++) { p.asked_w = i; p.surface_w = 1000; logged += malum_size_first(seen, &n, &p); }
  CHECK(n == MALUM_SIZE_PAIRS && logged == n, "at most %u pairs", n);
  printf(fails ? "FAILED: %d\n" : "PASSED\n", fails);
  return fails != 0; } }
