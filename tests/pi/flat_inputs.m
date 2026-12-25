// Checks on the GPU that a [[flat]] fragment input has the value of its primitive's first vertex: triangles of both
// windings, lines, strips, indexed draws and strips that restart. Every vertex has a value of its own.
//   flat_inputs [last]    last line: FLAT PASS (exit 0), FLAT FAIL (1), FLAT NOT RUN (2)
// 'last' expects the last vertex (OpenGL's rule) instead, to see that the test can tell them apart.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { SIZE = 128, BASE = 3, NONE = 0 };
static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
static id<MTLRenderPipelineState> pipeline;
static bool last;
static int bad;

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
                                 "struct V { float4 p [[position]]; uint tag [[flat]]; float smooth; half2 "
                                 "pair [[flat]]; float size [[point_size]]; };\n"
                                 "vertex V v(uint i [[vertex_id]], const device float2 *at [[buffer(0)]]) {\n"
                                 "  V o; o.p = float4(at[i].x / 64 - 1, 1 - at[i].y / 64, 0, 1); o.tag = i + "
                                 "1; o.smooth = i; o.size = 1;\n"
                                 "  o.pair = half2(i + 1, 2 * i); return o; }\n"
                                 "fragment uint4 f(V i [[stage_in]]) { return uint4(i.tag, uint(i.pair.x), "
                                 "uint(i.pair.y), i.smooth >= 0); }\n";

typedef struct {
    float x, y;
} Spot;

// The primitives as the test counts them, three (or two) positions in the vertex list each, in Metal's order.
static void check(const char *name, MTLPrimitiveType type, const Spot *points, int count,
                  const uint32_t *index, int indices, MTLIndexType width) {
    @autoreleasepool {
        const int corners = type == MTLPrimitiveTypeLine || type == MTLPrimitiveTypeLineStrip ? 2 : 3;
        const int step = type == MTLPrimitiveTypeTriangle || type == MTLPrimitiveTypeLine ? corners : 1;
        const int base = index ? BASE : 0; // indexed draws add a base vertex
        id<MTLBuffer> at = [dev newBufferWithLength:(NSUInteger)(count + base) * sizeof(Spot)
                                            options:MTLResourceStorageModeShared];
        memcpy((Spot *)at.contents + base, points, (size_t)count * sizeof(Spot));
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint
                                                               width:SIZE
                                                              height:SIZE
                                                           mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> target = [dev newTextureWithDescriptor:d];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:pipeline];
        [e setVertexBuffer:at offset:0 atIndex:0];
        if (index) {
            const NSUInteger each = width == MTLIndexTypeUInt16 ? 2 : 4;
            id<MTLBuffer> list = [dev newBufferWithLength:(NSUInteger)indices * each
                                                  options:MTLResourceStorageModeShared];
            for (int i = 0; i < indices; i++)
                memcpy((char *)list.contents + (NSUInteger)i * each, &index[i], each);
            [e drawIndexedPrimitives:type
                          indexCount:(NSUInteger)indices
                           indexType:width
                         indexBuffer:list
                   indexBufferOffset:0
                       instanceCount:1
                          baseVertex:base
                        baseInstance:0];
        } else {
            [e drawPrimitives:type vertexStart:0 vertexCount:(NSUInteger)count];
        }
        [e endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        static uint8_t got[SIZE][SIZE][4];
        [target getBytes:got bytesPerRow:SIZE * 4 fromRegion:MTLRegionMake2D(0, 0, SIZE, SIZE) mipmapLevel:0];
        int primitives = 0, wrong = cb.status != MTLCommandBufferStatusCompleted;
        printf("%-26s", name);
        const int n = index ? indices : count;
        for (int i = 0; i + corners <= n; i += step) {
            int v[3];
            bool cut = false;
            float x = 0, y = 0;
            for (int c = 0; c < corners; c++) {
                const uint32_t w = index ? index[i + c] : (uint32_t)(i + c);
                if (w == UINT32_MAX) {
                    cut = true;
                    break;
                }
                v[c] = (int)w;
                x += points[w].x / corners, y += points[w].y / corners;
            }
            if (cut) continue;
            primitives++;
            // the pixels around the middle: all that were drawn must have the vertex's value
            const int want = v[last ? corners - 1 : 0] + base + 1;
            int seen = NONE, drawn = 0;
            for (int py = (int)y - 1; py <= (int)y + 1; py++)
                for (int px = (int)x - 1; px <= (int)x + 1; px++) {
                    const uint8_t *p = got[py][px];
                    if (!p[0] && !p[3]) continue;
                    drawn++;
                    if (seen == NONE || p[0] != want || p[1] != want || p[2] != 2 * (want - 1)) seen = p[0];
                    if (p[0] != want || p[1] != want || p[2] != 2 * (want - 1)) wrong++;
                }
            wrong += !drawn;
            int corner = -1;
            for (int c = 0; c < corners; c++)
                if (seen == v[c] + base + 1) corner = c;
            printf(" %d", corner);
        }
        printf("  %s\n", wrong || !primitives ? "BAD" : "ok");
        fflush(stdout);
        bad += wrong || !primitives;
    }
}

