// Checks on the GPU that [[clip_distance]] cuts every kind of draw: one to eight distances, one that is no array,
// instances with planes of their own, indexed and indirect draws, strips, lines, points, passes with depth only, with
// four samples and with layers, and draws before and after that have none.
//   clip_distances [whole]    last line: CLIP PASS (exit 0), CLIP FAIL (1), CLIP NOT RUN (2)
// Every distance is a plane, so the program knows for each pixel whether it has to be there. Pixels on an edge don't count.
// GPUs may differ in the last pixel of a line, so the lines are first drawn without distances, and the cut ones are
// compared with that picture.
// "whole" expects nothing to be cut, a control that must fail. Every case passes on Apple's M1.
// clang -O2 -fobjc-arc -framework Metal -framework Foundation clip_distances.m -o clip_distances
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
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

enum { SIZE = 96, PLANES = 8, INSTANCES = 4 };
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static int bad;
static bool drawn_by_gpu = true, whole;
static bool unclipped[SIZE][SIZE]; // the lines as this GPU draws them without distances

static NSString *const head =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Args { float4 plane[8]; float shift; float slope; };\n"
     // the picture as a strip of two triangles; with more instances each gets a column of its own
     "static float4 corner(uint i, uint n, uint count, float slope) {\n"
     "  float x = float(i >> 1), y = float(i & 1);\n"
     "  float2 p = float2((float(n) + x) / float(count) * 2 - 1, y * 2 - 1);\n"
     "  float w = 1 + slope * p.x; return float4(p * w, 0.25 * w, w); }\n"
     "static float away(constant Args &a, uint k, float4 p, uint n) {\n"
     "  return dot(a.plane[k].xy, p.xy) + (a.plane[k].z + a.shift * float(n)) * p.w; }\n";
static NSString *vertexSource(NSString *name, NSString *output, NSString *assign, NSString *more,
                              NSString *instances) {
    return [NSString stringWithFormat:@"struct %@Out { float4 p [[position]]; %@ %@ };\n"
                                       "vertex %@Out %@(uint i [[vertex_id]], uint n [[instance_id]], "
                                       "constant Args &a [[buffer(0)]]) {\n"
                                       "  %@Out o; o.p = corner(i, n, %@, a.slope); %@ return o; }\n",
                                      name, output, more, name, name, name, instances, assign];
}

typedef struct {
    float plane[PLANES][4];
    float shift, slope, pad[2];
} Args;
static const float planes[PLANES][4] = {{1, 0.25f, 0.6f, 0},  {-0.5f, 1, 0.7f, 0}, {-1, -0.5f, 0.9f, 0},
                                        {0.25f, -1, 0.8f, 0}, {1, 1, 1.1f, 0},     {-1, 1, 1.2f, 0},
                                        {-1, -1, 1.15f, 0},   {1, -1, 1.25f, 0}};

typedef enum { PLAIN, INDEXED, INDIRECT, LINES, POINTS } Way;
typedef struct {
    const char *name, *vertex, *fragment;
    int distances, instances, first; // first: base instance
    Way way;
    float slope;
    bool depth, samples, layers, among, counted;
    int optional; // 1: a distance that a function constant switches on, 2: off
} Case;

// 0: has to be empty, 1: has to be drawn, -1: on an edge
static int expected(const Case *c, int px, int py, int layer) {
    const float x = (px + 0.5f) / SIZE * 2 - 1, y = 1 - (py + 0.5f) / SIZE * 2;
    int n = c->layers ? layer : 0;
    if (c->instances > 1 && !c->layers) {
        const float column = (x + 1) / 2 * INSTANCES;
        n = (int)column;
        if (fabsf(column - roundf(column)) < 0.06f) return -1;
        if (n < c->first || n >= c->first + c->instances) return 0;
    }
    int answer = 1;
    for (int k = 0; k < c->distances && !whole; k++) {
        const float d =
            planes[k][0] * x + planes[k][1] * y + planes[k][2] + (c->instances > 1 ? -0.2f * n : 0);
        if (d < -0.05f) return 0;
        if (d < 0.05f) answer = -1;
    }
    return answer;
}

