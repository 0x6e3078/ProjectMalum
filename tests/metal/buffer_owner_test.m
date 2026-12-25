// Host test: nothing keeps a buffer once the app has let it go and the work that used it is over. Vertex, index and
// other buffers are made, bound for a draw, a kernel or a copy and dropped, in each way that binds them; then no
// buffer object is left, nor any memory of the accelerator beyond what the first rounds took (its stand-in of
// webgl_host_test.m counts it). "control" as second argument runs the same on this Mac's own device, objects only.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
extern mach_port_t gWebGLHostAccelerator;
unsigned webgl_host_live(void); /* buffers of the accelerator that nobody released */
enum { WARM = 20, ROUNDS = 40, DRAWS = 20, BUFFERS = 5 };
static int fails;

static NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct In { float4 p [[attribute(0)]]; float4 c [[attribute(1)]]; };\n"
     "struct V { float4 p [[position]]; float4 c; };\n"
     "vertex V v(In i [[stage_in]], constant float4 &k [[buffer(2)]]) { V o; o.p = i.p; o.c = i.c * k; "
     "return o; }\n"
     "vertex V pull(device const float4 *p [[buffer(0)]], device const float4 *c [[buffer(1)]], constant "
     "float4 &k [[buffer(2)]],\n"
     "              uint i [[vertex_id]]) { V o; o.p = p[i]; o.c = c[i] * k; return o; }\n"
     "fragment float4 f(V i [[stage_in]], constant float4 &k [[buffer(0)]]) { return i.c * k; }\n"
     "kernel void sum(device float4 *a [[buffer(0)]], device const float4 *b [[buffer(1)]], uint i "
     "[[thread_position_in_grid]]) { a[i] += b[i]; }\n";

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static id<MTLRenderPipelineState> gFetch, gPull;
static id<MTLComputePipelineState> gSum;
static id<MTLTexture> gTarget;

enum way { FETCH, INDEXED, PULL, RANGE, REBOUND, MOVED, UNUSED, KERNEL, COPY, DROPPED, WAYS };
static const char *const kWays[WAYS] = {"fetched by draws",
                                        "fetched by indexed draws",
                                        "read by the vertex function",
                                        "bound as a range",
                                        "bound twice for each draw",
                                        "bound once, moved for each draw",
                                        "bound without a draw",
                                        "used by a kernel",
                                        "copied",
                                        "drawn in a command buffer that is dropped"};

static void round_of(enum way way, NSPointerArray *seen) {
    @autoreleasepool {
        id<MTLBuffer> b[BUFFERS];
        for (int i = 0; i < BUFFERS; i++) {
            b[i] = [gDevice newBufferWithLength:65536 options:MTLResourceStorageModeShared];
            [seen addPointer:(__bridge void *)b[i]];
        }
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        if (way == KERNEL) {
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:gSum];
            for (int d = 0; d < DRAWS; d++) {
                [e setBuffer:b[d % 2] offset:0 atIndex:0];
                [e setBuffer:b[2 + d % 3] offset:0 atIndex:1];
                [e dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            }
            [e endEncoding];
        } else if (way == COPY) {
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            for (int d = 0; d < DRAWS; d++)
                [e copyFromBuffer:b[d % 5]
                         sourceOffset:0
                             toBuffer:b[(d + 1) % 5]
                    destinationOffset:0
                                 size:4096];
            [e endEncoding];
        } else {
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
            p.colorAttachments[0].texture = gTarget;
            p.colorAttachments[0].loadAction = MTLLoadActionClear;
            p.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
            [e setRenderPipelineState:way == PULL ? gPull : gFetch];
            const id<MTLBuffer> two[3] = {b[0], b[1], b[2]};
            const NSUInteger at[3] = {0, 256, 0};
            for (int d = 0; d < DRAWS; d++) {
                if (way == RANGE) {
                    [e setVertexBuffers:two offsets:at withRange:NSMakeRange(0, 3)];
                } else if (way == MOVED && d) {
                    [e setVertexBufferOffset:(NSUInteger)d * 16 atIndex:0];
                } else {
                    for (int twice = 0; twice < (way == REBOUND ? 2 : 1); twice++)
                        for (NSUInteger i = 0; i < 3; i++)
                            [e setVertexBuffer:b[(i + twice) % 3] offset:0 atIndex:i];
                }
                [e setFragmentBuffer:b[3] offset:0 atIndex:0];
                if (way == UNUSED) continue;
                if (way == INDEXED)
                    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                  indexCount:3
                                   indexType:MTLIndexTypeUInt16
                                 indexBuffer:b[4]
                           indexBufferOffset:0];
                else
                    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [e endEncoding];
        }
        if (way == DROPPED) return;
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted)
            printf("FAIL %s: %s\n", kWays[way], cb.error.localizedDescription.UTF8String), fails++;
    }
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        const BOOL control = argc > 2 && !strcmp(argv[2], "control");
        if (control) {
            gDevice = MTLCreateSystemDefaultDevice();
        } else {
            if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
                printf("dlopen failed: %s\n", dlerror());
                return 2;
            }
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
            gDevice = ((id (*)(id, SEL, mach_port_t))objc_msgSend)(
                [objc_getClass(MALUM_DEVICE_CLASS) alloc], sel_registerName("initWithAcceleratorPort:"),
                gWebGLHostAccelerator);
        }
        gQueue = [gDevice newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [gDevice newLibraryWithSource:kSource options:nil error:&error];
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        r.fragmentFunction = [library newFunctionWithName:@"f"];
        r.vertexFunction = [library newFunctionWithName:@"pull"];
        gPull = r.vertexFunction ? [gDevice newRenderPipelineStateWithDescriptor:r error:&error] : nil;
        r.vertexFunction = [library newFunctionWithName:@"v"];
        MTLVertexDescriptor *layout = [MTLVertexDescriptor new];
        for (NSUInteger i = 0; i < 2; i++)
            layout.attributes[i].format = MTLVertexFormatFloat4, layout.attributes[i].bufferIndex = i,
            layout.layouts[i].stride = 16;
        r.vertexDescriptor = layout;
        gFetch = r.vertexFunction ? [gDevice newRenderPipelineStateWithDescriptor:r error:&error] : nil;
        gSum = library ? [gDevice newComputePipelineStateWithFunction:[library newFunctionWithName:@"sum"]
                                                                error:&error]
                       : nil;
        MTLTextureDescriptor *t =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:64
                                                              height:64
                                                           mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        gTarget = [gDevice newTextureWithDescriptor:t];
        if (!gPull || !gFetch || !gSum || !gTarget) {
            printf("FAIL set-up: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        for (enum way way = 0; way < WAYS; way++) {
            NSPointerArray *seen = [NSPointerArray weakObjectsPointerArray];
            for (int i = 0; i < WARM; i++)
                round_of(way, seen);
            const unsigned before = control ? 0 : webgl_host_live();
            for (int i = 0; i < ROUNDS; i++)
                round_of(way, seen);
            const unsigned after = control ? 0 : webgl_host_live();
            NSUInteger left = seen.allObjects.count;
            const BOOL good = !left && after <= before;
            printf("%s buffers %s: %lu of %d left; the accelerator's buffers: %u, %u after %d more rounds\n",
                   good ? "ok  " : "FAIL", kWays[way], (unsigned long)left, (WARM + ROUNDS) * BUFFERS, before,
                   after, ROUNDS);
            fails += !good;
        }
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
