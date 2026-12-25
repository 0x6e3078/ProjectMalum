// Host test: a surface that one command queue draws and another one, or another process such as WindowServer, reads is
// finished before the reader's work can start. Nothing in Metal orders the two queues, the driver has to: when -commit
// returns, the command buffer's jobs have been given to the kernel and are over, so whatever is committed after it
// comes after it. Each queue has a texture of its own on the surface. The accelerator is the stand-in of
// webgl_host_test.m, which counts the jobs.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
extern mach_port_t gWebGLHostAccelerator;
extern unsigned gWebGLHostJobs[4], gWebGLHostStray;
enum { SIDE = 64, ROW = SIDE * 4, ROUNDS = 20 };

static unsigned jobs(void) {
    return gWebGLHostJobs[0] + gWebGLHostJobs[1] + gWebGLHostJobs[2] + gWebGLHostJobs[3];
}
static id<MTLRenderPipelineState> gDraw;

static void write_by(int way, id<MTLCommandBuffer> cb, id<MTLTexture> to, id<MTLTexture> from) {
    if (way == 2) {
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:from toTexture:to];
        [e endEncoding];
        return;
    }
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = to;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    if (way == 1) {
        [e setRenderPipelineState:gDraw];
        [e setFragmentTexture:from atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
}

int main(int argc, char **argv) {
    static const char *const ways[3] = {"cleared", "drawn", "copied"};
    int fails = 0;
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) return printf("dlopen failed: %s\n", dlerror()), 2;
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        id<MTLDevice> device = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(
            [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
            gWebGLHostAccelerator);
        NSError *error = nil;
        id<MTLLibrary> library =
            [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
                                          "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 "
                                          ": -1, i == 2 ? 3 : -1, 0, 1); }\n"
                                          "fragment float4 f(float4 p [[position]], texture2d<float> t "
                                          "[[texture(0)]]) { return t.read(uint2(p.xy)); }\n"
                                 options:nil
                                   error:&error];
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [library newFunctionWithName:@"v"];
        r.fragmentFunction = [library newFunctionWithName:@"f"];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        gDraw = library ? [device newRenderPipelineStateWithDescriptor:r error:&error] : nil;
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef) @{
            (id)kIOSurfaceWidth : @(SIDE),
            (id)kIOSurfaceHeight : @(SIDE),
            (id)kIOSurfaceBytesPerElement : @4,
            (id)kIOSurfaceBytesPerRow : @(ROW),
            (id)kIOSurfacePixelFormat : @(0x42475241)
        });
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:SIDE
                                                              height:SIDE
                                                           mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> drawn = [device newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLTexture> shown = [device newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLTexture> source = [device newTextureWithDescriptor:d],
                       screen = [device newTextureWithDescriptor:d];
        id<MTLCommandQueue> first = [device newCommandQueue], second = [device newCommandQueue];
        if (!gDraw || !drawn || !shown || !source || !screen || !first || !second)
            return printf("FAIL set-up: %s\n", error.localizedDescription.UTF8String), 1;
        for (int way = 0; way < 3; way++) {
            unsigned early = 0, late = 0, open = 0;
            for (int i = 0; i < ROUNDS; i++)
                @autoreleasepool {
                    id<MTLCommandBuffer> reader = [second commandBuffer], writer = [first commandBuffer];
                    const unsigned none = jobs();
                    write_by(way, writer, drawn, source);
                    [writer commit]; /* nobody waits for it */
                    const unsigned wrote = jobs();
                    early += wrote == none;
                    open += writer.status != MTLCommandBufferStatusCompleted;
                    write_by(1, reader, screen, shown);
                    [reader commit];
                    late += jobs() == wrote;
                    [writer waitUntilCompleted];
                    [reader waitUntilCompleted];
                    open += reader.status != MTLCommandBufferStatusCompleted;
                }
            const BOOL good = !early && !late && !open && !gWebGLHostStray;
            fails += !good;
            printf("%s a surface %s by one queue, read by another: %u of %d times no job before the "
                   "reader's, %u without a"
                   " reader's job, %u not over after the commit\n",
                   good ? "ok  " : "FAIL", ways[way], early, ROUNDS, late, open);
        }
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
