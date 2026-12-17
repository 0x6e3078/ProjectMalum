// Reuse a single pipeline for two views of identical backing storage.
// The vertex stage reads the red channel, the fragment only forwards it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 position [[position]]; float r; };\n"
     "vertex V paint(uint i [[vertex_id]], texture2d<float, access::read> src [[texture(0)]]) {\n"
     " float2 p = float2((i<<1)&2u, i&2u)*2.0f-1.0f;\n"
     " V o; o.position=float4(p,0,1); o.r=src.read(uint2(0)).r; return o; }\n"
     "fragment float4 tint(V i [[stage_in]]) { return float4(i.r,0,0,1); }\n";

static bool draw(id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipeline,
                 id<MTLTexture> tex, id<MTLTexture> dst, unsigned expected) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!enc) return false;
    [enc setRenderPipelineState:pipeline];
    [enc setVertexTexture:tex atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        NSLog(@"draw failed %@", cb.error);
        return false;
    }
    uint8_t bytes[8 * 8 * 4] = {0};
    [dst getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    unsigned errors = 0;
    for (unsigned i = 0; i < sizeof(bytes); i += 4)
        errors += bytes[i] != expected || bytes[i+1] || bytes[i+2] || bytes[i+3] != 255;
    printf("expected %u got %u wrong %u/64\n", expected, bytes[0], errors);
    return !errors;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&err];
        if (!lib) { NSLog(@"library %@", err); return 1; }
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:8 height:8 mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> dst = [dev newTextureWithDescriptor:d];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> src = [dev newTextureWithDescriptor:d];
        const uint8_t color[] = {17, 0, 221, 255};
        [src replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:color bytesPerRow:4];
        MTLTextureSwizzleChannels swap = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue,
            MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha);
        id<MTLTexture> view = [src newTextureViewWithPixelFormat:d.pixelFormat textureType:MTLTextureType2D
                                    levels:NSMakeRange(0,1) slices:NSMakeRange(0,1) swizzle:swap];
        if (!view || !dst) return 2;
        bool ok = true;
        for (unsigned order = 0; order < 2; ++order) {
            MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
            desc.colorAttachments[0].pixelFormat = dst.pixelFormat;
            desc.vertexFunction = [lib newFunctionWithName:@"paint"];
            desc.fragmentFunction = [lib newFunctionWithName:@"tint"];
            if (!desc.vertexFunction || !desc.fragmentFunction) return 3;
            id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
            if (!pipeline) { NSLog(@"pipeline %@", err); return 4; }
            for (unsigned n = 0; n < 3; ++n) {
                bool reversed = (order + n) & 1;
                ok &= draw(queue, pipeline, reversed ? view : src, dst, reversed ? 221 : 17);
            }
        }
        return ok ? 0 : 5;
    }
}
