// Host check (1c): a real CAMetalLayer on the bundle's device (alloc only, no V3D): nextDrawable gives
// a drawable whose texture is the device's IOSurface texture, -presentDrawable: + -commit present that
// real CAMetalDrawable; plus C4 descriptor refusals and G1-G8 answers for an application.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { printf((c) ? "ok   " : "FAIL "); printf(__VA_ARGS__); printf("\n"); if (!(c)) ++fails; } while (0)
static int gPresents = 0; static IMP gOrigPresent;
static void hookPresent(id self, SEL _cmd) { ++gPresents; ((void (*)(id, SEL))gOrigPresent)(self, _cmd); }
@interface NSObject (SPI)
- (BOOL)supportsFeatureSet:(NSUInteger)fs;
@end
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed\n"); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  Class TexC = objc_getClass("MalumV3DTexture"), CbC = objc_getClass("MalumV3DCommandBuffer");
  // --- C10 with a real CAMetalLayer
  Method pm = class_getInstanceMethod(objc_getClass("CAMetalDrawable"), @selector(present));
  gOrigPresent = method_setImplementation(pm, (IMP)hookPresent);
  CAMetalLayer *layer = [CAMetalLayer layer];
  layer.device = dev; layer.pixelFormat = MTLPixelFormatBGRA8Unorm; layer.drawableSize = CGSizeMake(64, 48);
  id<CAMetalDrawable> d = [layer nextDrawable];
  CHECK(d != nil, "CAMetalLayer nextDrawable on the V3D device (%s)", d ? class_getName([(id)d class]) : "nil");
  if (d) {
    id t = d.texture;
    CHECK([t isKindOfClass:TexC] && [t width] == 64 && [t height] == 48 && [t iosurface] != NULL,
          "drawable texture is the device's IOSurface texture (%s %lux%lu)", class_getName([t class]), (unsigned long)[t width], (unsigned long)[t height]);
    id cb = [CbC new];
    [(id<MTLCommandBuffer>)cb presentDrawable:d];
    CHECK(gPresents == 0, "not presented before commit");
    [(id<MTLCommandBuffer>)cb commit];
    CHECK(gPresents == 1, "presented by commit (CAMetalDrawable -present called %d time)", gPresents);
  }
  // --- C4 refusals (application)
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:YES];
  id ok2d = [dev newTextureWithDescriptor:td];
  CHECK(ok2d && [ok2d mipmapLevelCount] == 7, "2D BGRA8 with mipmaps made (%lu levels)", (unsigned long)[ok2d mipmapLevelCount]);
  td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
  id arr = [dev newTextureWithDescriptor:td];   /* 2o: made with its type (was refused before 2o) */
  CHECK(arr && [arr textureType] == MTLTextureType2DArray && [arr arrayLength] == 4, "2D array made (2o)");
  MTLTextureDescriptor *cube = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:NO];
  id cb = [dev newTextureWithDescriptor:cube];
  CHECK(cb && [cb textureType] == MTLTextureTypeCube, "cube made (2o)");
  MTLTextureDescriptor *ms = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
  ms.textureType = MTLTextureType2DMultisample; ms.sampleCount = 4;
  CHECK([dev newTextureWithDescriptor:ms] != nil, "4x multisample made (2q)");
  MTLTextureDescriptor *bc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA width:64 height:64 mipmapped:NO];
  CHECK([dev newTextureWithDescriptor:bc] == nil, "BC1 refused");
  MTLTextureDescriptor *yp = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)500 width:64 height:64 mipmapped:NO];
  CHECK([dev newTextureWithDescriptor:yp] == nil, "2-plane Y'CbCr without an IOSurface refused");
  MTLTextureDescriptor *d32 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
  CHECK([dev newTextureWithDescriptor:d32] != nil, "Depth32Float made");
  // --- G1-G8 (application answers)
  CHECK([dev supportsFamily:MTLGPUFamilyCommon1] && ![dev supportsFamily:MTLGPUFamilyCommon2] && ![dev supportsFamily:MTLGPUFamilyCommon3] &&
        ![dev supportsFamily:MTLGPUFamilyMac2] && ![dev supportsFamily:MTLGPUFamilyApple1] && ![dev supportsFamily:MTLGPUFamilyMetal3], "families: Common1 only");
  CHECK(![dev supportsFeatureSet:10000], "macOS_GPUFamily1_v1 NO");
  CHECK([dev supportsTextureSampleCount:1] && [dev supportsTextureSampleCount:4] && ![dev supportsTextureSampleCount:2], "sample counts: 1 and 4 (2q)");
  CHECK([(id<MTLDevice>)dev argumentBuffersSupport] == MTLArgumentBuffersTier1, "argument buffers Tier 1");
  CHECK(![(id<MTLDevice>)dev supports32BitFloatFiltering] && ![(id<MTLDevice>)dev supports32BitMSAA], "no 32-bit float filtering, no 32-bit MSAA");
  printf(fails ? "FAILED: %d\n" : "PASSED\n", fails);
  return fails != 0; } }
