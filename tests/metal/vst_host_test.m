// Host test of 2w (attributeStride: and MTLBufferLayoutStrideDynamic): the app render encoder's
// setVertexBuffer:offset:attributeStride:atIndex:, setVertexBuffers:offsets:attributeStrides:withRange:,
// setVertexBufferOffset:attributeStride:atIndex: and setVertexBytes:length:attributeStride:atIndex:
// are implemented and land in mfrp's binding (mfcs_buffer.attr_stride); the plain setters and
// MTLAttributeStrideStatic leave 0 (Apple's GPU reads every vertex at the same place then); the
// compute encoder answers the same four forms; compute pipelines with stage input attributes are
// refused with the reason. What dynamic strides draw is checked on V3D against Apple's output by
// test_mfcs test_vertex_stride (vst_capture).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include "../../drivers/v3d71/air2v3d/runtime/mfcs.h"
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static void *ivar_ptr(id o, const char *name) {
  Ivar iv = class_getInstanceVariable(object_getClass(o), name);
  return iv ? (uint8_t *)(__bridge void *)o + ivar_getOffset(iv) : NULL;
}
static BOOL has(id o, SEL s) { return o && class_getInstanceMethod(object_getClass(o), s) != NULL; }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  id<MTLBuffer> b0 = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
  id<MTLBuffer> b1 = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  struct mfrp_draw_state *st = re ? (struct mfrp_draw_state *)ivar_ptr(re, "_st") : NULL;
  CHECK(st != NULL, "app render encoder (%s) with its mfrp draw state", re ? class_getName(object_getClass(re)) : "nil");
  const SEL s1 = @selector(setVertexBuffer:offset:attributeStride:atIndex:);
  const SEL s2 = @selector(setVertexBuffers:offsets:attributeStrides:withRange:);
  const SEL s3 = @selector(setVertexBufferOffset:attributeStride:atIndex:);
  const SEL s4 = @selector(setVertexBytes:length:attributeStride:atIndex:);
  const BOOL all = has(re, s1) && has(re, s2) && has(re, s3) && has(re, s4);
  CHECK(all, "render encoder implements the four setVertex...attributeStride: forms");
  if (st && all) {
    [re setVertexBuffer:b0 offset:16 attributeStride:40 atIndex:2];
    /* (on this Mac buffers have no V3D memory: the binding itself fails and only the stride is kept) */
    CHECK(st->vs.buffers[2].attr_stride == 40, "setVertexBuffer:offset:attributeStride:40 -> stride %u", st->vs.buffers[2].attr_stride);
    [re setVertexBufferOffset:32 attributeStride:24 atIndex:2];
    CHECK(st->vs.buffers[2].attr_stride == 24, "setVertexBufferOffset:attributeStride:24 -> stride %u", st->vs.buffers[2].attr_stride);
    [re setVertexBufferOffset:48 atIndex:2];
    CHECK(st->vs.buffers[2].attr_stride == 0, "plain setVertexBufferOffset: leaves no stride (0)");
    [re setVertexBuffer:b0 offset:0 attributeStride:40 atIndex:3];
    [re setVertexBuffer:b0 offset:0 atIndex:3];
    CHECK(st->vs.buffers[3].attr_stride == 0, "plain setVertexBuffer:offset:atIndex: leaves no stride (0)");
    [re setVertexBuffer:b0 offset:0 attributeStride:MTLAttributeStrideStatic atIndex:4];
    [re setVertexBytes:"abcd" length:4 attributeStride:16 atIndex:4];
    [re setVertexBytes:"abcd" length:4 attributeStride:MTLAttributeStrideStatic atIndex:4];
    CHECK(st->vs.buffers[4].bytes_len == 4 && st->vs.buffers[4].attr_stride == 0, "MTLAttributeStrideStatic is no stride (0)");
    __unsafe_unretained id bs[2] = { b0, b1 };
    const NSUInteger offs[2] = { 8, 64 }, strides[2] = { 12, 96 };
    [re setVertexBuffers:bs offsets:offs attributeStrides:strides withRange:NSMakeRange(5, 2)];
    CHECK(st->vs.buffers[5].attr_stride == 12 && st->vs.buffers[6].attr_stride == 96,
          "setVertexBuffers:offsets:attributeStrides:withRange: lands at its indices");
    const uint8_t bytes[96] = { 1, 2, 3 };
    [re setVertexBytes:bytes length:sizeof(bytes) attributeStride:32 atIndex:7];
    CHECK(st->vs.buffers[7].bytes && st->vs.buffers[7].bytes_len == 96 && st->vs.buffers[7].attr_stride == 32 &&
          ((const uint8_t *)st->vs.buffers[7].bytes)[2] == 3, "setVertexBytes:length:attributeStride: copies the bytes, stride 32");
  }
  [re endEncoding];
  id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
  CHECK(has(ce, @selector(setBuffer:offset:attributeStride:atIndex:)) && has(ce, @selector(setBuffers:offsets:attributeStrides:withRange:)) &&
        has(ce, @selector(setBufferOffset:attributeStride:atIndex:)) && has(ce, @selector(setBytes:length:attributeStride:atIndex:)),
        "compute encoder implements the four ...attributeStride: forms");
  if (has(ce, @selector(setBuffer:offset:attributeStride:atIndex:))) {
    [ce setBuffer:b1 offset:128 attributeStride:16 atIndex:1];
    void **bound = ivar_ptr(ce, "_boundBufs");
    NSUInteger *bo = ivar_ptr(ce, "_boundOffs");
    CHECK(bound && bo && bound[1] == (__bridge void *)b1 && bo[1] == 128, "compute setBuffer:offset:attributeStride: binds the buffer at its offset");
  }
  [ce endEncoding];
  // compute pipelines: stage input attributes refused with the reason
  MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
  cd.stageInputDescriptor = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
  cd.stageInputDescriptor.attributes[0].format = MTLAttributeFormatFloat4;
  cd.stageInputDescriptor.attributes[0].bufferIndex = 0;
  cd.stageInputDescriptor.layouts[0].stride = 16;
  NSError *e = nil;
  id cps = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:NULL error:&e];
  CHECK(!cps && e && strstr(e.localizedDescription.UTF8String, "stageInputDescriptor"),
        "a compute pipeline with stage input attributes is refused: %s", e ? e.localizedDescription.UTF8String : "(no error)");
  printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails);
  return fails ? 1 : 0;
} }
