// Host test of deferred command buffer execution: loads the bundle's arm64 slice and
// drives MalumV3DCommandQueue / CommandBuffer / RecEncoder without V3D. The plug-in's blit commands
// run on V3D only (fillBuffer since 2i, the copies since 2k), so the order of the work is made visible
// by a blit command of the test's own, -rvTestCopy:from:to:at:size: (a CPU memcpy added to the
// encoder class: recorded and replayed like any of its methods).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
@interface NSObject (SPI)
- (id)newBufferWithIOSurface:(IOSurfaceRef)s;
@end
static id<MTLBuffer> mkbuf(id dev, IOSurfaceRef *keep) {
  IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @4,
      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
  *keep = s;
  id<MTLBuffer> b = [dev newBufferWithIOSurface:s];
  memset(b.contents, 0, b.length);
  return b;
}
static void tcopy(id enc, id src, NSUInteger so, id dst, NSUInteger dof, NSUInteger n) {
  ((void (*)(id, SEL, id, NSUInteger, id, NSUInteger, NSUInteger))objc_msgSend)(enc, sel_registerName("rvTestCopy:from:to:at:size:"), src, so, dst, dof, n);
}
static BOOL waitFor(BOOL (^cond)(void), double sec) {
  for (int i = 0; i < (int)(sec * 1000); ++i) { if (cond()) return YES; usleep(1000); }
  return cond();
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  class_addMethod(objc_getClass("MalumV3DBlitCommandEncoder"), sel_registerName("rvTestCopy:from:to:at:size:"),
                  imp_implementationWithBlock(^(id self, id src, NSUInteger so, id dst, NSUInteger dof, NSUInteger n) {
                    memcpy((uint8_t *)[dst contents] + dof, (const uint8_t *)[src contents] + so, n); }), "v@:@Q@QQ");
  Class DevC = objc_getClass(MALUM_DEVICE_CLASS);
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(DevC, 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  CHECK(q != nil, "command queue");
  IOSurfaceRef s1, s2;
  id<MTLBuffer> A = mkbuf(dev, &s1), B = mkbuf(dev, &s2);
  uint8_t *a = A.contents, *bb = B.contents;
  IOSurfaceRef s3;
  id<MTLBuffer> V = mkbuf(dev, &s3);   /* bytes v * 16 .. v * 16 + 15 hold v: the "fill" values */
  for (int i = 0; i < 256; ++i) ((uint8_t *)V.contents)[i] = (uint8_t)(i / 16);
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  id<MTLEvent> pe = [dev newEvent];
  id<MTLSharedEvent> sev = [dev newSharedEvent];
  NSMutableArray *order = [NSMutableArray array];

  // 1. a reached wait: work runs at encoding, as before
  id<MTLCommandBuffer> c0 = [q commandBuffer];
  [c0 encodeWaitForEvent:ev value:0];
  id<MTLBlitCommandEncoder> e0 = [c0 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)e0 class]), "MalumV3DBlitCommandEncoder") == 0, "reached wait: real blit encoder (%s)", class_getName([(id)e0 class]));
  tcopy(e0, V, 1 * 16, A, 0, 4);
  [e0 endEncoding];
  CHECK(a[0] == 1, "reached wait: work ran at -endEncoding");
  [c0 commit];
  CHECK(c0.status == MTLCommandBufferStatusCompleted, "reached wait: Completed at commit");

  // 2. unreached wait: recorded, runs after the CPU signals
  id<MTLCommandBuffer> c1 = [q commandBuffer];
  id<MTLBlitCommandEncoder> pre = [c1 blitCommandEncoder];
  tcopy(pre, V, 7 * 16, A, 8, 4);
  [pre endEncoding];
  CHECK(a[8] == 7, "work before the wait ran at encoding");
  [c1 encodeWaitForEvent:ev value:1];
  id<MTLBlitCommandEncoder> e1 = [c1 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)e1 class]), "MalumV3DRecEncoder") == 0, "after an unreached wait: recording encoder (%s)", class_getName([(id)e1 class]));
  CHECK([(id)e1 conformsToProtocol:@protocol(MTLBlitCommandEncoder)] && [(id)e1 respondsToSelector:@selector(copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:)], "recorder conforms/responds as a blit encoder");
  e1.label = @"rec";
  CHECK([e1.label isEqual:@"rec"] && e1.device == dev, "recorder label/device");
  tcopy(e1, V, 2 * 16, A, 0, 4);
  tcopy(e1, A, 0, B, 0, 4);
  [e1 endEncoding];
  [c1 encodeSignalEvent:sev value:3];
  __block int c1Sched = 0, c1Done = 0;
  [c1 addScheduledHandler:^(id<MTLCommandBuffer> c) { c1Sched = 1; }];
  [c1 addCompletedHandler:^(id<MTLCommandBuffer> c) { c1Done = 1; @synchronized (order) { [order addObject:@"c1"]; } }];
  CHECK(a[0] == 1, "recorded work did not run at encoding");
  [c1 commit];
  CHECK(c1.status == MTLCommandBufferStatusCommitted && a[0] == 1 && !c1Done && sev.signaledValue == 0, "committed, waiting: status Committed, nothing ran, no signal");

  // 3. a later command buffer of the queue waits its turn (also one with no work: a fence)
  id<MTLCommandBuffer> c2 = [q commandBuffer];
  id<MTLBlitCommandEncoder> e2 = [c2 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)e2 class]), "MalumV3DRecEncoder") == 0, "next command buffer of the queue records too");
  tcopy(e2, V, 3 * 16, A, 0, 2);
  [e2 endEncoding];
  [c2 addCompletedHandler:^(id<MTLCommandBuffer> c) { @synchronized (order) { [order addObject:@"c2"]; } }];
  [c2 commit];
  id<MTLCommandBuffer> c3 = [q commandBuffer];
  [c3 addCompletedHandler:^(id<MTLCommandBuffer> c) { @synchronized (order) { [order addObject:@"c3"]; } }];
  [c3 commit];
  usleep(20000);
  CHECK(a[0] == 1 && order.count == 0, "nothing ran while the wait is pending");
  // another queue is not held up
  id<MTLCommandQueue> q2 = [dev newCommandQueue];
  id<MTLCommandBuffer> o1 = [q2 commandBuffer];
  id<MTLBlitCommandEncoder> oe = [o1 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)oe class]), "MalumV3DBlitCommandEncoder") == 0, "another queue runs at once");
  tcopy(oe, V, 9 * 16, B, 16, 1); [oe endEncoding]; [o1 commit];
  CHECK(bb[16] == 9 && o1.status == MTLCommandBufferStatusCompleted, "another queue's work done");

  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC), dispatch_get_global_queue(0, 0), ^{ ev.signaledValue = 1; });
  [c3 waitUntilCompleted];
  CHECK(c1.status == MTLCommandBufferStatusCompleted && c2.status == MTLCommandBufferStatusCompleted && c3.status == MTLCommandBufferStatusCompleted, "after the signal all three completed (waitUntilCompleted on the last)");
  CHECK(c1Sched && c1Done, "c1 scheduled + completed handlers ran");
  CHECK(a[0] == 3 && a[2] == 2 && bb[0] == 2, "recorded work ran in order: fill 2, copy to B, then c2's fill 3 (a0=%u a2=%u b0=%u)", a[0], a[2], bb[0]);
  CHECK(sev.signaledValue == 3, "recorded signal sent (3)");
  CHECK([order isEqual:(@[@"c1", @"c2", @"c3"])], "completion order c1 c2 c3 (%s)", [[order componentsJoinedByString:@","] UTF8String]);
  CHECK(!c1.error, "no error");

  // 4. after the queue drained, command buffers run at encoding again
  id<MTLCommandBuffer> c4 = [q commandBuffer];
  id<MTLBlitCommandEncoder> e4 = [c4 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)e4 class]), "MalumV3DBlitCommandEncoder") == 0, "drained queue: real encoder again");
  [e4 endEncoding]; [c4 commit];

  // 5. wait after a signal in the same command buffer; shared event signalled through a listener
  id<MTLCommandBuffer> c5 = [q commandBuffer];
  [c5 encodeWaitForEvent:sev value:4];
  [c5 encodeSignalEvent:pe value:5];
  [c5 encodeWaitForEvent:pe value:5];          // satisfied by its own earlier signal (an MTLEvent)
  id<MTLBlitCommandEncoder> e5 = [c5 blitCommandEncoder];
  tcopy(e5, V, 5 * 16, B, 32, 1); [e5 endEncoding];
  [c5 commit];
  MTLSharedEventListener *L = [[MTLSharedEventListener alloc] init];
  [sev notifyListener:L atValue:3 block:^(id<MTLSharedEvent> e, uint64_t v) { e.signaledValue = 4; }];
  CHECK(waitFor(^{ return (BOOL)(c5.status == MTLCommandBufferStatusCompleted); }, 2.0), "signal-then-wait in one buffer + shared event from a listener: completed");
  CHECK(bb[32] == 5, "its work ran (b32=%u)", bb[32]);

  // 6. compute recorder: pointer arguments are copied at encoding
  id<MTLCommandBuffer> c6 = [q commandBuffer];
  [c6 encodeWaitForEvent:ev value:6];
  id<MTLComputeCommandEncoder> ce = [c6 computeCommandEncoder];
  uint32_t bytes[4] = { 1, 2, 3, 4 };
  [ce setBytes:bytes length:sizeof(bytes) atIndex:0];
  bytes[0] = 99;
  id<MTLBuffer> bufs[2] = { A, B }; NSUInteger offs[2] = { 0, 4 };
  [ce setBuffers:bufs offsets:offs withRange:NSMakeRange(1, 2)];
  [ce endEncoding];
  [c6 commit];
  ev.signaledValue = 6;
  CHECK(waitFor(^{ return (BOOL)(c6.status >= MTLCommandBufferStatusCompleted); }, 2.0) && !c6.error, "compute recorder with setBytes/setBuffers replays (status %lu)", (unsigned long)c6.status);

  // 7. render recorder: pointer arguments (viewports, bytes) recorded; a replay error is the
  //    command buffer's error. A pointer argument without a known length is not recorded.
  id<MTLCommandBuffer> c7 = [q commandBuffer];
  [c7 encodeWaitForEvent:ev value:7];
  id<MTLRenderCommandEncoder> re = [c7 renderCommandEncoderWithDescriptor:[MTLRenderPassDescriptor renderPassDescriptor]];
  CHECK(strcmp(class_getName([(id)re class]), "MalumV3DRecEncoder") == 0, "render encoder after an unreached wait records");
  CHECK([(id)re conformsToProtocol:@protocol(MTLRenderCommandEncoder)], "recorder conforms to MTLRenderCommandEncoder");
  MTLViewport vps[2] = { { 0, 0, 8, 8, 0, 1 }, { 1, 1, 2, 2, 0, 1 } };
  [re setViewports:vps count:2];
  float vb[8] = { 0 };
  [re setVertexBytes:vb length:sizeof(vb) atIndex:3];
  [re endEncoding];
  [c7 commit];
  ev.signaledValue = 7;
  CHECK(waitFor(^{ return (BOOL)(c7.status == MTLCommandBufferStatusError); }, 2.0), "render pass without attachments (replayed): status Error (%lu)", (unsigned long)c7.status);
  CHECK(c7.error && [c7.error.localizedDescription containsString:@"render pass"], "replay error reported: %s", [c7.error.localizedDescription UTF8String]);
  class_addMethod(objc_getClass("MalumV3DBlitCommandEncoder"), sel_registerName("rvTestPtr:"), imp_implementationWithBlock(^(id self, void *p) { }), "v@:^v");
  id<MTLCommandBuffer> c7b = [q commandBuffer];
  [c7b encodeWaitForEvent:ev value:8];
  id rb = [c7b blitCommandEncoder];
  int x = 0;
  ((void (*)(id, SEL, void *))objc_msgSend)(rb, sel_registerName("rvTestPtr:"), &x);
  [rb endEncoding];
  [c7b commit];
  ev.signaledValue = 8;
  CHECK(waitFor(^{ return (BOOL)(c7b.status == MTLCommandBufferStatusError); }, 2.0) &&
        [c7b.error.localizedDescription containsString:@"cannot be recorded"], "unknown pointer argument: Error \"%s\"", [c7b.error.localizedDescription UTF8String]);

  // 8. a recorded command buffer that is never committed does not hold the queue
  @autoreleasepool {
    id<MTLCommandBuffer> c8 = [q commandBuffer];
    [c8 encodeWaitForEvent:ev value:100];
    c8 = nil;
  }
  id<MTLCommandBuffer> c9 = [q commandBuffer];
  id<MTLBlitCommandEncoder> e9 = [c9 blitCommandEncoder];
  CHECK(strcmp(class_getName([(id)e9 class]), "MalumV3DBlitCommandEncoder") == 0, "dropped uncommitted recorder releases the queue");
  [e9 endEncoding]; [c9 commit];
  CFRelease(s1); CFRelease(s2);
  // 9. the plug-in's own copy needs V3D: without it, Error with the reason, nothing copied on the CPU
  id<MTLCommandBuffer> c10 = [q commandBuffer];
  id<MTLBlitCommandEncoder> e10 = [c10 blitCommandEncoder];
  const uint8_t b40 = bb[40];
  [e10 copyFromBuffer:V sourceOffset:6 * 16 toBuffer:B destinationOffset:40 size:1]; [e10 endEncoding]; [c10 commit];
  [c10 waitUntilCompleted];
  CHECK(c10.status == MTLCommandBufferStatusError && [c10.error.localizedDescription containsString:@"copyFromBuffer:"] && bb[40] == b40,
        "copyFromBuffer: runs on V3D only: Error \"%s\"", [c10.error.localizedDescription UTF8String]);
  printf(fails ? "FAILED: %d\n" : "PASSED\n", fails);
  return fails ? 1 : 0; } }
