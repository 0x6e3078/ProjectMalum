// Run against the active Metal device. Every level has a distinct red
// channel. Check both the returned data and the view's original metadata.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "#define ARGS texture2d<float, access::read> t [[texture(0)]], device float4 *o [[buffer(0)]], constant uint& n [[buffer(1)]]\n"
     "#define R(l) t.read(uint2(0), (l)).r\n"
     "#define OUT(a,b) *o = float4(a,b,float(t.get_num_mip_levels()),float(t.get_width()))\n"
     "kernel void base(ARGS) { OUT(R(0u),R(0u)); }\n"
     "kernel void mixed(ARGS) { OUT(R(0u),R(1u)); }\n"
     "kernel void reverse_order(ARGS) { OUT(R(1u),R(0u)); }\n"
     "kernel void dynamic_level(ARGS) { OUT(R(n),R(0u)); }\n";

static void fill(id<MTLTexture> tex, unsigned level, uint8_t red) {
    uint8_t bytes[8 * 8 * 4] = {0};
    NSUInteger width = tex.width >> level;
    for (unsigned i = 0; i < width * width; i++) bytes[i * 4] = red;
    [tex replaceRegion:MTLRegionMake2D(0, 0, width, width) mipmapLevel:level
              withBytes:bytes bytesPerRow:4 * width];
}

static bool check(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline, id<MTLTexture> tex,
                  unsigned n, unsigned a, unsigned b, unsigned levels, unsigned width) {
    id<MTLBuffer> result = [queue.device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!result || !pipeline || !enc || !tex) return false;
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:result offset:0 atIndex:0];
    [enc setBytes:&n length:sizeof(n) atIndex:1];
    [enc setTexture:tex atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSLog(@"dispatch failed %@", cb.error);
        return false;
    }
    const float *v = result.contents;
    printf("levels %.0f width %.0f red %.0f %.0f\n", v[2], v[3], 255*v[0], 255*v[1]);
    return fabsf(255*v[0]-a) < 0.5f && fabsf(255*v[1]-b) < 0.5f && v[2] == levels && v[3] == width;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [device newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
        if (!lib) { NSLog(@"library %@", err); return 1; }
        id<MTLComputePipelineState> pipelines[4];
        unsigned count = 0;
        for (NSString *name in @[@"base", @"mixed", @"reverse_order", @"dynamic_level"]) {
            id<MTLFunction> fn = [lib newFunctionWithName:name];
            if (!fn) return 2;
            pipelines[count] = [device newComputePipelineStateWithFunction:fn error:&err];
            if (!pipelines[count++]) { NSLog(@"pipeline %@", err); return 3; }
        }
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:8 height:8 mipmapped:YES];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        d.storageMode = MTLStorageModeShared;
        d.mipmapLevelCount = 3;
        id<MTLTexture> t = [device newTextureWithDescriptor:d];
        if (!t) return 4;
        fill(t, 0, 17); fill(t, 1, 83); fill(t, 2, 221);
        bool ok = check(q,pipelines[0],t,0,17,17,3,8);
        ok &= check(q,pipelines[0],t,0,17,17,3,8);
        ok &= check(q,pipelines[1],t,0,17,83,3,8);
        ok &= check(q,pipelines[2],t,0,83,17,3,8);
        ok &= check(q,pipelines[3],t,0,17,17,3,8);
        ok &= check(q,pipelines[3],t,2,221,17,3,8);
        id<MTLTexture> view = [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2D
                                                        levels:NSMakeRange(1,2) slices:NSMakeRange(0,1)];
        ok &= check(q,pipelines[0],view,0,83,83,2,4);
        fill(t,1,155);
        ok &= check(q,pipelines[0],view,0,155,155,2,4);
        ok &= check(q,pipelines[1],t,0,17,155,3,8);
        puts(ok ? "PASS compute levels" : "FAIL compute levels");
        return ok ? 0 : 5;
    }
}
