// Host check (1a2): the bundle's IOSurface texture for a 2-plane Y'CbCr surface records both planes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#import <objc/runtime.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { printf((c) ? "ok   " : "FAIL "); printf(__VA_ARGS__); printf("\n"); if (!(c)) ++fails; } while (0)
static void *ivp(id o, const char *n) { Ivar v = class_getInstanceVariable(object_getClass(o), n); return v ? (uint8_t *)(__bridge void *)o + ivar_getOffset(v) : NULL; }
@interface NSObject (SPI)
- (id)newTextureWithDescriptor:(id)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)p;
@end
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed\n"); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  struct { uint32_t fcc; NSUInteger pf; int cw, ch, full; } cs[4] = { { '420v', 500, 32, 16, 0 }, { '420f', 500, 32, 16, 1 }, { '422v', 502, 32, 32, 0 }, { '444v', 503, 64, 32, 0 } };
  for (int i = 0; i < 4; i++) {
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreate(NULL, 64, 32, cs[i].fcc, (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &pb);
    IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)cs[i].pf width:64 height:32 mipmapped:NO];
    @autoreleasepool {
      id t = [dev newTextureWithDescriptor:td iosurface:io plane:0];
      CHECK(t != nil, "%.4s: texture made (pf %lu)", (char *)&(uint32_t){CFSwapInt32HostToBig(cs[i].fcc)}, (unsigned long)cs[i].pf);
      if (!t) continue;
      uint8_t order = *(uint8_t *)ivp(t, "_rvYccOrder"), full = *(uint8_t *)ivp(t, "_rvYccFull");
      void *a = *(void **)ivp(t, "_alphaContents");
      NSUInteger ap = *(NSUInteger *)ivp(t, "_alphaPitch"), cw = *(NSUInteger *)ivp(t, "_rvCw"), ch = *(NSUInteger *)ivp(t, "_rvCh");
      NSUInteger pitch = *(NSUInteger *)ivp(t, "_pitch");
      CHECK(order == 3 && full == cs[i].full, "  2-plane Y'CbCr, %s range", full ? "full" : "video");
      CHECK(a == IOSurfaceGetBaseAddressOfPlane(io, 1) && ap == IOSurfaceGetBytesPerRowOfPlane(io, 1), "  chroma plane = surface plane 1 (pitch %lu)", (unsigned long)ap);
      CHECK(cw == (NSUInteger)cs[i].cw && ch == (NSUInteger)cs[i].ch, "  chroma %lux%lu", (unsigned long)cw, (unsigned long)ch);
      CHECK(pitch == IOSurfaceGetBytesPerRowOfPlane(io, 0) && *(void **)ivp(t, "_contents") == IOSurfaceGetBaseAddressOfPlane(io, 0), "  luma plane = plane 0 (pitch %lu)", (unsigned long)pitch);
    }
    CVPixelBufferRelease(pb);
  }
  printf(fails ? "FAILED: %d\n" : "PASSED\n", fails);
  return fails != 0; } }
