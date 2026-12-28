// Compare queued renders and compute with a CPU reference on either GPU.
// Build with -fobjc-arc -framework Metal -framework Foundation -framework IOKit.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include "../../drivers/v3d71/v3d_jobs.h"

static NSString *program =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 triangle(uint i [[vertex_id]]) {"
     " return float4(i==1?3.f:-1.f, i==2?3.f:-1.f, 0.f, 1.f); }\n"
     "fragment float4 paint(float4 p [[position]], constant uint &seed [[buffer(0)]]) {"
     " uint x = uint(p.x) + 37u*uint(p.y) + seed;"
     " return float4(float(x & 255u)/255.f,0.f,0.f,1.f); }\n"
     "kernel void mixBytes(device const uint2 *bytes [[buffer(0)]], device int4 *out [[buffer(1)]],"
     " uint i [[thread_position_in_grid]]) {"
     " uint2 v = bytes[i]; int u=0, s=0, m=0;\n"
     " #pragma clang loop unroll(full)\n"
     " for (uint j=0;j<4;j++) {"
     "  int a=int((v.x>>(8*j))&255u), b=int((v.y>>(8*j))&255u);"
     "  int sa=int(v.x<<(24-8*j))>>24, sb=int(v.y<<(24-8*j))>>24;"
     "  u+=a*b; s+=sa*sb; m+=sa*b;"
     " } out[i] = int4(u,s,m,int(i)); }\n"
     "kernel void sampleImage(texture2d<float, access::read> src [[texture(0)]],"
     " device uint *out [[buffer(0)]],uint i [[thread_position_in_grid]]) {"
     " out[i]=uint(src.read(uint2(i%src.get_width(),i/src.get_width())).r*255.f+0.5f); }\n";

static io_connect_t connection;
static uint64_t pairs(void) {
    uint64_t stats[MALUM_QUEUE_WORDS] = {};
    uint32_t n = MALUM_QUEUE_WORDS;
    if (connection && IOConnectCallScalarMethod(connection, MALUM_QUERY_QUEUE, NULL, 0, stats, &n)
            == KERN_SUCCESS && n == MALUM_QUEUE_WORDS)
        return stats[MALUM_QUEUE_PAIRED];
    return 0;
}

enum { Width = 512, Count = 1024, Images = 4, Repeats = 16 };
static unsigned checkDots(const uint32_t *p, const int *actual, unsigned count) {
    unsigned errors = 0;
    for (unsigned i=0;i<count;++i) {
        int u=0, si=0, m=0;
        for (unsigned j=0;j<4;++j) {
            int a=(p[2*i]>>(8*j))&255,b=(p[2*i+1]>>(8*j))&255;
            u+=a*b; si+=(int8_t)a*(int8_t)b; m+=(int8_t)a*b;
        }
        if (actual[4*i]!=u || actual[4*i+1]!=si || actual[4*i+2]!=m || actual[4*i+3]!=(int)i) {
            if (!errors)
                fprintf(stderr, "input %08x %08x lane %u expected UU/SS/SU/index %d %d %d %u got %d %d %d %d\n",
                        p[2*i],p[2*i+1],i,u,si,m,i,actual[4*i],actual[4*i+1],actual[4*i+2],actual[4*i+3]);
            ++errors;
        }
    }
    return errors;
}

// Separate byte arithmetic from the pixel workload. Time encoding through
// completion and check all three signedness combinations after each dispatch.
static int dotTest(id<MTLDevice> d, id<MTLCommandQueue> q, id<MTLComputePipelineState> mix) {
    const unsigned n = 1u << 18;
    id<MTLBuffer> data = [d newBufferWithLength:n*8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> dots = [d newBufferWithLength:n*16 options:MTLResourceStorageModeShared];
    if (!data || !dots) return 1;
    unsigned errors = 0;
    uint64_t elapsed = 0;
    for (unsigned r = 0; r <= Repeats; ++r) @autoreleasepool {
        uint32_t *p = data.contents;
        for (unsigned i=0; i<n*2; ++i) p[i] = (i+r*3019)*2654435761u;
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
        [c setComputePipelineState:mix];
        [c setBuffer:data offset:0 atIndex:0];
        [c setBuffer:dots offset:0 atIndex:1];
        [c dispatchThreadgroups:MTLSizeMake(n/16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
        [c endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (r) elapsed += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"Command %@",cb.error); return 2; }
        errors += checkDots(p, dots.contents, n);
    }
    printf("%s: %u mismatches, %.3f ms per %u packed triples\n",
           d.name.UTF8String,errors,elapsed/1e6/Repeats,n);
    return errors != 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [d newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:program options:nil error:&err];
        if (!lib) { NSLog(@"Metal library %@", err); return 1; }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"triangle"];
        pd.fragmentFunction = [lib newFunctionWithName:@"paint"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> paint = [d newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLComputePipelineState> mix = [d newComputePipelineStateWithFunction:
            [lib newFunctionWithName:@"mixBytes"] error:&err];
        id<MTLComputePipelineState> sample = [d newComputePipelineStateWithFunction:
            [lib newFunctionWithName:@"sampleImage"] error:&err];
        if (!paint || !mix || !sample) { NSLog(@"Pipeline %@", err); return 1; }
        if (argc == 2 && !strcmp(argv[1], "--dots")) return dotTest(d,q,mix);
        if (argc != 1) return 1;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatRGBA8Unorm width:Width height:Width mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> tex[Images];
        for (int j=0; j<Images; j++) if (!(tex[j] = [d newTextureWithDescriptor:td])) return 1;
        id<MTLBuffer> data = [d newBufferWithLength:Count*8 options:MTLResourceStorageModeShared];
        id<MTLBuffer> dots = [d newBufferWithLength:Count*16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> samples = [d newBufferWithLength:Count*4 options:MTLResourceStorageModeShared];
        if (!data || !dots || !samples) return 1;
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault,
            IOServiceMatching("MalumV3DAccelerator"));
        if (s) {
            IOServiceOpen(s, mach_task_self(), 0, &connection);
            IOObjectRelease(s);
        }
        uint32_t *pixels = malloc(Width*Width*4);
        if (!pixels) return 1;
        unsigned errors=0;
        uint64_t before=pairs(), elapsed=0;
        for (unsigned r=0; r<=Repeats; ++r) @autoreleasepool {
            uint32_t *p=data.contents;
            for (unsigned i=0;i<Count*2;i++) p[i]=(i+r*3019)*2654435761u;
            uint64_t start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            id<MTLCommandBuffer> cb=[q commandBuffer];
            for (unsigned j=0;j<Images;++j) {
                MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture=tex[j];
                pass.colorAttachments[0].loadAction=MTLLoadActionDontCare;
                pass.colorAttachments[0].storeAction=MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e=[cb renderCommandEncoderWithDescriptor:pass];
                [e setRenderPipelineState:paint];
                unsigned seed=11*r+59*j;
                [e setFragmentBytes:&seed length:4 atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e endEncoding];
            }
            id<MTLComputeCommandEncoder> c=[cb computeCommandEncoder];
            [c setComputePipelineState:mix];
            [c setBuffer:data offset:0 atIndex:0];
            [c setBuffer:dots offset:0 atIndex:1];
            [c dispatchThreadgroups:MTLSizeMake(Count/16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [c endEncoding];
            c=[cb computeCommandEncoder];
            [c setComputePipelineState:sample];
            [c setBuffer:samples offset:0 atIndex:0];
            [c setTexture:tex[Images-1] atIndex:0];
            [c dispatchThreadgroups:MTLSizeMake(Count/16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [c endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            if (cb.status!=MTLCommandBufferStatusCompleted) { NSLog(@"Command %@",cb.error); return 2; }
            if (r) elapsed+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start;
            for (unsigned j=0;j<Images;++j) {
                [tex[j] getBytes:pixels bytesPerRow:4*Width fromRegion:MTLRegionMake2D(0,0,Width,Width) mipmapLevel:0];
                for (unsigned i=0;i<Width*Width;++i) {
                    unsigned red=(i%Width+37*(i/Width)+11*r+59*j)&255;
                    errors+=pixels[i]!=(0xff000000u|red);
                    if (j==Images-1 && i<Count) errors+=((uint32_t *)samples.contents)[i]!=red;
                }
            }
            errors += checkDots(p, dots.contents, Count);
        }
        printf("%s: %u mismatches, %llu render/compute pairs, %.3f ms per warm command buffer\n",
               d.name.UTF8String,errors,(unsigned long long)(pairs()-before),elapsed/1e6/Repeats);
        if (connection) IOServiceClose(connection);
        free(pixels);
        return errors!=0;
    }
}
