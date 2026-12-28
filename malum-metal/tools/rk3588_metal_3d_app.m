// SPDX-License-Identifier: MIT
// Standalone Metal 3D end-to-end verification tool for ROCK 5B (Mali-G610).
// Exercises Apple Metal.framework -> RavynRk3588Metal -> mfrp_mali -> Valhall silicon:
//   1. Clear + [[stage_in]] RGB triangle + UBO uniform buffer
//   2. Hardware Depth32Float (Less) + fixed-function SOVER alpha blending
//   3. Two-pass MTLLoadActionLoad preservation + MTLScissorRect
//   4. Framebuffer fetch [[color(0)]] (load_tile_pan)
//
// Build (macOS arm64):
//   clang -O2 -Wall -Wextra -Werror -fobjc-arc -arch arm64 \
//         -framework Metal -framework Foundation \
//         malum-metal/tools/rk3588_metal_3d_app.m -o build/malum-metal-rk3588/rk3588_metal_3d_app

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    float x, y, z;
    float r, g, b, a;
} Vertex;

static NSString *const kShaderSrc =
    @"#include <metal_stdlib>\n"
    @"using namespace metal;\n"
    @"struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
    @"struct VOut { float4 pos [[position]]; float4 col; };\n"
    @"struct Params { float4 scale; };\n"
    @"vertex VOut vs_main(VIn in [[stage_in]], constant Params &p [[buffer(1)]]) {\n"
    @"    VOut o; o.pos = float4(in.pos, 1.0); o.col = in.col * p.scale; return o;\n"
    @"}\n"
    @"fragment float4 fs_main(VOut in [[stage_in]]) { return in.col; }\n"
    @"vertex float4 vs_full(uint vid [[vertex_id]]) {\n"
    @"    float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);\n"
    @"    return float4(p, 0.0f, 1.0f);\n"
    @"}\n"
    @"fragment half4 fs_invert_fbfetch(half4 dst [[color(0)]]) {\n"
    @"    return half4(1.0h - dst.rgb, 1.0h);\n"
    @"}\n";

static int near_u8(uint8_t got, uint8_t exp, int tol) {
    return abs((int)got - (int)exp) <= tol;
}

