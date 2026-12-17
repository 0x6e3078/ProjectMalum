// Run the same Metal program on a Mac and on the Pi. No display or window needed.
// xcrun clang -O2 -fobjc-arc pressure.m -framework Metal -framework Foundation -o pressure
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <time.h>

// The larger program stresses allocation without increasing the pixel count.
#ifdef PRESSURE_LARGE
enum { Width = 32, Count = 640 };
#else
enum { Width = 32, Count = 192 };
#endif

// Use all intermediate values twice, with a dependency on the final reduction
// between the uses. This keeps them live simultaneously across a branch.
static NSString *program(void) {
    NSMutableString *s = [NSMutableString stringWithString:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "vertex float4 triangle(uint i [[vertex_id]]) {"
         " return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
         "fragment float4 pressure(float4 p [[position]], constant uint *data [[buffer(0)]]) {"
         " uint a = uint(p.x) + 32u * uint(p.y);\n"];
    for (unsigned i = 0; i < Count; ++i)
        [s appendFormat:@"uint v%u = (a ^ data[%u]) * 16777619u; a = v%u ^ (v%u >> 13);\n", i, i, i, i];
    [s appendString:@"if (a & 1u) {\n"];
    for (unsigned i = 0; i < Count; ++i)
        [s appendFormat:@"a = (a + v%u) * 33u; a ^= a >> 11;\n", i];
    [s appendString:@"} else {\n"];
    for (unsigned i = Count; i-- > 0;)
        [s appendFormat:@"a = (a ^ v%u) * 129u; a ^= a >> 7;\n", i];
    [s appendString:@"} return float4((uint4(a >> 16, a >> 8, a, a >> 24) & 255u)) / 255.0f; }"];
    return s;
}

static uint32_t reference(uint32_t a, const uint32_t *data) {
    uint32_t v[Count];
    for (unsigned i = 0; i < Count; ++i) {
        v[i] = (a ^ data[i]) * 16777619u;
        a = v[i] ^ (v[i] >> 13);
    }
    if (a & 1u) {
        for (unsigned i = 0; i < Count; ++i) {
            a = (a + v[i]) * 33u;
            a ^= a >> 11;
        }
    } else {
        for (unsigned i = Count; i-- > 0;) {
            a = (a ^ v[i]) * 129u;
            a ^= a >> 7;
        }
    }
    return a;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 1;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLLibrary> lib = [device newLibraryWithSource:program() options:nil error:&error];
        if (!lib) { NSLog(@"%@", error); return 1; }
        MTLRenderPipelineDescriptor *pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = [lib newFunctionWithName:@"triangle"];
        pipeline.fragmentFunction = [lib newFunctionWithName:@"pressure"];
        pipeline.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:pipeline error:&error];
        if (!state) { NSLog(@"%@", error); return 1; }
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:Width height:Width mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> output = [device newTextureWithDescriptor:desc];
        if (!queue || !output) return 1;
        for (unsigned run = 0; run < 2; ++run) {
            uint32_t data[Count], pixels[Width * Width] = {0};
            for (unsigned i = 0; i < Count; ++i)
                data[i] = i * 0x9e3779b9u + run;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = output;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:state];
            [enc setFragmentBytes:data length:sizeof(data) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@", cb.error); return 1; }
            [output getBytes:pixels bytesPerRow:Width * 4 fromRegion:MTLRegionMake2D(0, 0, Width, Width) mipmapLevel:0];
            double ms = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e6;
            uint32_t hash = 0;
            unsigned errors = 0;
            for (unsigned i = 0; i < Width * Width; ++i) {
                hash = hash * 31 + pixels[i];
                errors += pixels[i] != reference(i, data);
            }
            printf("%s %s %.1f ms digest %08x mismatches %u\n", device.name.UTF8String,
                   run ? "redraw" : "compile and draw", ms, hash, errors);
            if (errors) return 1;
            start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        }
    }
    return 0;
}
