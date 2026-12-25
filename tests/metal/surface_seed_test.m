// Host test: an application's write to an IOSurface moves the surface's seed, a read does not. Other processes, such as
// WindowServer, take a surface's pixels again only after its seed moved. Both for a texture on the surface and for one
// on a buffer over it. The accelerator is the stand-in of webgl_host_test.m; what a kernel writes is checked where the
// device can compile one. "control" as second argument runs the same on this Mac's own device: an M1 with macOS 27
// passes, and moves the seed once for each write.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const BOOL ok_ = (c);                                                                                \
        printf(ok_ ? "ok   " : "FAIL ");                                                                     \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        if (!ok_) ++fails;                                                                                   \
    } while (0)
extern mach_port_t gWebGLHostAccelerator;
@protocol SurfaceBuffer
- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface;
@end

enum { SIDE = 64, ROW = SIDE * 4 };

static void uses(id<MTLDevice> device, BOOL buffer) {
    const char *what = buffer ? "a texture on a buffer over the surface" : "a texture on the surface";
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef) @{
        (id)kIOSurfaceWidth : @(SIDE),
        (id)kIOSurfaceHeight : @(SIDE),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @(ROW),
        (id)kIOSurfacePixelFormat : @((unsigned)'BGRA')
    });
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:SIDE
                                                          height:SIDE
                                                       mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLTexture> other = [device newTextureWithDescriptor:d], t;
    id<MTLBuffer> pixels = [device newBufferWithLength:SIDE * ROW options:MTLResourceStorageModeShared];
    if (buffer) {
        id<MTLBuffer> over = [(id<SurfaceBuffer>)device newBufferWithIOSurface:s];
        d.storageMode = over.storageMode;
        t = [over newTextureWithDescriptor:d offset:0 bytesPerRow:ROW];
    } else {
        t = [device newTextureWithDescriptor:d iosurface:s plane:0];
    }
    CHECK(s && other && pixels && t, "%s", what);
    if (!t) return;

    id<MTLCommandQueue> queue = [device newCommandQueue];
    __block uint32_t seed = IOSurfaceGetSeed(s);
    void (^moved)(BOOL, const char *) = ^(BOOL want, const char *use) {
      const uint32_t now = IOSurfaceGetSeed(s);
      CHECK((now != seed) == want, "  %s: the seed moved by %u", use, now - seed);
      seed = now;
    };
    void (^run)(BOOL, const char *, void (^)(id<MTLCommandBuffer>)) =
        ^(BOOL want, const char *use, void (^encode)(id<MTLCommandBuffer>)) {
          id<MTLCommandBuffer> cb = [queue commandBuffer];
          encode(cb);
          [cb commit];
          [cb waitUntilCompleted];
          moved(want, use);
        };

    uint32_t block[64] = {0};
    const MTLRegion corner = MTLRegionMake2D(0, 0, 8, 8);
    [t replaceRegion:corner mipmapLevel:0 withBytes:block bytesPerRow:32];
    moved(YES, "replaceRegion");
    [t getBytes:block bytesPerRow:32 fromRegion:corner mipmapLevel:0];
    moved(NO, "getBytes");
    run(YES, "a pass that clears it", ^(id<MTLCommandBuffer> cb) {
      MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
      pass.colorAttachments[0].texture = t;
      pass.colorAttachments[0].loadAction = MTLLoadActionClear;
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
      [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    });
    const MTLSize size = MTLSizeMake(SIDE, SIDE, 1);
    const MTLOrigin origin = MTLOriginMake(0, 0, 0);
    run(YES, "a copy from a buffer", ^(id<MTLCommandBuffer> cb) {
      id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
      [e copyFromBuffer:pixels
                 sourceOffset:0
            sourceBytesPerRow:ROW
          sourceBytesPerImage:SIDE * ROW
                   sourceSize:size
                    toTexture:t
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:origin];
      [e endEncoding];
    });
    run(YES, "a copy from a texture", ^(id<MTLCommandBuffer> cb) {
      id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
      [e copyFromTexture:other
                sourceSlice:0
                sourceLevel:0
               sourceOrigin:origin
                 sourceSize:size
                  toTexture:t
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:origin];
      [e endEncoding];
    });
    run(NO, "a copy to a texture", ^(id<MTLCommandBuffer> cb) {
      id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
      [e copyFromTexture:t
                sourceSlice:0
                sourceLevel:0
               sourceOrigin:origin
                 sourceSize:size
                  toTexture:other
           destinationSlice:0
           destinationLevel:0
          destinationOrigin:origin];
      [e endEncoding];
    });

    id<MTLLibrary> library =
        [device newLibraryWithSource:
                    @"kernel void put(metal::texture2d<float, metal::access::write> t [[texture(0)]],"
                     " uint2 p [[thread_position_in_grid]]) { t.write(float4(1), p); }"
                             options:nil
                               error:nil];
    id<MTLFunction> put = [library newFunctionWithName:@"put"];
    id<MTLComputePipelineState> kernel =
        put ? [device newComputePipelineStateWithFunction:put error:nil] : nil;
    if (kernel)
        run(YES, "a kernel that writes it", ^(id<MTLCommandBuffer> cb) {
          id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
          [e setComputePipelineState:kernel];
          [e setTexture:t atIndex:0];
          [e dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
          [e endEncoding];
        });
    else
        printf("     no kernel on this device\n");
    CFRelease(s);
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        id<MTLDevice> device;
        if (argc > 2 && !strcmp(argv[2], "control")) {
            device = MTLCreateSystemDefaultDevice();
        } else {
            if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
                printf("dlopen failed: %s\n", dlerror());
                return 2;
            }
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
            device = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(
                [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
                gWebGLHostAccelerator);
        }
        if (!device) return 1;
        uses(device, NO);
        uses(device, YES);
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