static void read_px(id<MTLTexture> tex, uint32_t x, uint32_t y, uint8_t out[4]) {
    [tex getBytes:out bytesPerRow:4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
}

static id<MTLTexture> make_tex(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h,
                               MTLTextureUsage usage) {
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    d.usage = usage;
    return [dev newTextureWithDescriptor:d];
}

static int check_px(const char *tag, id<MTLTexture> tex, uint32_t x, uint32_t y,
                    uint8_t eb, uint8_t eg, uint8_t er, uint8_t ea, int tol) {
    uint8_t p[4] = {0, 0, 0, 0};
    read_px(tex, x, y, p);
    if (!near_u8(p[0], eb, tol) || !near_u8(p[1], eg, tol) ||
        !near_u8(p[2], er, tol) || !near_u8(p[3], ea, tol)) {
        fprintf(stderr, "FAIL %s @(%u,%u): got BGRA(%u,%u,%u,%u) exp(%u,%u,%u,%u) tol=%d\n",
                tag, x, y, p[0], p[1], p[2], p[3], eb, eg, er, ea, tol);
        return 0;
    }
    return 1;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "FAIL: MTLCreateSystemDefaultDevice returned nil\n");
            return 1;
        }
        printf("METAL DEVICE: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
        if (!lib) {
            fprintf(stderr, "FAIL: newLibraryWithSource: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        id<MTLFunction> vsMain = [lib newFunctionWithName:@"vs_main"];
        id<MTLFunction> fsMain = [lib newFunctionWithName:@"fs_main"];
        id<MTLFunction> vsFull = [lib newFunctionWithName:@"vs_full"];
        id<MTLFunction> fsInv  = [lib newFunctionWithName:@"fs_invert_fbfetch"];
        if (!vsMain || !fsMain || !vsFull || !fsInv) {
            fprintf(stderr, "FAIL: missing shader functions\n");
            return 1;
        }

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3;
        vd.attributes[0].offset = 0;
        vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4;
        vd.attributes[1].offset = 12;
        vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(Vertex);

        id<MTLCommandQueue> q = [dev newCommandQueue];
        const uint32_t W = 256, H = 256;

        // ---- Test 1: Clear + [[stage_in]] RGB Triangle + UBO scale ----
        {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vsMain;
            pd.fragmentFunction = fsMain;
            pd.vertexDescriptor = vd;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pso) {
                fprintf(stderr, "FAIL T1 PSO: %s\n", err.localizedDescription.UTF8String);
                return 1;
            }
            const Vertex tri[3] = {
                {-0.75f, -0.75f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f}, // bottom-left = red
                { 0.75f, -0.75f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f}, // bottom-right = green
                { 0.00f,  0.75f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f}, // top = blue
            };
            const float scale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ub = [dev newBufferWithBytes:scale length:sizeof(scale) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex(dev, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget);

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc setVertexBuffer:ub offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            int ok = 1;
            // Corner (10,10): clear color R=26 G=51 B=77 A=255
            ok &= check_px("T1 clear", rt, 10, 10, 77, 51, 26, 255, 2);
            // Near top vertex (128, 40) -> Metal +Y is top -> strongly blue
            ok &= check_px("T1 top-blue", rt, 128, 40, 235, 10, 10, 255, 20);
            // Center (128, 160) -> roughly balanced RGB
            uint8_t mid[4] = {0};
            read_px(rt, 128, 160, mid);
            if (mid[0] < 40 || mid[1] < 40 || mid[2] < 40 || mid[3] != 255) {
                fprintf(stderr, "FAIL T1 center @(128,160): got BGRA(%u,%u,%u,%u)\n",
                        mid[0], mid[1], mid[2], mid[3]);
                ok = 0;
            }
            if (!ok) return 1;
            printf("PASS Test 1: Metal 3D Clear + [[stage_in]] RGB triangle + UBO (center BGRA=%u,%u,%u,%u)\n",
                   mid[0], mid[1], mid[2], mid[3]);
        }

        // ---- Test 2: Depth32Float (Less) + SOVER Alpha Blending ----
        {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vsMain;
            pd.fragmentFunction = fsMain;
            pd.vertexDescriptor = vd;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pso) {
                fprintf(stderr, "FAIL T2 PSO: %s\n", err.localizedDescription.UTF8String);
                return 1;
            }

            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess;
            dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

            // 3 quads: RED @ z=0.5 (opaque), BLUE @ z=0.8 (behind -> rejected), GREEN @ z=0.2 (a=0.5 -> SOVER)
            const Vertex verts[18] = {
                // Quad 0: RED z=0.5
                {-0.6f, -0.6f, 0.5f, 1, 0, 0, 1}, { 0.6f, -0.6f, 0.5f, 1, 0, 0, 1}, { 0.6f,  0.6f, 0.5f, 1, 0, 0, 1},
                {-0.6f, -0.6f, 0.5f, 1, 0, 0, 1}, { 0.6f,  0.6f, 0.5f, 1, 0, 0, 1}, {-0.6f,  0.6f, 0.5f, 1, 0, 0, 1},
                // Quad 1: BLUE z=0.8 (should be occluded by RED!)
                {-0.6f, -0.6f, 0.8f, 0, 0, 1, 1}, { 0.6f, -0.6f, 0.8f, 0, 0, 1, 1}, { 0.6f,  0.6f, 0.8f, 0, 0, 1, 1},
                {-0.6f, -0.6f, 0.8f, 0, 0, 1, 1}, { 0.6f,  0.6f, 0.8f, 0, 0, 1, 1}, {-0.6f,  0.6f, 0.8f, 0, 0, 1, 1},
                // Quad 2: 50% GREEN z=0.2 (in front -> blends over RED: R=128 G=128 B=0 A=255)
                {-0.3f, -0.3f, 0.2f, 0, 1, 0, 0.5f}, { 0.3f, -0.3f, 0.2f, 0, 1, 0, 0.5f}, { 0.3f,  0.3f, 0.2f, 0, 1, 0, 0.5f},
                {-0.3f, -0.3f, 0.2f, 0, 1, 0, 0.5f}, { 0.3f,  0.3f, 0.2f, 0, 1, 0, 0.5f}, {-0.3f,  0.3f, 0.2f, 0, 1, 0, 0.5f},
            };
            const float scale[4] = {1, 1, 1, 1};
            id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ub = [dev newBufferWithBytes:scale length:sizeof(scale) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex(dev, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget);
            id<MTLTexture> ds = make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.depthAttachment.texture = ds;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 1.0;

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setDepthStencilState:dss];
            [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc setVertexBuffer:ub offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            int ok = 1;
            ok &= check_px("T2 bg", rt, 10, 10, 0, 0, 0, 255, 1);
            ok &= check_px("T2 red-occludes-blue", rt, 64, 64, 0, 0, 255, 255, 2);
            ok &= check_px("T2 green-over-red", rt, 128, 128, 0, 128, 128, 255, 2);
            if (!ok) return 1;
            printf("PASS Test 2: Depth32Float (Less) + SOVER alpha blend exact\n");
        }

        // ---- Test 3: Two-pass MTLLoadActionLoad + MTLScissorRect ----
        {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vsMain;
            pd.fragmentFunction = fsMain;
            pd.vertexDescriptor = vd;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pso) return 1;

            const Vertex yellow[6] = {
                {-1, -1, 0, 1, 1, 0, 1}, {1, -1, 0, 1, 1, 0, 1}, {1, 1, 0, 1, 1, 0, 1},
                {-1, -1, 0, 1, 1, 0, 1}, {1,  1, 0, 1, 1, 0, 1}, {-1, 1, 0, 1, 1, 0, 1},
            };
            const float scale[4] = {1, 1, 1, 1};
            id<MTLBuffer> vb = [dev newBufferWithBytes:yellow length:sizeof(yellow) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ub = [dev newBufferWithBytes:scale length:sizeof(scale) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex(dev, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget);

            // Pass 1: Clear to teal (R=0, G=128, B=191, A=255)
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = rt;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.5, 0.75, 1.0);

            id<MTLCommandBuffer> cb1 = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc1 = [cb1 renderCommandEncoderWithDescriptor:rp1];
            [enc1 endEncoding];
            [cb1 commit];
            [cb1 waitUntilCompleted];

            // Pass 2: LoadActionLoad + scissor [96..160, 96..160] + fullscreen yellow
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt;
            rp2.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;

            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
            [enc2 setRenderPipelineState:pso];
            MTLScissorRect sc = {96, 96, 64, 64};
            [enc2 setScissorRect:sc];
            [enc2 setVertexBuffer:vb offset:0 atIndex:0];
            [enc2 setVertexBuffer:ub offset:0 atIndex:1];
            [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc2 endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];

            int ok = 1;
            ok &= check_px("T3 outer-preserved", rt, 20, 20, 191, 128, 0, 255, 2);
            ok &= check_px("T3 edge-preserved", rt, 95, 128, 191, 128, 0, 255, 2);
            ok &= check_px("T3 scissor-yellow", rt, 128, 128, 0, 255, 255, 255, 2);
            if (!ok) return 1;
            printf("PASS Test 3: Two-pass MTLLoadActionLoad + MTLScissorRect exact\n");
        }

        // ---- Test 4: Framebuffer Fetch [[color(0)]] ----
        {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vsFull;
            pd.fragmentFunction = fsInv;
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (!pso) {
                fprintf(stderr, "FAIL T4 PSO: %s\n", err.localizedDescription.UTF8String);
                return 1;
            }
            id<MTLTexture> rt = make_tex(dev, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget);

            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = rt;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.6, 1.0);
            id<MTLCommandBuffer> cb1 = [q commandBuffer];
            [[cb1 renderCommandEncoderWithDescriptor:rp1] endEncoding];
            [cb1 commit];
            [cb1 waitUntilCompleted];

            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt;
            rp2.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
            [enc2 setRenderPipelineState:pso];
            [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc2 endEncoding];
            [cb2 commit];
            [cb2 waitUntilCompleted];

            // Expect inverted RGB: (0.8, 0.6, 0.4, 1.0) -> BGRA(102, 153, 204, 255)
            if (!check_px("T4 fbfetch-invert", rt, 128, 128, 102, 153, 204, 255, 3)) return 1;
            printf("PASS Test 4: Framebuffer fetch [[color(0)]] (load_tile_pan) exact\n");
        }

        printf("ALL 4 METAL 3D APP PIPELINE TESTS PASSED on %s!\n", dev.name.UTF8String);
        return 0;
    }
}
