// Host test of 2x (parallel render command encoders): -parallelRenderCommandEncoderWithDescriptor:
// hands out an encoder whose sub-encoders (made from any thread) are replayed at -endEncoding on one
// app render encoder of the pass, in the order they were made (not the order they were encoded),
// each from a new encoder's draw state (rvResetDrawState between them), the parallel encoder's own
// store actions last; also when the command buffer records (deferred execution: the replay waits
// for the event). A sub-encoder not ended, and a selector the parallel encoder does not have, end
// the command buffer with the reason. The app render encoder's methods are wrapped to log the replay.
// (On this Mac the pass itself cannot start - no V3D - so the calls are seen, not drawn.)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static NSMutableString *gLog;
static IMP oBytes, oReset, oStore, oEnd;
static void hBytes(id s, SEL c, const void *p, NSUInteger n, NSUInteger i) {
  @synchronized (gLog) { [gLog appendFormat:@"%c", n ? ((const char *)p)[0] : '?']; }
  ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))oBytes)(s, c, p, n, i);
}
static void hReset(id s, SEL c) { @synchronized (gLog) { [gLog appendString:@"R"]; } ((void (*)(id, SEL))oReset)(s, c); }
static void hStore(id s, SEL c, NSUInteger a, NSUInteger i) {
  @synchronized (gLog) { [gLog appendString:@"S"]; }
  ((void (*)(id, SEL, NSUInteger, NSUInteger))oStore)(s, c, a, i);
}
static void hEnd(id s, SEL c) { @synchronized (gLog) { [gLog appendString:@"E"]; } ((void (*)(id, SEL))oEnd)(s, c); }
static IMP wrap(Class k, SEL s, IMP h) { Method m = class_getInstanceMethod(k, s); return m ? method_setImplementation(m, h) : NULL; }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  gLog = [NSMutableString string];
  Class are = objc_getClass("MalumV3DAppRenderEncoder");
  oBytes = wrap(are, @selector(setVertexBytes:length:atIndex:), (IMP)hBytes);
  oReset = wrap(are, @selector(rvResetDrawState), (IMP)hReset);
  oStore = wrap(are, @selector(setColorStoreAction:atIndex:), (IMP)hStore);
  oEnd = wrap(are, @selector(endEncoding), (IMP)hEnd);
  CHECK(are && oBytes && oStore && oEnd, "app render encoder methods wrapped (rvResetDrawState %s)", oReset ? "present" : "absent");
  id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id<MTLCommandQueue> q = [dev newCommandQueue];
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;

  // 1. three sub-encoders made 0, 1, 2; encoded from three threads in the order 2, 0, 1
  id<MTLCommandBuffer> c = [q commandBuffer];
  id<MTLParallelRenderCommandEncoder> p = [c parallelRenderCommandEncoderWithDescriptor:rp];
  CHECK(p && [p conformsToProtocol:@protocol(MTLParallelRenderCommandEncoder)], "parallelRenderCommandEncoderWithDescriptor: -> %s",
        p ? class_getName(object_getClass(p)) : "nil");
  if (p) {
    NSMutableArray *sub = [NSMutableArray array];
    for (int i = 0; i < 3; i++) { id e = [p renderCommandEncoder]; [sub addObject:e ? e : [NSNull null]]; }
    CHECK(![sub containsObject:[NSNull null]] && [sub[0] conformsToProtocol:@protocol(MTLRenderCommandEncoder)] && sub[0] != sub[1],
          "three sub-encoders, render command encoders");
    dispatch_group_t g = dispatch_group_create();
    const int order[3] = { 2, 0, 1 };
    for (int k = 0; k < 3; k++) {
      const int i = order[k];
      dispatch_group_async(g, dispatch_get_global_queue(0, 0), ^{
        char b = (char)('0' + i);
        id<MTLRenderCommandEncoder> e = sub[i];
        [e setVertexBytes:&b length:1 atIndex:0];
        [e setVertexBytes:&b length:1 atIndex:1];
        [e endEncoding];
      });
      dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    }
    [p setColorStoreAction:MTLStoreActionStore atIndex:0];
    [p endEncoding];
    [c commit]; [c waitUntilCompleted];
    printf("     replay: %s; command buffer: %s\n", gLog.UTF8String, c.error ? c.error.localizedDescription.UTF8String : "no error");
    CHECK([gLog isEqualToString:@"00R11R22SE"], "replayed in creation order with a fresh draw state per sub-encoder, store action last: %s",
          gLog.UTF8String);
  }

  // 2. a sub-encoder not ended
  [gLog setString:@""];
  c = [q commandBuffer];
  p = [c parallelRenderCommandEncoderWithDescriptor:rp];
  id<MTLRenderCommandEncoder> s0 = [p renderCommandEncoder], s1 = [p renderCommandEncoder];
  [s0 endEncoding]; (void)s1;
  [p endEncoding];
  [c commit]; [c waitUntilCompleted];
  CHECK(p && c.error && strstr(c.error.localizedDescription.UTF8String, "sub-encoder 1 was not ended") && gLog.length == 0,
        "a sub-encoder not ended fails the command buffer, nothing replayed: %s", c.error ? c.error.localizedDescription.UTF8String : "(no error)");

  // 3. a selector the parallel encoder does not have
  c = [q commandBuffer];
  p = [c parallelRenderCommandEncoderWithDescriptor:rp];
  ((void (*)(id, SEL, NSUInteger))objc_msgSend)(p, @selector(setCullMode:), 1);
  [p endEncoding];
  [c commit]; [c waitUntilCompleted];
  CHECK(p && c.error && strstr(c.error.localizedDescription.UTF8String, "setCullMode:"),
        "an unknown selector fails the command buffer naming it: %s", c.error ? c.error.localizedDescription.UTF8String : "(no error)");

  // 4. deferred: the pass is replayed once the event gets there
  [gLog setString:@""];
  id<MTLSharedEvent> ev = [dev newSharedEvent];
  c = [q commandBuffer];
  [c encodeWaitForEvent:ev value:1];
  p = [c parallelRenderCommandEncoderWithDescriptor:rp];
  id<MTLRenderCommandEncoder> d0 = [p renderCommandEncoder], d1 = [p renderCommandEncoder];
  char a = 'a', b = 'b';
  [d0 setVertexBytes:&a length:1 atIndex:0]; [d0 endEncoding];
  [d1 setVertexBytes:&b length:1 atIndex:0]; [d1 endEncoding];
  [p endEncoding];
  [c commit];
  usleep(100000);
  NSString *before = [gLog copy];
  ev.signaledValue = 1;
  [c waitUntilCompleted];
  CHECK(p && before.length == 0 && [gLog isEqualToString:@"aRbE"], "deferred: nothing before the event (\"%s\"), then %s",
        before.UTF8String, gLog.UTF8String);
  printf(fails ? "FAILED: %d failure(s)\n" : "PASSED: %d failure(s)\n", fails);
  return fails ? 1 : 0;
} }
