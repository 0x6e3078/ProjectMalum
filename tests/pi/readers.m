// Compare three simultaneous readers of the same input with distinct inputs.
// A fourth draw overwrites the first input after reading one of the outputs.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <time.h>

enum { Side = 256, Readers = 3, Repeats = 32 };
static NSString *program =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 triangle(uint i [[vertex_id]]) {"
     " return float4(i==1?3.f:-1.f, i==2?3.f:-1.f, 0.f, 1.f); }\n"
     "fragment float4 readImage(float4 p [[position]], texture2d<float, access::read> src [[texture(0)]],"
     " constant uint &bias [[buffer(0)]], constant uint &step [[buffer(1)]]) {"
     " uint x=uint(src.read(uint2(p.xy)).r*255.f+0.5f)+bias+step;"
     " return float4(float(x&255u)/255.f,0.f,0.f,1.f); }\n"
     "kernel void sumImage(texture2d<float, access::read> src [[texture(0)]],"
     " constant uint &bias [[buffer(0)]], device uint *out [[buffer(1)]],"
     " uint i [[thread_position_in_grid]]) {"
     " out[i]=uint(src.read(uint2(i,0)).r*255.f+0.5f)+bias; }\n";

static void draw(id<MTLCommandBuffer> cb, id<MTLRenderPipelineState> pipeline, id<MTLTexture> src,
                 id<MTLTexture> dst, id<MTLBuffer> bias, unsigned step) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:pipeline];
    [e setFragmentTexture:src atIndex:0];
    [e setFragmentBuffer:bias offset:0 atIndex:0];
    [e setFragmentBytes:&step length:sizeof(step) atIndex:1];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [d newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:program options:nil error:&err];
        if (!lib) { NSLog(@"%@", err); return 1; }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"triangle"];
        pd.fragmentFunction = [lib newFunctionWithName:@"readImage"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [d newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!queue || !pipeline) { NSLog(@"%@", err); return 1; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatRGBA8Unorm width:Side height:Side mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> src[Readers], dst[Readers];
        id<MTLBuffer> bias[Readers];
        for (unsigned j = 0; j < Readers; ++j) {
            src[j] = [d newTextureWithDescriptor:td];
            dst[j] = [d newTextureWithDescriptor:td];
            bias[j] = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
            if (!src[j] || !dst[j] || !bias[j]) return 1;
        }
        static uint32_t pixels[Side * Side];
        const MTLRegion region = MTLRegionMake2D(0, 0, Side, Side);
        const char *names[] = {"distinct", "texture", "buffer", "both"};
        uint64_t encode[4] = {0}, total[4] = {0};
        unsigned errors[4] = {0};
        for (unsigned r = 0; r <= Repeats; ++r) {
            // Rotate the order so one case never runs exclusively at startup.
            for (unsigned n = 0; n < 4; ++n) @autoreleasepool {
                unsigned mode = (n+r)%4, seed = 29*r+7*n, add = 17+3*r;
                for (unsigned i = 0; i < Side*Side; ++i)
                    pixels[i] = 0xff000000u | ((i+seed)&255u);
                for (unsigned j = 0; j < Readers; ++j) {
                    [src[j] replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:4*Side];
                    *(uint32_t *)bias[j].contents = add;
                }
                uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                for (unsigned j = 0; j < Readers; ++j)
                    draw(cb, pipeline, src[(mode&1) ? 0 : j], dst[j], bias[(mode&2) ? 0 : j], j*23);
                uint64_t readers = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                draw(cb, pipeline, dst[0], src[0], bias[0], 91);
                [cb commit];
                [cb waitUntilCompleted];
                uint64_t done = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@",cb.error); return 2; }
                if (r) {
                    encode[mode] += readers-start;
                    total[mode] += done-start;
                }
                for (unsigned j = 0; j <= Readers; ++j) {
                    id<MTLTexture> image = j == Readers ? src[0] : dst[j];
                    [image getBytes:pixels bytesPerRow:4*Side fromRegion:region mipmapLevel:0];
                    unsigned red = seed+add+(j == Readers ? add+91 : j*23);
                    for (unsigned i = 0; i < Side*Side; ++i)
                        errors[mode] += pixels[i] != (0xff000000u | ((i+red)&255u));
                }
            }
        }
        unsigned failures = 0;
        for (unsigned mode = 0; mode < 4; ++mode) {
            printf("%s %s: %u mismatches, %.3f ms encoding readers, %.3f ms through completion\n",
                   d.name.UTF8String, names[mode], errors[mode], encode[mode]/1e6/Repeats, total[mode]/1e6/Repeats);
            failures += errors[mode];
        }
        // The first dispatch shares the draw's inputs. The second reads
        // its output and writes its former constant buffer. Check both
        // directions of the dependency outside the timing interval.
        id<MTLComputePipelineState> sum = [d newComputePipelineStateWithFunction:
            [lib newFunctionWithName:@"sumImage"] error:&err];
        id<MTLBuffer> result = [d newBufferWithLength:256 options:MTLResourceStorageModeShared];
        if (!sum || !result) { NSLog(@"%@", err); return 1; }
        for (unsigned i = 0; i < Side*Side; ++i) pixels[i] = 0xff000000u | (i&255u);
        [src[0] replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:4*Side];
        *(uint32_t *)bias[0].contents = 7;
        *(uint32_t *)bias[1].contents = 11;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        draw(cb, pipeline, src[0], dst[0], bias[0], 5);
        for (unsigned j = 0; j < 2; ++j) {
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setComputePipelineState:sum];
            [c setTexture:j ? dst[0] : src[0] atIndex:0];
            [c setBuffer:bias[j] offset:0 atIndex:0];
            [c setBuffer:j ? bias[0] : result offset:0 atIndex:1];
            [c dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [c endEncoding];
        }
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@",cb.error); return 2; }
        unsigned mixed = 0;
        const uint32_t *a = result.contents, *b = bias[0].contents;
        for (unsigned i = 0; i < 64; ++i)
            mixed += a[i] != i+7 || b[i] != i+23;
        printf("render and compute: %u mismatches\n", mixed);
        return (failures || mixed) ? 1 : 0;
    }
}
