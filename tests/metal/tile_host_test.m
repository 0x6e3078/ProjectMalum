// Host test of 2l: tile render pipelines. Their tile function (QuartzCore's tile_*, or an
// application's) runs on V3D as an mfcs kernel over the colour attachments (test_mfcs
// test_tile_kernels checks the pixels against Apple's GPU). Here, without V3D: a tile descriptor is
// refused with the reason - not turned into a render pipeline that draws nothing - the render
// encoders answer the tile API (tile size from the descriptor, -dispatchThreadsPerTile: recordable
// in a deferred command buffer), and a dispatch without a tile pipeline is an error with its reason.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#import <objc/message.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
  NSError *e = nil;
  id<MTLLibrary> qc = [apple newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"] error:&e];
  id<MTLFunction> f = [qc newFunctionWithName:@"tile_downsample_2"];
  CHECK(f != nil, "QuartzCore tile_downsample_2 (Apple's front end)");
  MTLTileRenderPipelineDescriptor *td = [MTLTileRenderPipelineDescriptor new];
  td.tileFunction = f;
  td.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
  e = nil;
  id pso = [dev newRenderPipelineStateWithTileDescriptor:td options:0 reflection:nil error:&e];
  CHECK(!pso && [e.localizedDescription containsString:@"tile render pipeline tile_downsample_2"],
        "tile pipeline without V3D: nil with the reason (%s)", e.localizedDescription.UTF8String);
  e = nil;
  pso = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(dev, NSSelectorFromString(@"newRenderPipelineStateWithTileDescriptor:error:"), td, &e);
  CHECK(!pso && e, "short form: the same (%s)", e.localizedDescription.UTF8String);
  MTLTileRenderPipelineDescriptor *none = [MTLTileRenderPipelineDescriptor new];
  e = nil;
  pso = [dev newRenderPipelineStateWithTileDescriptor:none options:0 reflection:nil error:&e];
  CHECK(!pso && [e.localizedDescription containsString:@"no tile function"], "no tile function: nil (%s)",
        e.localizedDescription.UTF8String);
  __block id got = @"unset"; __block NSError *gerr = nil;
  [dev newRenderPipelineStateWithTileDescriptor:td options:0 completionHandler:^(id p, id r, NSError *er) { (void)r; got = p; gerr = er; }];
  CHECK(got == nil && gerr, "asynchronous form: nil with the error (%s)", gerr.localizedDescription.UTF8String);
  // render encoder: the tile API
  MTLTextureDescriptor *xd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:64 height:64 mipmapped:NO];
  xd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:xd];
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.tileWidth = 16; rp.tileHeight = 16;
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  CHECK([re respondsToSelector:@selector(dispatchThreadsPerTile:)] && re.tileWidth == 16 && re.tileHeight == 16,
        "render encoder: tile size from the descriptor (%lux%lu)", (unsigned long)re.tileWidth, (unsigned long)re.tileHeight);
  const uint16_t off[2] = { 1, 2 };
  [re setTileBytes:off length:4 atIndex:9];
  [re setTileTexture:rt atIndex:0];
  [re dispatchThreadsPerTile:MTLSizeMake(8, 8, 1)];
  [re endEncoding]; [c commit]; [c waitUntilCompleted];
  CHECK(c.status == MTLCommandBufferStatusError, "no V3D: the command buffer ends in Error (%s)", c.error.localizedDescription.UTF8String);
  // deferred command buffer: the tile calls are recorded and replayed
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  c = [q commandBuffer];
  [c encodeWaitForEvent:ev value:1];
  re = [c renderCommandEncoderWithDescriptor:rp];
  CHECK([re respondsToSelector:@selector(dispatchThreadsPerTile:)] && [re respondsToSelector:@selector(setTileBytes:length:atIndex:)],
        "deferred render encoder answers the tile API (%s)", object_getClassName(re));
  [re setTileBytes:off length:4 atIndex:9];
  [re dispatchThreadsPerTile:MTLSizeMake(8, 8, 1)];
  [re endEncoding]; [c commit];
  ev.signaledValue = 1;
  [c waitUntilCompleted];
  CHECK(c.status == MTLCommandBufferStatusError && ![c.error.localizedDescription containsString:@"cannot be recorded"],
        "replayed: Error from the pass, not from recording (%s)", c.error.localizedDescription.UTF8String);
  printf("%s: %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
  return fails ? 1 : 0;
}}
