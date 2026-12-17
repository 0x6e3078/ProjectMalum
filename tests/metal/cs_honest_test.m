// Host test of 2h (application process, no V3D): a compute kernel with no V3D implementation
// is never faked. Before 2h a built-in-library function of any name made a pipeline, and its
// dispatch copied the first non-empty texture into the next one (or ran a placeholder shader)
// and completed. Now: no pipeline for a name the built-in library has no kernel for (nil +
// error), and a self-test kernel that cannot run here fails its command buffer with the reason;
// the output texture is left untouched.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static id<MTLTexture> tex(id dev, uint8_t v) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
  id<MTLTexture> t = [dev newTextureWithDescriptor:d];
  uint8_t px[16 * 16 * 4]; memset(px, v, sizeof px);
  [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
  return t;
}
static int texEq(id<MTLTexture> t, uint8_t v) {
  uint8_t px[16 * 16 * 4]; [t getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
  for (unsigned i = 0; i < sizeof px; ++i) if (px[i] != v) return 0;
  return 1;
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id lib = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DLibrary"), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  // 1. a name the built-in library has no kernel for
  id fn = [lib newFunctionWithName:@"gaussian_blur_kernel"];
  NSError *e = nil;
  id pso = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(dev, @selector(newComputePipelineStateWithFunction:error:), fn, &e);
  if (pso) {
    id<MTLTexture> src = tex(dev, 0x80), dst = tex(dev, 0x00);
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
    [ce setComputePipelineState:pso]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
    [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [ce endEncoding]; [c commit]; [c waitUntilCompleted];
    printf("     (pipeline made; dispatch: status %lu, output %s)\n", (unsigned long)c.status,
           texEq(dst, 0x80) ? "= a copy of the input (faked)" : texEq(dst, 0) ? "untouched" : "changed");
  }
  CHECK(!pso && e && [e.localizedDescription containsString:@"no V3D kernel"],
        "unknown built-in function: no pipeline, error \"%s\"", e ? e.localizedDescription.UTF8String : "-");
  // 2. a self-test kernel without V3D: the command buffer fails, the output is untouched
  id fs = [lib newFunctionWithName:@"cs_fill_u32"];
  e = nil;
  id ps2 = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(dev, @selector(newComputePipelineStateWithFunction:error:), fs, &e);
  CHECK(ps2 != nil, "self-test kernel cs_fill_u32: pipeline made");
  id<MTLTexture> src = tex(dev, 0x80), dst = tex(dev, 0x00);
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
  [ce setComputePipelineState:ps2]; [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
  [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
  [ce endEncoding]; [c commit]; [c waitUntilCompleted];
  NSString *why = c.error.localizedDescription ?: @"";
  CHECK(c.status == MTLCommandBufferStatusError && [why containsString:@"no V3D implementation"],
        "no V3D: command buffer Error (status %lu: %s)", (unsigned long)c.status, why.UTF8String);
  CHECK(texEq(dst, 0), "output texture untouched (no input copied into it)");
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
