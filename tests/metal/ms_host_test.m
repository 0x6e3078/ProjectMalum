// Host test of 2q (4x multisampling): 4x textures are made (type 2DMultisample, sample count 4,
// the samples as V3D's tile buffer stores them: rows of 2 x width pixels, 2 x height rows), other
// sample counts, multisample arrays, mipmapped and 32-bit float 4x textures are refused; the default
// sample positions are this Mac's GPU's; CPU access and copies Metal has no such thing for are
// refused; 4x-to-4x copies are kept; render passes with resolve textures are checked as Metal checks
// them (the reasons end the command buffer); setColorStoreAction:atIndex: is answered, also when
// recorded. What 4x passes, resolves, sample masks, sample shading and texture2d_ms reads produce is
// checked on V3D against Apple's output by test_mfcs test_msaa.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static NSUInteger ivar_nsu(id o, const char *cls, const char *name) {
  return *(NSUInteger *)((uint8_t *)(__bridge void *)o + ivar_getOffset(class_getInstanceVariable(objc_getClass(cls), name)));
}
static MTLTextureDescriptor *msd(MTLPixelFormat pf, NSUInteger w, NSUInteger h, NSUInteger sc) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
  d.textureType = MTLTextureType2DMultisample; d.sampleCount = sc;
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = MTLStorageModePrivate;
  return d;
}
static NSString *pass_error(id<MTLCommandQueue> q, MTLRenderPassDescriptor *rp, NSUInteger setStore) {
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  if (setStore != NSNotFound) [re setColorStoreAction:(MTLStoreAction)setStore atIndex:0];
  [re endEncoding]; [c commit]; [c waitUntilCompleted];
  return c.error.localizedDescription ? c.error.localizedDescription : @"(no error)";
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLDevice> apple = MTLCreateSystemDefaultDevice();
  CHECK([dev supportsTextureSampleCount:1] && [dev supportsTextureSampleCount:4] && ![dev supportsTextureSampleCount:2] &&
        ![dev supportsTextureSampleCount:8], "sample counts 1 and 4");
  CHECK(![dev supports32BitMSAA] && ![dev areProgrammableSamplePositionsSupported], "no 32-bit float MSAA, fixed sample positions");
  MTLSamplePosition mine[4], his[4];
  memset(mine, 0, sizeof(mine)); memset(his, 0, sizeof(his));
  [dev getDefaultSamplePositions:mine count:4];
  [apple getDefaultSamplePositions:his count:4];
  CHECK(!memcmp(mine, his, sizeof(mine)), "4x sample positions as this Mac's GPU's: (%g,%g) (%g,%g) (%g,%g) (%g,%g)",
        mine[0].x, mine[0].y, mine[1].x, mine[1].y, mine[2].x, mine[2].y, mine[3].x, mine[3].y);
  // 4x textures
  id<MTLTexture> ms = [dev newTextureWithDescriptor:msd(MTLPixelFormatBGRA8Unorm, 70, 48, 4)];
  const NSUInteger pitch = ms ? ivar_nsu(ms, "MalumV3DTexture", "_pitch") : 0, len = ms ? ivar_nsu(ms, "MalumV3DTexture", "_bytesLen") : 0;
  CHECK(ms && ms.textureType == MTLTextureType2DMultisample && ms.sampleCount == 4 && ms.width == 70 && ms.height == 48 &&
        ms.mipmapLevelCount == 1 && pitch >= 2 * 70 * 4 && pitch % 64 == 0 && len >= pitch * 96,
        "4x BGRA8 70x48: type %lu, %lu samples, rows of %lu bytes, %lu bytes (the samples as V3D stores them: 140x96)",
        (unsigned long)ms.textureType, (unsigned long)ms.sampleCount, (unsigned long)pitch, (unsigned long)len);
  id<MTLTexture> ms16 = [dev newTextureWithDescriptor:msd(MTLPixelFormatRGBA16Float, 33, 17, 4)];
  CHECK(ms16 && ms16.sampleCount == 4, "4x RGBA16Float made");
  id<MTLTexture> msd32 = [dev newTextureWithDescriptor:msd(MTLPixelFormatDepth32Float, 70, 48, 4)];
  CHECK(msd32 && msd32.sampleCount == 4, "4x Depth32Float made");
  CHECK(![dev newTextureWithDescriptor:msd(MTLPixelFormatBGRA8Unorm, 8, 8, 2)], "2 samples refused");
  CHECK(![dev newTextureWithDescriptor:msd(MTLPixelFormatBGRA8Unorm, 8, 8, 8)], "8 samples refused");
  CHECK(![dev newTextureWithDescriptor:msd(MTLPixelFormatRGBA32Float, 8, 8, 4)], "4x RGBA32Float refused (supports32BitMSAA NO)");
  MTLTextureDescriptor *d = msd(MTLPixelFormatBGRA8Unorm, 8, 8, 4);
  d.textureType = MTLTextureType2DMultisampleArray; d.arrayLength = 2;
  CHECK(![dev newTextureWithDescriptor:d], "a multisample array refused");
  d = msd(MTLPixelFormatBGRA8Unorm, 8, 8, 4); d.mipmapLevelCount = 2;
  CHECK(![dev newTextureWithDescriptor:d], "a mipmapped 4x texture refused");
  d = msd(MTLPixelFormatBGRA8Unorm, 8, 8, 4); d.textureType = MTLTextureType2D;
  CHECK(![dev newTextureWithDescriptor:d], "a 2D texture with 4 samples refused");
  id<MTLTexture> v = [ms newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB];
  CHECK(v && v.textureType == MTLTextureType2DMultisample && v.sampleCount == 4, "a format view of a 4x texture is 4x");
  CHECK(![ms newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)],
        "a 2D view of a 4x texture refused");
  uint8_t px[16] = { 1, 2, 3, 4 };
  [ms replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:px bytesPerRow:4];
  [ms getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
  CHECK(px[0] == 1, "CPU access to a 4x texture: nothing copied (Metal has none)");
  // render passes
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:70 height:48 mipmapped:NO];
  rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> res = [dev newTextureWithDescriptor:rd];
  rd.pixelFormat = MTLPixelFormatRGBA8Unorm;
  id<MTLTexture> resOther = [dev newTextureWithDescriptor:rd];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].resolveTexture = res; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
  NSString *er = pass_error(q, rp, NSNotFound);
  CHECK([er containsString:@"V3D back end unavailable"], "a 4x pass with a resolve texture passes Metal's checks (%s)", er.UTF8String);
  rp.colorAttachments[0].resolveTexture = resOther;
  er = pass_error(q, rp, NSNotFound);
  CHECK([er containsString:@"another pixel format"], "a resolve texture of another format: %s", er.UTF8String);
  rp.colorAttachments[0].resolveTexture = nil;
  er = pass_error(q, rp, NSNotFound);
  CHECK([er containsString:@"without a resolve texture"], "a resolve without a resolve texture: %s", er.UTF8String);
  rp.colorAttachments[0].texture = res; rp.colorAttachments[0].resolveTexture = res;
  er = pass_error(q, rp, NSNotFound);
  CHECK([er containsString:@"single-sampled"], "a resolve of a single-sampled attachment: %s", er.UTF8String);
  rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = res;
  rp.depthAttachment.texture = [dev newTextureWithDescriptor:[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:70 height:48 mipmapped:NO]];
  rp.depthAttachment.storeAction = MTLStoreActionDontCare;
  er = pass_error(q, rp, NSNotFound);
  CHECK([er containsString:@"different sample counts"], "a 4x colour and a 1x depth attachment: %s", er.UTF8String);
  rp.depthAttachment.texture = msd32; rp.depthAttachment.resolveTexture = rp.depthAttachment.texture;
  rp.depthAttachment.resolveTexture = [dev newTextureWithDescriptor:[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:70 height:48 mipmapped:NO]];
  rp.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
  er = pass_error(q, rp, NSNotFound);
  CHECK([er containsString:@"depth/stencil multisample resolve"], "a depth resolve: %s", er.UTF8String);
  rp.depthAttachment.resolveTexture = nil; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
  er = pass_error(q, rp, MTLStoreActionStoreAndMultisampleResolve);
  CHECK([er containsString:@"V3D back end unavailable"], "4x colour + 4x transient depth, store action set later: %s", er.UTF8String);
  // recorded (deferred) command buffer: setColorStoreAction:atIndex: is replayed
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  id<MTLCommandBuffer> c = [q commandBuffer];
  [c encodeWaitForEvent:ev value:1];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  CHECK([re respondsToSelector:@selector(setColorStoreAction:atIndex:)], "deferred render encoder answers setColorStoreAction:atIndex: (%s)",
        object_getClassName(re));
  [re setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
  [re endEncoding]; [c commit];
  ev.signaledValue = 1;
  [c waitUntilCompleted];
  CHECK(c.status == MTLCommandBufferStatusError && ![c.error.localizedDescription containsString:@"cannot be recorded"],
        "replayed: Error from the pass, not from recording (%s)", c.error.localizedDescription.UTF8String);
  // copies
  c = [q commandBuffer];
  id<MTLBlitCommandEncoder> be = [c blitCommandEncoder];
  [be copyFromTexture:ms sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
            toTexture:res destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
  [be endEncoding]; [c commit]; [c waitUntilCompleted];
  CHECK([c.error.localizedDescription containsString:@"same sample count"], "a copy from a 4x to a 1x texture: %s",
        c.error.localizedDescription.UTF8String);
  id<MTLBuffer> b = [dev newBufferWithLength:4096 options:0];
  c = [q commandBuffer];
  be = [c blitCommandEncoder];
  [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:4096 sourceSize:MTLSizeMake(8, 8, 1)
           toTexture:ms destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
  [be endEncoding]; [c commit]; [c waitUntilCompleted];
  CHECK([c.error.localizedDescription containsString:@"Metal has none"], "a copy from a buffer to a 4x texture: %s",
        c.error.localizedDescription.UTF8String);
  printf("%s: %d failure(s)\n", fails ? "FAILED" : "PASSED", fails);
  return fails ? 1 : 0;
}}
