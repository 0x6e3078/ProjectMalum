// Host check (1a2): the bundle's IOSurface texture for a 2-plane Y'CbCr surface records both planes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#import <objc/runtime.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { printf((c) ? "ok   " : "FAIL "); printf(__VA_ARGS__); printf("\n"); if (!(c)) ++fails; } while (0)
static void *ivp(id o, const char *n) { Ivar v = class_getInstanceVariable(object_getClass(o), n); return v ? (uint8_t *)(__bridge void *)o + ivar_getOffset(v) : NULL; }
static void check_plane(id t, IOSurfaceRef io, int w, int h, const char *what) {
  if (!t) { CHECK(0, "  %s: not made", what); return; }
  CHECK(*(void **)ivp(t, "_alphaContents") == IOSurfaceGetBaseAddressOfPlane(io, 1) && *(NSUInteger *)ivp(t, "_alphaPitch") == IOSurfaceGetBytesPerRowOfPlane(io, 1) &&
        *(NSUInteger *)ivp(t, "_rvCw") == (NSUInteger)w && *(NSUInteger *)ivp(t, "_rvCh") == (NSUInteger)h, "  %s: chroma plane and size are the surface's", what);
}
@interface NSObject (SPI)
- (id)newTextureWithDescriptor:(id)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)p;
- (id)initWithAcceleratorPort:(mach_port_t)p;
@end
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed\n"); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  // 'x420' is format 505, or 543 for a compute shader that reads the raw values. Only WindowServer can make a
  // texture of 505, so that one is tested when this program has its name (metal.sh runs it both ways).
  const BOOL ws = !strcmp(getprogname(), "WindowServer");
  // fails without a V3D, but the plug-in has looked at the name by then
  if (ws) CHECK([[objc_getClass(MALUM_DEVICE_CLASS) alloc] initWithAcceleratorPort:MACH_PORT_NULL] == nil, "as WindowServer");
  struct { uint32_t fcc; NSUInteger pf; int cw, ch, full; } cs[] = { { '420v', 500, 32, 16, 0 }, { '420f', 500, 32, 16, 1 }, { '422v', 502, 32, 32, 0 }, { '444v', 503, 64, 32, 0 }, { 'x420', 543, 32, 16, 0 }, { 'x420', 505, 32, 16, 0 } };
  for (size_t i = 0; i < sizeof cs / sizeof *cs; i++) {
    if (cs[i].pf == 505 && !ws) continue;
    const BOOL ten = cs[i].fcc == 'x420';
    CVPixelBufferRef pb = NULL;
    CVPixelBufferCreate(NULL, 64, 32, cs[i].fcc, (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, &pb);
    IOSurfaceRef io = pb ? CVPixelBufferGetIOSurface(pb) : NULL;
    if (!io) { CHECK(0, "pf %lu: no surface", (unsigned long)cs[i].pf); continue; }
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
      // a view of a view (one slice of a 2D array, then 2D again) has the same second plane
      id<MTLTexture> arr = [(id<MTLTexture>)t newTextureViewWithPixelFormat:(MTLPixelFormat)cs[i].pf textureType:MTLTextureType2DArray levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
      id<MTLTexture> flat = [arr newTextureViewWithPixelFormat:(MTLPixelFormat)cs[i].pf textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
      CHECK(arr && flat, "  views made");
      check_plane(arr, io, cs[i].cw, cs[i].ch, "2D array view");
      check_plane(flat, io, cs[i].cw, cs[i].ch, "2D view of it");
      // R8 (R16 for 10 bits) over the luma reads one plane; seen as the film's format again it has both
      const MTLPixelFormat one = ten ? MTLPixelFormatR16Unorm : MTLPixelFormatR8Unorm;
      id<MTLTexture> luma = [(id<MTLTexture>)t newTextureViewWithPixelFormat:one];
      CHECK(luma && !*(void **)ivp(luma, "_alphaContents"), "  a view of the luma only has no second plane");
      id<MTLTexture> back = [luma newTextureViewWithPixelFormat:(MTLPixelFormat)cs[i].pf];
      check_plane(back, io, cs[i].cw, cs[i].ch, "the film's format over the luma view");
      if (ten) { // the same over a texture that was made for the luma only
        td.pixelFormat = one;
        id<MTLTexture> y = [dev newTextureWithDescriptor:td iosurface:io plane:0];
        CHECK(y && !*(void **)ivp(y, "_alphaContents"), "  a texture of the luma only has no second plane");
        check_plane([y newTextureViewWithPixelFormat:(MTLPixelFormat)505], io, cs[i].cw, cs[i].ch, "its view as 505");
        check_plane([y newTextureViewWithPixelFormat:(MTLPixelFormat)543], io, cs[i].cw, cs[i].ch, "its view as 543");
      }
    }
    CVPixelBufferRelease(pb);
  }
  printf(fails ? "FAILED: %d\n" : "PASSED\n", fails);
  return fails != 0; } }
