// Checks how many values a vertex function can hand to a fragment function. V3D has room for 64 of 32 bits. Clip
// distances count, and with layers so do the position and the layer. A pipeline that just fits has to draw the right
// picture, one with a single value more has to be refused with a message.
//   stage_values [fake]    last line: VALUES PASS (exit 0), VALUES FAIL (1), VALUES NOT RUN (2)
// A pipeline over the limit is never drawn on V3D, also when it isn't refused. Apple's M1 has room for more: there all
// of them are drawn. Every value is different and changes across the picture, and the fragment function checks each.
// "fake" expects another last value, a control that must fail.
// clang -O2 -fobjc-arc -framework Metal -framework Foundation stage_values.m -o stage_values
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#ifdef MALUM_DEVICE_CLASS // on another Mac: the plug-in with a stand-in for the GPU, which draws nothing
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
extern mach_port_t gWebGLHostAccelerator;
#endif

enum { SIZE = 32 };
typedef struct {
    int given, taken; // values the vertex function hands on, and how many of them the fragment function takes
    int clip;         // clip distances
    bool layers, reads_layer, fits;
} Case;
static const Case cases[] = {
    {.given = 64, .taken = 64, .fits = true},
    {.given = 65, .taken = 65},
    {.given = 65, .taken = 64, .fits = true},
    {.given = 63, .taken = 63, .clip = 1, .fits = true},
    {.given = 64, .taken = 64, .clip = 1},
    {.given = 59, .taken = 59, .layers = true, .fits = true},
    {.given = 60, .taken = 60, .layers = true},
    {.given = 60, .taken = 56, .layers = true, .fits = true},
    {.given = 59, .taken = 59, .layers = true, .reads_layer = true, .fits = true},
    {.given = 60, .taken = 60, .layers = true, .reads_layer = true},
    {.given = 58, .taken = 58, .clip = 1, .layers = true, .reads_layer = true, .fits = true},
    {.given = 59, .taken = 59, .clip = 1, .layers = true, .reads_layer = true},
};
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static bool drawn_by_gpu = true, fake;

// The values as float4 members, the rest as one float to float3.
static NSString *members(int n) {
    NSMutableString *s = [NSMutableString string];
    for (int k = 0; k < n; k += 4) {
        const int left = n - k < 4 ? n - k : 4;
        NSString *size = left > 1 ? [NSString stringWithFormat:@"%d", left] : @"";
        [s appendFormat:@"float%@ v%d [[user(v%d)]]; ", size, k / 4, k / 4];
    }
    return s;
}
static NSString *member(int k, int n) {
    return n - k / 4 * 4 == 1 ? [NSString stringWithFormat:@"v%d", k / 4]
                              : [NSString stringWithFormat:@"v%d[%d]", k / 4, k % 4];
}

static NSString *source(const Case *c) {
    NSMutableString *s =
        [@"#include <metal_stdlib>\nusing namespace metal;\n"
          // x is 0 at the left and 1 at the right; the first value also tells the layer
          "static float value(uint k, float x, uint l) { return float(k + 1) + x * float(k % 7 + 1) + (k ? 0 "
          ": 100 * float(l)); }\n" mutableCopy];
    [s appendFormat:@"struct Out { float4 p [[position]]; %@%@%@};\n", members(c->given),
                    c->clip ? [NSString stringWithFormat:@"float c [[clip_distance]] [%d]; ", c->clip] : @"",
                    c->layers ? @"uint l [[render_target_array_index]]; " : @""];
    [s appendString:
            @"vertex Out v(uint i [[vertex_id]], uint n [[instance_id]]) {\n"
             "  Out o; float x = float(i >> 1); o.p = float4(x * 2 - 1, float(i & 1) * 2 - 1, 0, 1);\n"];
    for (int k = 0; k < c->given; k++)
        [s appendFormat:@"  o.%@ = value(%d, x, n);\n", member(k, c->given), k];
    for (int k = 0; k < c->clip; k++)
        [s appendFormat:@"  o.c[%d] = 1;\n", k];
    [s appendFormat:@"  %@return o; }\n", c->layers ? @"o.l = n; " : @""];
    [s appendFormat:@"struct In { %@};\n", members(c->taken)];
    [s appendFormat:@"fragment float4 f(In in [[stage_in]], float4 p [[position]]%@) {\n",
                    c->reads_layer ? @", uint l [[render_target_array_index]]" : @""];
    // red: 1 + the first wrong value, green: the layer
    [s appendFormat:@"  float x = p.x / %d; uint bad = 0;\n", SIZE];
    [s appendString:@"  uint from = uint(rint((in.v0[0] - value(0, x, 0)) / 100));\n"];
    for (int k = c->taken - 1; k >= 0; k--)
        [s appendFormat:@"  if (!(abs(in.%@ - value(%d, x, from)) < 0.02)) bad = %d;\n", member(k, c->taken),
                        fake && k == c->taken - 1 ? k + 1 : k, k + 1];
    if (c->reads_layer) [s appendString:@"  if (l != from) bad = 200;\n"];
    [s appendString:@"  return float4(float(bad) / 255, float(from) / 255, 0, 1); }\n"];
    return s;
}

