// Host test of 2i: -fillBuffer:range:value: runs on V3D (kernel pectin_fill_buffer), not as a CPU
// memset. Without V3D (this Mac) it cannot run: the command buffer ends in Error with the reason
// and the buffer is untouched. A range outside the buffer is an error; an empty range does
// nothing; after an unreached wait the call is recorded and replayed. The bytes themselves are
// checked on V3D by test_mfcs test_fill_buffer.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
@interface NSObject (SPI)
- (id)newBufferWithIOSurface:(IOSurfaceRef)s;
@end
static id<MTLCommandBuffer> fill(id<MTLCommandQueue> q, id<MTLBuffer> b, NSRange r) {
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLBlitCommandEncoder> e = [c blitCommandEncoder];
  [e fillBuffer:b range:r value:0x5a];
  [e endEncoding];
  [c commit];
  [c waitUntilCompleted];
  return c;
}
static int untouched(id<MTLBuffer> b) { for (NSUInteger i = 0; i < b.length; ++i) if (((uint8_t *)b.contents)[i] != 0x11) return 0; return 1; }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth: @64, (id)kIOSurfaceHeight: @4,
      (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA') });
  id<MTLBuffer> b = [dev newBufferWithIOSurface:s];
  memset(b.contents, 0x11, b.length);
  id<MTLCommandBuffer> c = fill(q, b, NSMakeRange(3, 100));
  NSString *why = c.error.localizedDescription ?: @"";
  CHECK(c.status == MTLCommandBufferStatusError && [why containsString:@"fillBuffer:range:value:"],
        "no V3D: Error with the reason (status %lu: %s)", (unsigned long)c.status, why.UTF8String);
  CHECK(untouched(b), "no CPU memset: the buffer is untouched");
  c = fill(q, b, NSMakeRange(b.length - 2, 4));
  why = c.error.localizedDescription ?: @"";
  CHECK(c.status == MTLCommandBufferStatusError && [why containsString:@"outside"], "range past the end: Error (%s)", why.UTF8String);
  c = fill(q, b, NSMakeRange(8, 0));
  CHECK(c.status == MTLCommandBufferStatusCompleted && !c.error, "empty range: Completed (status %lu)", (unsigned long)c.status);
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  id<MTLCommandBuffer> c2 = [q commandBuffer];
  [c2 encodeWaitForEvent:ev value:1];
  id<MTLBlitCommandEncoder> e2 = [c2 blitCommandEncoder];
  CHECK(!strcmp(class_getName([(id)e2 class]), "MalumV3DRecEncoder"), "unreached wait: recording encoder");
  [e2 fillBuffer:b range:NSMakeRange(0, 16) value:1];
  [e2 endEncoding];
  [c2 commit];
  usleep(20000);
  CHECK(c2.status == MTLCommandBufferStatusCommitted || c2.status == MTLCommandBufferStatusScheduled, "waits for the event (status %lu)", (unsigned long)c2.status);
  ev.signaledValue = 1;
  [c2 waitUntilCompleted];
  why = c2.error.localizedDescription ?: @"";
  CHECK(c2.status == MTLCommandBufferStatusError && [why containsString:@"fillBuffer:range:value:"], "replayed: Error with the reason (%s)", why.UTF8String);
  CHECK(untouched(b), "the buffer is still untouched");
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
