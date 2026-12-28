// Read a single private mip chain through alternating Metal sampler views.
// Check the actual colors and count transfers on V3D. No screen required.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#include "../../drivers/v3d71/v3d_jobs.h"

static NSString *source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 cover(uint i [[vertex_id]]) {"
     " return float4(i==1?3.f:-1.f, i==2?3.f:-1.f, 0.f, 1.f); }\n"
     "fragment float4 paint(constant uint &red [[buffer(0)]]) {"
     " return float4(float(red)/255.f,0.f,0.f,1.f); }\n"
     "kernel void readMip(texture2d<float> image [[texture(0)]], sampler s [[sampler(0)]],"
     " device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {"
     " out[i]=uint(image.sample(s,float2(0.5f),level(float(i&3u))).r*255.f+0.5f); }\n";

static uint64_t transfers(io_connect_t connection) {
    MalumGpuInfo info = {0};
    size_t bytes = sizeof(info);
    if (!connection || IOConnectCallStructMethod(connection, MALUM_GPU_INFO,
        NULL, 0, &info, &bytes) != KERN_SUCCESS || bytes != sizeof(info)) return 0;
    return info.tfu_jobs;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [d newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&err];
        if (!lib) { NSLog(@"%@", err); return 1; }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"cover"];
        pd.fragmentFunction = [lib newFunctionWithName:@"paint"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> paint = [d newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLComputePipelineState> read = [d newComputePipelineStateWithFunction:
            [lib newFunctionWithName:@"readMip"] error:&err];
        if (!paint || !read) { NSLog(@"%@", err); return 1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
            MTLPixelFormatRGBA8Unorm width:128 height:64 mipmapped:YES];
        td.mipmapLevelCount = 4;
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> tex = [d newTextureWithDescriptor:td];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
        id<MTLSamplerState> base = [d newSamplerStateWithDescriptor:sd];
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> full = [d newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> data = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
        if (!queue || !tex || !base || !full || !data) return 1;
        io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault,
            IOServiceMatching("MalumV3DAccelerator"));
        io_connect_t conn = 0;
        if (s) {
            IOServiceOpen(s, mach_task_self(), 0, &conn);
            IOObjectRelease(s);
        }
        uint64_t start = transfers(conn);
        unsigned colors[4] = {35,77,124,224}, errors = 0;
        for (unsigned step=0; step<9; ++step) @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (unsigned l=0; l<4; ++l) {
                if (step && !(step==3 && l==2) && !(step==5 && l==0)) continue;
                if (step) colors[l] += 13;
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = tex;
                pass.colorAttachments[0].level = l;
                pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:pass];
                [render setRenderPipelineState:paint];
                [render setFragmentBytes:&colors[l] length:4 atIndex:0];
                [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [render endEncoding];
            }
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:read];
            [enc setBuffer:data offset:0 atIndex:0];
            [enc setTexture:tex atIndex:0];
            [enc setSamplerState:step%2 ? base : full atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@",cb.error); return 2; }
            const uint32_t *p = data.contents;
            for (unsigned i=0; i<16; ++i) errors += p[i] != colors[step%2 ? 0 : i%4];
            printf("step %u: %u %u %u %u\n",step,p[0],p[1],p[2],p[3]);
        }
        if (conn) {
            printf("TFU jobs during test: %llu\n",(unsigned long long)(transfers(conn)-start));
            IOServiceClose(conn);
        }
        printf("%s: %u mismatches\n",d.name.UTF8String,errors);
        return errors != 0;
    }
}