static bool draw(const Case *c, id<MTLRenderPipelineState> pipeline) {
    const NSUInteger layers = c->layers ? 2 : 1;
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:SIZE
                                                          height:SIZE
                                                       mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    if (c->layers) d.textureType = MTLTextureType2DArray, d.arrayLength = layers;
    id<MTLTexture> target = [dev newTextureWithDescriptor:d];
    id<MTLBuffer> back = [dev newBufferWithLength:SIZE * SIZE * 4 * layers
                                          options:MTLResourceStorageModeShared];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    if (c->layers) pass.renderTargetArrayLength = layers;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:pipeline];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:layers];
    [e endEncoding];
    id<MTLBlitCommandEncoder> copy = [cb blitCommandEncoder];
    for (NSUInteger l = 0; l < layers; l++)
        [copy copyFromTexture:target
                         sourceSlice:l
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(SIZE, SIZE, 1)
                            toBuffer:back
                   destinationOffset:l * SIZE * SIZE * 4
              destinationBytesPerRow:SIZE * 4
            destinationBytesPerImage:SIZE * SIZE * 4];
    [copy endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    int wrong = 0, first = 0;
    const uint8_t *p = back.contents;
    for (NSUInteger l = 0; l < layers; l++)
        for (int i = 0; i < SIZE * SIZE; i++, p += 4) {
            if (!p[0] && p[1] == l && p[3] == 255) continue;
            if (!wrong++) first = p[0];
        }
    const bool done = cb.status == MTLCommandBufferStatusCompleted;
    if (!drawn_by_gpu) return printf("%s taken\n", done ? "ok " : "BAD"), done;
    printf("%s drawn, %d of %d pixels wrong", !wrong && done ? "ok " : "BAD", wrong,
           (int)layers * SIZE * SIZE);
    if (wrong) printf(", the first one at value %d", first);
    printf("%s%s\n", cb.error ? " " : "", cb.error ? cb.error.localizedDescription.UTF8String : "");
    return !wrong && done;
}

static bool check(const Case *c, bool all_fit) {
    @autoreleasepool {
        printf("%d values, %d taken%s%s%s: ", c->given, c->taken, c->clip ? ", 1 clip distance" : "",
               c->layers ? ", 2 layers" : "", c->reads_layer ? ", layer read" : "");
        NSError *error = nil;
        id<MTLLibrary> library = [dev newLibraryWithSource:source(c) options:nil error:&error];
        if (!library) return printf("BAD %s\n", error.localizedDescription.UTF8String), false;
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [library newFunctionWithName:@"v"];
        r.fragmentFunction = [library newFunctionWithName:@"f"];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        r.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:r error:&error];
        const char *why = error ? error.localizedDescription.UTF8String : "no message";
        if (c->fits || all_fit)
            return pipeline ? draw(c, pipeline) : (printf("BAD refused: %s\n", why), false);
        if (pipeline) return printf("BAD not refused, and not drawn\n"), false;
        const bool ok = strstr(why, "the GPU has room for 64") != NULL;
        return printf("%s refused: %s\n", ok ? "ok " : "BAD", why), ok;
    }
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    alarm(120);
    int bad = 0;
    @autoreleasepool {
#ifdef MALUM_DEVICE_CLASS
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) return printf("VALUES NOT RUN: %s\n", dlerror()), 2;
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        dev = ((id(*)(id, SEL, mach_port_t))objc_msgSend)([objc_getClass(MALUM_DEVICE_CLASS) alloc],
                                                          sel_registerName("initWithAcceleratorPort:"),
                                                          gWebGLHostAccelerator);
        drawn_by_gpu = false;
#else
        fake = argc > 1 && !strcmp(argv[1], "fake");
        dev = MTLCreateSystemDefaultDevice();
#endif
        queue = [dev newCommandQueue];
        if (!queue) return puts("VALUES NOT RUN: no GPU"), 2;
        const bool all_fit = [dev.name hasPrefix:@"Apple"];
        printf("%s\n", dev.name.UTF8String);
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
            bad += !check(&cases[i], all_fit);
    }
    puts(bad ? "VALUES FAIL" : "VALUES PASS");
    return bad != 0;
}
