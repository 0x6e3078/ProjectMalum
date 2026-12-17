// Host test of 2z (sweep P3: applications' command buffers and encoders). In an application:
//  - a selector the plug-in does not implement fails the command buffer naming it (before, a stub
//    returned zeros and the work vanished): mesh and tessellation draws, indirect command buffers,
//    resource state / acceleration structure encoders - also through a recording (deferred) one;
//  - fences, queue barriers, debug groups, layout hints, residency, protection options and
//    dispatch types are kept or do nothing, without failing anything;
//  - setDepthTestMinBound:maxBound: sets the render draw state's depth bounds (off for [0, 1]),
//    and invalid bounds fail; setColorAttachmentMap: takes the identity and refuses others;
//    setVertexAmplificationCount: takes one view and refuses more;
//  - the device's sampleTimestamps:gpuTimestamp: reads the CLOCK_UPTIME_RAW clock into both.
// (On this Mac nothing reaches the GPU - no V3D - so only the encoders' state and errors are seen. A
// render pass cannot start here: newRE() clears that failure - the encoder's _failed, the command
// buffer's _rvErr - so what the calls after it do is seen.)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <time.h>
#include "mfcs.h"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static const char *errOf(id<MTLCommandBuffer> c) { return c.error ? c.error.localizedDescription.UTF8String : "(no error)"; }
static BOOL errHas(id<MTLCommandBuffer> c, const char *s) { return c.error && strstr(c.error.localizedDescription.UTF8String, s); }
static id<MTLRenderCommandEncoder> newRE(id<MTLCommandBuffer> c, MTLRenderPassDescriptor *rp) {
  id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:rp];
  Ivar f = class_getInstanceVariable(object_getClass(re), "_failed"), e = class_getInstanceVariable(object_getClass(c), "_rvErr");
  if (re && f) *((BOOL *)((char *)(__bridge void *)re + ivar_getOffset(f))) = NO;
  if (e) *((char *)(__bridge void *)c + ivar_getOffset(e)) = 0;
  return re;
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
  id<MTLBuffer> buf = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;

  // 1. unimplemented selectors fail the command buffer, named
  struct { const char *sel; int kind; void (^call)(id); } un[] = {
    { "drawMeshThreadgroups:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:", 2,
      ^(id e) { [e drawMeshThreadgroups:MTLSizeMake(1, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(1, 1, 1)]; } },
    { "setTessellationFactorScale:", 2, ^(id e) { [e setTessellationFactorScale:1.0f]; } },
    { "drawPatches:patchStart:patchCount:patchIndexBuffer:patchIndexBufferOffset:instanceCount:baseInstance:", 2,
      ^(id e) { [e drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0]; } },
    { "executeCommandsInBuffer:withRange:", 1, ^(id e) { [e executeCommandsInBuffer:(id)buf withRange:NSMakeRange(0, 1)]; } },
    { "sampleCountersInBuffer:atSampleIndex:withBarrier:", 1, ^(id e) { [e sampleCountersInBuffer:(id)buf atSampleIndex:0 withBarrier:YES]; } },
    { "copyIndirectCommandBuffer:sourceRange:destination:destinationIndex:", 0,
      ^(id e) { [e copyIndirectCommandBuffer:(id)buf sourceRange:NSMakeRange(0, 1) destination:(id)buf destinationIndex:0]; } },
    { "resolveCounters:inRange:destinationBuffer:destinationOffset:", 0,
      ^(id e) { [e resolveCounters:(id)buf inRange:NSMakeRange(0, 1) destinationBuffer:buf destinationOffset:0]; } },
  };
  for (size_t i = 0; i < sizeof(un) / sizeof(un[0]); i++) {
    id<MTLCommandBuffer> c = [q commandBuffer];
    id e = un[i].kind == 2 ? (id)newRE(c, rp) : un[i].kind == 1 ? (id)[c computeCommandEncoder] : (id)[c blitCommandEncoder];
    un[i].call(e);
    [e endEncoding];
    [c commit]; [c waitUntilCompleted];
    CHECK(c.status == MTLCommandBufferStatusError && errHas(c, un[i].sel), "%s -%s: %s",
          un[i].kind == 2 ? "render" : un[i].kind == 1 ? "compute" : "blit", un[i].sel, errOf(c));
  }
  {
    id<MTLCommandBuffer> c = [q commandBuffer];
    id rse = [(id)c resourceStateCommandEncoder];
    [c commit]; [c waitUntilCompleted];
    CHECK(!rse && errHas(c, "resourceStateCommandEncoder"), "command buffer -resourceStateCommandEncoder: nil, %s", errOf(c));
    c = [q commandBuffer];
    id ase = [c accelerationStructureCommandEncoder];
    [c commit]; [c waitUntilCompleted];
    CHECK(!ase && errHas(c, "accelerationStructureCommandEncoder"), "command buffer -accelerationStructureCommandEncoder: nil, %s", errOf(c));
  }
  {   // through a recording command buffer (waits for an event): fails when it runs
    id<MTLSharedEvent> ev = [dev newSharedEvent];
    id<MTLCommandBuffer> c = [q commandBuffer];
    [c encodeWaitForEvent:ev value:1];
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    const NSUInteger dt = ce.dispatchType;
    [ce executeCommandsInBuffer:(id)buf withRange:NSMakeRange(0, 1)];
    [ce endEncoding];
    [c commit];
    ev.signaledValue = 1;
    [c waitUntilCompleted];
    CHECK(dt == MTLDispatchTypeConcurrent && errHas(c, "executeCommandsInBuffer:withRange:"),
          "deferred compute encoder: dispatchType %lu, %s", (unsigned long)dt, errOf(c));
  }

  // 2. kept or nothing to do: no failure
  {
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLFence> f = [dev newFence];
    [c pushDebugGroup:@"g"]; [c popDebugGroup];
    [c useResidencySet:nil];
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(c, sel_registerName("setProtectionOptions:"), 2);
    ((void (*)(id, SEL, NSUInteger))objc_msgSend)(c, sel_registerName("setErrorOptions:"), MTLCommandBufferErrorOptionEncoderExecutionStatus);
    NSUInteger nlogs = 0;
    for (id l in c.logs) { (void)l; ++nlogs; }
    id<MTLComputeCommandEncoder> ce = [c computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
    ce.label = @"cs";
    [ce waitForFence:f]; [ce updateFence:f]; [ce useHeaps:NULL count:0]; [ce setStageInRegion:MTLRegionMake1D(0, 4)];
    [ce barrierAfterQueueStages:MTLStageDispatch beforeStages:MTLStageDispatch];
    const BOOL ceOk = ce.dispatchType == MTLDispatchTypeConcurrent && ce.device == dev && [ce.label isEqualToString:@"cs"];
    [ce endEncoding];
    id<MTLComputeCommandEncoder> cs = [c computeCommandEncoder];
    const BOOL csOk = cs.dispatchType == MTLDispatchTypeSerial;
    [cs endEncoding];
    id<MTLBlitCommandEncoder> be = [c blitCommandEncoder];
    be.label = @"blit";
    [be pushDebugGroup:@"b"]; [be insertDebugSignpost:@"s"]; [be popDebugGroup];
    [be waitForFence:f]; [be updateFence:f];
    [be optimizeContentsForGPUAccess:rt]; [be optimizeContentsForCPUAccess:rt slice:0 level:0];
    [be synchronizeTexture:rt slice:0 level:0];
    [be barrierAfterQueueStages:MTLStageBlit beforeStages:MTLStageBlit];
    const BOOL beOk = be.device == dev && [be.label isEqualToString:@"blit"];
    [be endEncoding];
    id<MTLRenderCommandEncoder> re = newRE(c, rp);
    [re barrierAfterQueueStages:MTLStageVertex beforeStages:MTLStageFragment];
    [re setColorAttachmentMap:[MTLLogicalToPhysicalColorAttachmentMap new]];
    [re setVertexAmplificationCount:1 viewMappings:NULL];
    [re endEncoding];
    [q addResidencySet:nil]; [q removeResidencySet:nil]; [q insertDebugCaptureBoundary];
    const BOOL cbOk = ((NSUInteger (*)(id, SEL))objc_msgSend)(c, sel_registerName("protectionOptions")) == 2 && c.errorOptions == MTLCommandBufferErrorOptionEncoderExecutionStatus && nlogs == 0;
    [c commit]; [c waitUntilCompleted];
    CHECK(ceOk && csOk && beOk && cbOk && !errHas(c, "not supported") && !errHas(c, "identity") && !errHas(c, "amplification"),
          "fences, barriers, debug groups, hints, residency, identity map, one view: compute %d serial %d blit %d command buffer %d; %s",
          ceOk, csOk, beOk, cbOk, errOf(c));
  }

  // 3. depth bounds, colour attachment map, vertex amplification
  {
    Class are = objc_getClass("MalumV3DAppRenderEncoder");
    Ivar iv = class_getInstanceVariable(are, "_st");
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = newRE(c, rp);
    const struct mfrp_draw_state *st = iv && re ? (const void *)((const char *)(__bridge void *)re + ivar_getOffset(iv)) : NULL;
    BOOL ok = NO;
    if (st && [re respondsToSelector:@selector(setDepthTestMinBound:maxBound:)]) {
      [re setDepthTestMinBound:0.25f maxBound:0.75f];
      const BOOL on = st->depth_bounds == 1 && st->depth_bounds_min == 0.25f && st->depth_bounds_max == 0.75f;
      [re setDepthTestMinBound:0.0f maxBound:1.0f];
      ok = on && st->depth_bounds == 0;
    }
    [re endEncoding];
    [c commit]; [c waitUntilCompleted];
    CHECK(ok && !c.error, "setDepthTestMinBound:maxBound: [0.25, 0.75] on, [0, 1] off; %s", errOf(c));
    c = [q commandBuffer];
    re = newRE(c, rp);
    if ([re respondsToSelector:@selector(setDepthTestMinBound:maxBound:)]) [re setDepthTestMinBound:0.75f maxBound:0.25f];
    [re endEncoding];
    [c commit]; [c waitUntilCompleted];
    CHECK(errHas(c, "setDepthTestMinBound"), "bounds [0.75, 0.25]: %s", errOf(c));
    c = [q commandBuffer];
    re = newRE(c, rp);
    MTLLogicalToPhysicalColorAttachmentMap *m = [MTLLogicalToPhysicalColorAttachmentMap new];
    [m setPhysicalIndex:1 forLogicalIndex:0];
    [re setColorAttachmentMap:m];
    [re endEncoding];
    [c commit]; [c waitUntilCompleted];
    CHECK(errHas(c, "setColorAttachmentMap:") && !errHas(c, "not supported on V3D"), "logical 0 -> physical 1: %s", errOf(c));
    c = [q commandBuffer];
    re = newRE(c, rp);
    MTLVertexAmplificationViewMapping vm[2] = { { 0, 0 }, { 0, 1 } };
    [re setVertexAmplificationCount:2 viewMappings:vm];
    [re endEncoding];
    [c commit]; [c waitUntilCompleted];
    CHECK(errHas(c, "setVertexAmplificationCount:2"), "two views: %s", errOf(c));
  }

  // 4. timestamps
  {
    MTLTimestamp cpu = 0, gpu = 0;
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    [dev sampleTimestamps:&cpu gpuTimestamp:&gpu];
    const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CHECK(cpu && cpu == gpu && cpu + 1000 >= t0 && cpu <= t1 + 1000, "sampleTimestamps: cpu %llu gpu %llu, uptime %llu..%llu ns",
          cpu, gpu, t0, t1);
  }
  printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails);
  return fails ? 1 : 0;
} }