static void check(id<MTLLibrary> library, const Case *c) {
    @autoreleasepool {
        NSError *error = nil;
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        if (c->optional) {
            MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
            const bool on = c->optional == 1;
            [v setConstantValue:&on type:MTLDataTypeBool atIndex:0];
            r.vertexFunction = [library newFunctionWithName:@(c->vertex) constantValues:v error:&error];
        } else {
            r.vertexFunction = [library newFunctionWithName:@(c->vertex)];
        }
        r.fragmentFunction = c->fragment ? [library newFunctionWithName:@(c->fragment)] : nil;
        if (!c->depth) r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        if (c->depth) r.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        r.rasterSampleCount = c->samples ? 4 : 1;
        r.inputPrimitiveTopology = c->way == LINES    ? MTLPrimitiveTopologyClassLine
                                   : c->way == POINTS ? MTLPrimitiveTopologyClassPoint
                                                      : MTLPrimitiveTopologyClassTriangle;
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:r error:&error],
                                   other = nil;
        if (c->among) {
            r.vertexFunction = [library newFunctionWithName:@"none"];
            other = [dev newRenderPipelineStateWithDescriptor:r error:&error];
        }
        printf("%-44s", c->name);
        if (!pipeline || (c->among && !other)) {
            printf("REFUSED %s\n", error.localizedDescription.UTF8String);
            bad++;
            return;
        }
        const int layers = c->layers ? 2 : 1;
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c->depth ? MTLPixelFormatDepth32Float
                                                                              : MTLPixelFormatRGBA8Unorm
                                                               width:SIZE
                                                              height:SIZE
                                                           mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModePrivate;
        if (c->layers) d.textureType = MTLTextureType2DArray, d.arrayLength = 2;
        id<MTLTexture> target = [dev newTextureWithDescriptor:d], many = nil;
        if (c->samples) {
            d.textureType = MTLTextureType2DMultisample;
            d.sampleCount = 4;
            many = [dev newTextureWithDescriptor:d];
        }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        if (c->depth) {
            pass.depthAttachment.texture = target;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 1;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
        } else {
            pass.colorAttachments[0].texture = many ? many : target;
            pass.colorAttachments[0].resolveTexture = many ? target : nil;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            pass.colorAttachments[0].storeAction =
                many ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        }
        if (c->layers) pass.renderTargetArrayLength = 2;
        id<MTLBuffer> count = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        if (c->counted) pass.visibilityResultBuffer = count;
        id<MTLBuffer> back = [dev newBufferWithLength:SIZE * SIZE * 4 * 2
                                              options:MTLResourceStorageModeShared];
        Args args;
        memset(&args, 0, sizeof(args));
        memcpy(args.plane, planes, sizeof(planes));
        args.shift = c->instances > 1 ? -0.2f : 0;
        args.slope = c->slope;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setVertexBytes:&args length:sizeof(args) atIndex:0];
        if (c->depth) {
            MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
            s.depthCompareFunction = MTLCompareFunctionLess;
            s.depthWriteEnabled = YES;
            [e setDepthStencilState:[dev newDepthStencilStateWithDescriptor:s]];
        }
        if (c->among) { // the left half without distances, before; the bottom eighth after
            [e setRenderPipelineState:other];
            [e setScissorRect:(MTLScissorRect){0, 0, SIZE / 2, SIZE}];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e setScissorRect:(MTLScissorRect){SIZE / 2, 0, SIZE / 2, SIZE}];
        }
        [e setRenderPipelineState:pipeline];
        if (c->counted) [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:8];
        const NSUInteger n = (NSUInteger)c->instances, first = (NSUInteger)c->first;
        if (c->way == INDEXED) {
            static const uint16_t order[6] = {2, 0, 1, 1, 3, 2};
            id<MTLBuffer> list = [dev newBufferWithBytes:order
                                                  length:12
                                                 options:MTLResourceStorageModeShared];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                          indexCount:6
                           indexType:MTLIndexTypeUInt16
                         indexBuffer:list
                   indexBufferOffset:0
                       instanceCount:n
                          baseVertex:0
                        baseInstance:first];
        } else if (c->way == INDIRECT) {
            const MTLDrawPrimitivesIndirectArguments a = {4, (uint32_t)n, 0, (uint32_t)first};
            id<MTLBuffer> list = [dev newBufferWithBytes:&a
                                                  length:sizeof(a)
                                                 options:MTLResourceStorageModeShared];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip indirectBuffer:list indirectBufferOffset:0];
        } else if (c->way == LINES || c->way == POINTS) {
            [e drawPrimitives:c->way == LINES ? MTLPrimitiveTypeLine : MTLPrimitiveTypePoint
                  vertexStart:0
                  vertexCount:c->way == LINES ? 2 * SIZE : 64];
        } else {
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip
                  vertexStart:0
                  vertexCount:4
                instanceCount:n
                 baseInstance:first];
        }
        if (c->counted) [e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
        if (c->among) {
            [e setRenderPipelineState:other];
            [e setScissorRect:(MTLScissorRect){0, SIZE - SIZE / 8, SIZE, SIZE / 8}];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [e endEncoding];
        id<MTLBlitCommandEncoder> copy = [cb blitCommandEncoder];
        for (int l = 0; l < layers; l++)
            [copy copyFromTexture:target
                             sourceSlice:(NSUInteger)l
                             sourceLevel:0
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(SIZE, SIZE, 1)
                                toBuffer:back
                       destinationOffset:(NSUInteger)l * SIZE * SIZE * 4
                  destinationBytesPerRow:SIZE * 4
                destinationBytesPerImage:SIZE * SIZE * 4];
        [copy endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        int wrong = 0, kept = 0, cut = 0, drawn = 0, ends = 0;
        for (int l = 0; l < layers; l++)
            for (int y = 0; y < SIZE; y++)
                for (int x = 0; x < SIZE; x++) {
                    const uint8_t *p = (const uint8_t *)back.contents + ((l * SIZE + y) * SIZE + x) * 4;
                    float z;
                    memcpy(&z, p, 4);
                    const bool there = c->depth ? z < 0.5f : p[3] > 127;
                    drawn += there;
                    int want = expected(c, x, y, l);
                    if (c->among && (x < SIZE / 2 || y >= SIZE - SIZE / 8)) want = 1;
                    if (c->way == POINTS) { // 8 x 8 points of 6 pixels, whole or not at all: by their middle
                        const int cell = SIZE / 8, in = cell / 2 - 2;
                        const int mx = x % cell, my = y % cell;
                        if (mx < in || mx >= cell - in || my < in || my >= cell - in) continue;
                        want = -1;
                        const int a =
                            expected(c, x / cell * cell + cell / 2 - 1, y / cell * cell + cell / 2 - 1, l);
                        const int b = expected(c, x / cell * cell + cell / 2, y / cell * cell + cell / 2, l);
                        if (a == b) want = a;
                    }
                    if (c->way == LINES && !c->distances) { // the last pixel of a line is only reported
                        unclipped[y][x] = there;
                        if (x == SIZE - 1) {
                            ends += !there;
                            continue;
                        }
                    } else if (c->way == LINES && want > 0) {
                        want = unclipped[y][x];
                    }
                    if (want < 0) continue;
                    kept += want, cut += !want;
                    wrong += there != (want == 1);
                }
        uint64_t samples = 0;
        memcpy(&samples, (const char *)count.contents + 8, 8);
        const bool counts = !c->counted || samples == (uint64_t)drawn;
        const bool ok = ((!wrong && kept && (cut || !c->distances || whole) && counts) || !drawn_by_gpu) &&
                        cb.status == MTLCommandBufferStatusCompleted;
        printf("%s", ok ? "ok " : "BAD");
        if (drawn_by_gpu) printf(" %d kept, %d cut, %d wrong", kept, cut, wrong);
        if (c->counted && drawn_by_gpu) printf(", %llu counted of %d", (unsigned long long)samples, drawn);
        if (c->way == LINES && !c->distances && drawn_by_gpu)
            printf(", %d of %d end pixels missing", ends, SIZE);
        printf("%s%s\n", cb.error ? " " : "", cb.error ? cb.error.localizedDescription.UTF8String : "");
        bad += !ok;
    }
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    alarm(120);
    @autoreleasepool {
#ifdef MALUM_DEVICE_CLASS
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) return printf("CLIP NOT RUN: %s\n", dlerror()), 2;
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
        dev = ((id (*)(id, SEL, mach_port_t))objc_msgSend)([objc_getClass(MALUM_DEVICE_CLASS) alloc],
                                                           sel_registerName("initWithAcceleratorPort:"),
                                                           gWebGLHostAccelerator);
        drawn_by_gpu = false;
#else
        whole = argc > 1 && !strcmp(argv[1], "whole");
        dev = MTLCreateSystemDefaultDevice();
#endif
        queue = [dev newCommandQueue];
        NSMutableString *source = [head mutableCopy];
        [source appendString:vertexSource(@"none", @"", @"", @"", @"1")];
        [source appendString:vertexSource(@"scalar", @"float c [[clip_distance]];",
                                          @"o.c = away(a, 0, o.p, n);", @"", @"1")];
        for (int k = 1; k <= PLANES; k++) {
            NSString *array = [NSString stringWithFormat:@"float c [[clip_distance]] [%d];", k];
            NSString *loop =
                [NSString stringWithFormat:@"for (uint k = 0; k < %d; k++) o.c[k] = away(a, k, o.p, n);", k];
            [source
                appendString:vertexSource([NSString stringWithFormat:@"cut%d", k], array, loop, @"", @"1")];
        }
        [source appendString:vertexSource(@"columns", @"float c [[clip_distance]] [2];",
                                          @"o.c[0] = away(a, 0, o.p, n); o.c[1] = away(a, 1, o.p, n);", @"",
                                          @"4")];
        [source appendString:vertexSource(
                                 @"layer", @"float c [[clip_distance]] [2];",
                                 @"o.p = corner(i, 0, 1, a.slope); o.c[0] = away(a, 0, o.p, n); o.c[1] = "
                                  "away(a, 1, o.p, n); o.l = n;",
                                 @"uint l [[render_target_array_index]];", @"1")];
        [source appendString:vertexSource(@"layer_half_fixed", @"float c [[clip_distance]] [2];",
                                          @"o.p = corner(i, 0, 1, a.slope); o.c[0] = away(a, 0, o.p, n); "
                                           "o.c[1] = 1; o.l = n;",
                                          @"uint l [[render_target_array_index]];", @"1")];
        [source appendString:vertexSource(
                                 @"layer_scalar", @"float c [[clip_distance]];",
                                 @"o.p = corner(i, 0, 1, a.slope); o.c = away(a, 0, o.p, n); o.l = n;",
                                 @"uint l [[render_target_array_index]];", @"1")];
        // other ways to fill the array
        [source appendString:vertexSource(@"fixed", @"float c [[clip_distance]] [2];",
                                          @"o.c[0] = 1; o.c[1] = 0.5;", @"", @"1")];
        [source appendString:vertexSource(@"half_fixed", @"float c [[clip_distance]] [2];",
                                          @"o.c[0] = away(a, 0, o.p, n); o.c[1] = 1;", @"", @"1")];
        [source appendString:vertexSource(@"zeros", @"float c [[clip_distance]] [3];",
                                          @"float4 p = o.p; o = {}; o.p = p;", @"", @"1")];
        [source appendString:vertexSource(
                                 @"branches", @"float c [[clip_distance]] [2];",
                                 @"if (a.shift < 1) { o.c[0] = away(a, 0, o.p, n); o.c[1] = away(a, 1, o.p, "
                                  "n); } else { o.c[0] = 1; o.c[1] = float(i); }",
                                 @"", @"1")];
        [source
            appendString:
                @"struct Two { float c[2]; };\n[[gnu::noinline]] static Two two(constant Args &a, float4 "
                 "p, uint n) { Two t; for (uint k = 0; k < 2; k++) t.c[k] = away(a, k, p, n); return t; }\n"];
        [source
            appendString:vertexSource(@"called", @"float c [[clip_distance]] [2];",
                                      @"Two t = two(a, o.p, n); o.c[i & 1] = t.c[i & 1]; o.c[1 - (i & 1)] = "
                                       "t.c[1 - (i & 1)];",
                                      @"", @"1")];
        [source appendString:@"constant bool on [[function_constant(0)]];\n"];
        [source appendString:vertexSource(
                                 @"optional", @"float c [[clip_distance, function_constant(on)]] [2];",
                                 @"if (on) { o.c[0] = away(a, 0, o.p, n); o.c[1] = away(a, 1, o.p, n); }",
                                 @"", @"1")];
        [source appendString:vertexSource(@"optional_scalar",
                                          @"float c [[clip_distance, function_constant(on)]];",
                                          @"if (on) o.c = away(a, 0, o.p, n);", @"", @"1")];
        // 96 lines, one in the middle of each row of pixels; 64 points
        [source appendString:vertexSource(@"line_none", @"",
                                          @"o.p = float4(i & 1 ? 1 : -1, 1 - (float(i >> 1) + 0.5) / 48, "
                                           "0.25, 1);",
                                          @"", @"1")];
        [source appendString:vertexSource(
                                 @"line", @"float c [[clip_distance]] [2];",
                                 @"o.p = float4(i & 1 ? 1 : -1, 1 - (float(i >> 1) + 0.5) / 48, 0.25, 1); "
                                  "o.c[0] = away(a, 0, o.p, n); o.c[1] = away(a, 1, o.p, n);",
                                 @"", @"1")];
        [source appendString:vertexSource(
                                 @"spots", @"float c [[clip_distance]] [2];",
                                 @"o.p = float4((float(i & 7) + 0.5) / 4 - 1, 1 - (float(i >> 3) + 0.5) / 4, "
                                  "0.25, 1); o.c[0] = away(a, 0, o.p, n); o.c[1] = away(a, 1, o.p, n); "
                                  "o.s = 6;",
                                 @"float s [[point_size]];", @"1")];
        [source
            appendString:@"fragment float4 white() { return 1; }\n"
                          "fragment float4 place(float4 p [[position]]) { return float4(p.xy / 96, 0, 1); }\n"
                          "[[early_fragment_tests]] fragment float4 early() { return 1; }\n"
                          "fragment void nothing() {}\n"];
        NSError *error = nil;
        id<MTLLibrary> library = queue ? [dev newLibraryWithSource:source options:nil error:&error] : nil;
        if (!library) return printf("CLIP NOT RUN: %s\n", error.localizedDescription.UTF8String), 2;
        printf("%s, planes that cut a picture of %d x %d:\n", dev.name.UTF8String, SIZE, SIZE);
        const Case cases[] = {
            {.name = "no distance", .vertex = "none", .fragment = "white", .instances = 1},
            {.name = "one, not an array",
             .vertex = "scalar",
             .fragment = "white",
             .distances = 1,
             .instances = 1},
            {.name = "1", .vertex = "cut1", .fragment = "white", .distances = 1, .instances = 1},
            {.name = "2", .vertex = "cut2", .fragment = "white", .distances = 2, .instances = 1},
            {.name = "3", .vertex = "cut3", .fragment = "place", .distances = 3, .instances = 1},
            {.name = "4", .vertex = "cut4", .fragment = "place", .distances = 4, .instances = 1},
            {.name = "5", .vertex = "cut5", .fragment = "white", .distances = 5, .instances = 1},
            {.name = "6", .vertex = "cut6", .fragment = "white", .distances = 6, .instances = 1},
            {.name = "7", .vertex = "cut7", .fragment = "white", .distances = 7, .instances = 1},
            {.name = "8", .vertex = "cut8", .fragment = "white", .distances = 8, .instances = 1},
            {.name = "8, w not the same everywhere",
             .vertex = "cut8",
             .fragment = "white",
             .distances = 8,
             .instances = 1,
             .slope = 0.5f},
            {.name = "8, indexed",
             .vertex = "cut8",
             .fragment = "white",
             .distances = 8,
             .instances = 1,
             .way = INDEXED},
            {.name = "2, constants", .vertex = "fixed", .fragment = "white", .instances = 1},
            {.name = "2, one a constant",
             .vertex = "half_fixed",
             .fragment = "white",
             .distances = 1,
             .instances = 1},
            {.name = "3, all zero", .vertex = "zeros", .fragment = "white", .instances = 1},
            {.name = "2, by branches",
             .vertex = "branches",
             .fragment = "white",
             .distances = 2,
             .instances = 1},
            {.name = "2, from a function, by index",
             .vertex = "called",
             .fragment = "white",
             .distances = 2,
             .instances = 1},
            {.name = "2, switched on",
             .vertex = "optional",
             .fragment = "white",
             .distances = 2,
             .instances = 1,
             .optional = 1},
            {.name = "2, switched off",
             .vertex = "optional",
             .fragment = "white",
             .instances = 1,
             .optional = 2},
            {.name = "one, not an array, switched on",
             .vertex = "optional_scalar",
             .fragment = "white",
             .distances = 1,
             .instances = 1,
             .optional = 1},
            {.name = "one, not an array, switched off",
             .vertex = "optional_scalar",
             .fragment = "white",
             .instances = 1,
             .optional = 2},
            {.name = "4 instances", .vertex = "columns", .fragment = "white", .distances = 2, .instances = 4},
            {.name = "instances 1 and 2",
             .vertex = "columns",
             .fragment = "white",
             .distances = 2,
             .instances = 2,
             .first = 1},
            {.name = "4 instances, indexed",
             .vertex = "columns",
             .fragment = "white",
             .distances = 2,
             .instances = 4,
             .way = INDEXED},
            {.name = "4 instances, indirect",
             .vertex = "columns",
             .fragment = "white",
             .distances = 2,
             .instances = 4,
             .way = INDIRECT},
            {.name = "between draws without",
             .vertex = "cut4",
             .fragment = "white",
             .distances = 4,
             .instances = 1,
             .among = true},
            {.name = "early fragment tests, counted",
             .vertex = "cut4",
             .fragment = "early",
             .distances = 4,
             .instances = 1,
             .counted = true},
            {.name = "counted",
             .vertex = "cut8",
             .fragment = "white",
             .distances = 8,
             .instances = 1,
             .counted = true},
            {.name = "depth, no fragment function",
             .vertex = "cut4",
             .distances = 4,
             .instances = 1,
             .depth = true},
            {.name = "depth, an empty one",
             .vertex = "cut4",
             .fragment = "nothing",
             .distances = 4,
             .instances = 1,
             .depth = true},
            {.name = "depth, 4 instances",
             .vertex = "columns",
             .distances = 2,
             .instances = 4,
             .depth = true},
            {.name = "4 samples",
             .vertex = "cut4",
             .fragment = "white",
             .distances = 4,
             .instances = 1,
             .samples = true},
            {.name = "2 layers",
             .vertex = "layer",
             .fragment = "white",
             .distances = 2,
             .instances = 2,
             .layers = true},
            {.name = "2 layers, one a constant",
             .vertex = "layer_half_fixed",
             .fragment = "white",
             .distances = 1,
             .instances = 2,
             .layers = true},
            {.name = "2 layers, one, not an array",
             .vertex = "layer_scalar",
             .fragment = "white",
             .distances = 1,
             .instances = 2,
             .layers = true},
            {.name = "lines, no distance",
             .vertex = "line_none",
             .fragment = "white",
             .instances = 1,
             .way = LINES},
            {.name = "lines",
             .vertex = "line",
             .fragment = "white",
             .distances = 2,
             .instances = 1,
             .way = LINES},
            {.name = "points",
             .vertex = "spots",
             .fragment = "white",
             .distances = 2,
             .instances = 1,
             .way = POINTS},
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
            check(library, &cases[i]);
    }
    puts(bad ? "CLIP FAIL" : "CLIP PASS");
    return bad != 0;
}