int main(int argc, char **argv) {
    last = argc > 1 && !strcmp(argv[1], "last");
    alarm(60);
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = queue ? [dev newLibraryWithSource:source options:nil error:&error] : nil;
        MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
        r.vertexFunction = [library newFunctionWithName:@"v"];
        r.fragmentFunction = [library newFunctionWithName:@"f"];
        r.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Uint;
        pipeline = library ? [dev newRenderPipelineStateWithDescriptor:r error:&error] : nil;
        if (!pipeline) return printf("FLAT NOT RUN: %s\n", error.localizedDescription.UTF8String), 2;
        printf("%s; which corner of each primitive gave the flat values:\n", dev.name.UTF8String);
        const MTLIndexType u16 = MTLIndexTypeUInt16, u32 = MTLIndexTypeUInt32;
        // four triangles, the second and fourth the other way round
        static const Spot list[12] = {{8, 8},  {56, 8},  {8, 56},  {72, 8},  {72, 56},  {120, 8},
                                      {8, 72}, {56, 72}, {8, 120}, {72, 72}, {72, 120}, {120, 72}};
        check("triangle", MTLPrimitiveTypeTriangle, list, 3, NULL, 0, u16);
        check("triangles", MTLPrimitiveTypeTriangle, list, 12, NULL, 0, u16);
        static const uint32_t turned[12] = {2, 0, 1, 5, 4, 3, 7, 8, 6, 9, 10, 11};
        check("indexed triangles", MTLPrimitiveTypeTriangle, list, 12, turned, 12, u16);
        check("indexed triangles, 32 bit", MTLPrimitiveTypeTriangle, list, 12, turned, 12, u32);
        static const Spot band[8] = {{8, 20},  {8, 100},  {44, 20},  {44, 100},
                                     {80, 20}, {80, 100}, {116, 20}, {116, 100}};
        check("triangle strip", MTLPrimitiveTypeTriangleStrip, band, 8, NULL, 0, u16);
        static const uint32_t back[8] = {7, 6, 5, 4, 3, 2, 1, 0};
        check("indexed triangle strip", MTLPrimitiveTypeTriangleStrip, band, 8, back, 8, u16);
        static const uint32_t cut[8] = {1, 0, 3, 2, UINT32_MAX, 7, 6, 5};
        check("strip that restarts", MTLPrimitiveTypeTriangleStrip, band, 8, cut, 8, u16);
        check("the same with 32 bit", MTLPrimitiveTypeTriangleStrip, band, 8, cut, 8, u32);
        check("lines", MTLPrimitiveTypeLine, band, 8, NULL, 0, u16);
        check("indexed lines", MTLPrimitiveTypeLine, band, 8, back, 8, u16);
        check("line strip", MTLPrimitiveTypeLineStrip, band, 8, NULL, 0, u16);
        check("indexed line strip", MTLPrimitiveTypeLineStrip, band, 8, back, 8, u32);
        check("line strip that restarts", MTLPrimitiveTypeLineStrip, band, 8, cut, 8, u16);
    }
    puts(bad ? "FLAT FAIL" : "FLAT PASS");
    return bad != 0;
}
