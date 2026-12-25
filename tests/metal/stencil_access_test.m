#ifdef STENCIL_ACCESS_STANDIN
// libstencil.dylib: the accelerator stand-in of webgl_host_test.m. It draws nothing, but keeps what a job loads into
// the depth and stencil tile buffers, read from memory as the hardware does it.
#include <stdint.h>
#include "picture_model.h"
static void host_model(uint32_t method, const void *rec);
#define WEBGL_HOST_MODEL host_model
#include "webgl_host_test.m"
static uint8_t *pm_at(uint32_t va, uint32_t *left, uint32_t *base) {
    for (uint32_t i = 1; i < gBufs; i++)
        if (gBuf[i].mem && va >= gBuf[i].va && va - gBuf[i].va < gBuf[i].size) {
            *base = gBuf[i].va, *left = gBuf[i].size - (va - gBuf[i].va);
            return (uint8_t *)gBuf[i].mem + (va - gBuf[i].va);
        }
    return NULL;
}
static struct {
    uint32_t va, format, memory, rows;
    bool set;
} gLoad[2];
static void host_model(uint32_t method, const void *rec) {
    if (method != MALUM_SUBMIT_CL2 && method != MALUM_SUBMIT_CL) return;
    const MalumClJob *c = method == MALUM_SUBMIT_CL ? rec : &((const MalumQueuedCl *)rec)->cl;
    uint32_t left, base;
    const uint8_t *p = pm_at(c->rcl_start, &left, &base);
    for (uint32_t i = 0, len; p && i < c->rcl_end - c->rcl_start && (len = pm_length(p[i])); i += len) {
        if (p[i] != V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) continue;
        const uint8_t *g = pm_at(pm_word(p + i + 1), &left, &base);
        for (uint32_t k = 0, l; g && g[k] != V3D71_RETURN_FROM_SUB_LIST_opcode && (l = pm_length(g[k])); k += l) {
            if (g[k] != V3D71_LOAD_TILE_BUFFER_GENERAL_opcode) continue;
            struct V3D71_LOAD_TILE_BUFFER_GENERAL t;
            V3D71_LOAD_TILE_BUFFER_GENERAL_unpack(g + k, &t);
            if (t.buffer_to_load != Z && t.buffer_to_load != STENCIL) continue;
            const int s = t.buffer_to_load == STENCIL;
            gLoad[s].va = t.address, gLoad[s].format = t.input_image_format;
            gLoad[s].memory = t.memory_format, gLoad[s].rows = t.height_in_ub_or_stride, gLoad[s].set = true;
        }
    }
}
/* Where sample (x, y) of a UIF image of bytes is: 8 x 8 samples in a tile, 2 x 2 tiles in a block, columns of 4 blocks.
 * With XOR every other column swaps the halves of each 32 rows of blocks. */
static size_t uif_at(uint32_t x, uint32_t y, uint32_t rows, bool xor) {
    const uint32_t column = x / 64, row = xor&&column % 2 ? y / 16 ^ 16 : y / 16;
    return ((size_t)column * rows + row) * 1024 + x / 16 % 4 * 256 + (y / 8 % 2 * 2 + x / 8 % 2) * 64 + y % 8 * 8 + x % 8;
}
/* the plane the last pass loaded: bytes of stencil, or depth of 'cpp' bytes. False if it loaded none, or as something else */
__attribute__((visibility("default"))) bool stencil_access_loaded(int stencil, uint32_t cpp, uint32_t w, uint32_t h, void *out) {
    pthread_mutex_lock(&gLock);
    uint32_t left = 0, base;
    const uint8_t *m = gLoad[stencil].set ? pm_at(gLoad[stencil].va, &left, &base) : NULL;
    const uint32_t memory = gLoad[stencil].memory, rows = gLoad[stencil].rows;
    const bool raster = memory == V3D_MEMORY_FORMAT_RASTER, xor = memory == V3D_MEMORY_FORMAT_UIF_XOR;
    bool ok = m && gLoad[stencil].format == (stencil ? V3D_OUTPUT_IMAGE_FORMAT_S8 : cpp == 2 ? V3D_OUTPUT_IMAGE_FORMAT_D16 : V3D_OUTPUT_IMAGE_FORMAT_D32F) &&
              (raster || (stencil && (xor || memory == V3D_MEMORY_FORMAT_UIF_NO_XOR)));
    for (uint32_t y = 0; ok && y < h; y++)
        for (uint32_t x = 0; ok && x < w; x++) {
            const size_t at = raster ? (size_t)y * rows + x * cpp : uif_at(x, y, rows, xor);
            if (at + cpp > left)
                ok = false;
            else
                memcpy((uint8_t *)out + ((size_t)y * w + x) * cpp, m + at, cpp);
        }
    gLoad[0].set = gLoad[1].set = false;
    pthread_mutex_unlock(&gLock);
    return ok;
}
#else
// Stencil8, Depth16Unorm, Depth32Float and Depth32Float_Stencil8 textures filled, copied and read by an app hold what
// Metal says: replaceRegion, getBytes, blits from and to buffers and between textures, levels, slices and parts of an
// image down to a single texel; and a pass that loads them tests against the same values.
//   stencil_access_test BUNDLE    the plug-in on the stand-in (metal.sh)
//   stencil_access_test gpu       this machine's GPU, which draws: Apple's, or the Pi's with the plug-in installed
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach.h>
#ifdef STENCIL_ACCESS_HOST
extern id<MTLDevice> gWebGLHostDevice;
extern mach_port_t gWebGLHostAccelerator;
bool stencil_access_loaded(int stencil, uint32_t cpp, uint32_t w, uint32_t h, void *out);
#endif
static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static id<MTLLibrary> gLibrary;
static BOOL gStandin;
static int gCases, gWrong;
enum { S8 = 253, D16 = 250, D32 = 252, D32S8 = 260 };
enum { DEPTH, STENCIL };
static const uint8_t kStencil[16] = {0, 1, 2, 3, 7, 16, 31, 64, 85, 127, 128, 170, 192, 240, 254, 255};
typedef struct {
    NSUInteger x, y, w, h;
} Part;
static uint32_t value(int plane, NSUInteger x, NSUInteger y, unsigned salt) {
    return (uint32_t)(plane ? x * 7 + y * 13 + x * y / 5 + salt : x * 5 + y * 3 + x * y / 7 + salt * 3) & 15;
}
static size_t bytes_of(NSUInteger format, int plane) { return plane ? 1 : format == D16 ? 2 : 4; }
/* 16 depths that the format holds exactly */
static float depth(NSUInteger format, uint32_t v) { return (float)v / (format == D16 ? 15 : 16); }
static void put(NSUInteger format, int plane, uint8_t *at, uint32_t v) {
    const float f = depth(format, v);
    const uint16_t u = (uint16_t)(v * 4369);
    if (plane) *at = kStencil[v];
    else if (format == D16) memcpy(at, &u, 2);
    else memcpy(at, &f, 4);
}
static NSUInteger side(NSUInteger n, NSUInteger level) { return n >> level ?: 1; }
static BOOL has(NSUInteger format, int plane) { return format == D32S8 || (format == S8) == (plane == STENCIL); }
/* copies of a combined texture name the plane */
static MTLBlitOption option(NSUInteger format, int plane) {
    return format != D32S8 ? MTLBlitOptionNone : plane ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionDepthFromDepthStencil;
}

/* --- on the stand-in no kernel runs: the copies the plug-in dispatches are made here */
#ifdef STENCIL_ACCESS_HOST
static __unsafe_unretained id<MTLBuffer> gBound[2];
static NSUInteger gBoundAt[2];
static uint32_t gCopy[8];
static size_t gCopyBytes;
static void (*gSetBuffer)(id, SEL, id, NSUInteger, NSUInteger);
static void (*gSetBytes)(id, SEL, const void *, NSUInteger, NSUInteger);
static void (*gDispatch)(id, SEL, MTLSize, MTLSize);
static void set_buffer(id self, SEL s, id b, NSUInteger at, NSUInteger i) {
    if (i < 2) gBound[i] = b, gBoundAt[i] = at;
    gSetBuffer(self, s, b, at, i);
}
static void set_bytes(id self, SEL s, const void *p, NSUInteger n, NSUInteger i) {
    if (i == 2 && n == sizeof(gCopy)) memcpy(gCopy, p, n), gCopyBytes = n;
    gSetBytes(self, s, p, n, i);
}
static void dispatch(id self, SEL s, MTLSize threads, MTLSize group) {
    gDispatch(self, s, threads, group);
    if (!gCopyBytes || !gBound[0] || !gBound[1]) return;
    uint8_t *to = (uint8_t *)gBound[0].contents + gBoundAt[0] + gCopy[0];
    const uint8_t *from = (const uint8_t *)gBound[1].contents + gBoundAt[1] + gCopy[1];
    for (uint32_t y = 0; y < gCopy[3]; y++)
        memmove(to + (size_t)y * gCopy[4], from + (size_t)y * gCopy[5], gCopy[2]);
}
static void take(const char *name, IMP ours, void *theirs) {
    Method m = class_getInstanceMethod(objc_getClass("MalumV3DComputeCommandEncoder"), sel_registerName(name));
    *(IMP *)theirs = method_setImplementation(m, ours);
}
#endif

static void finish(id<MTLCommandBuffer> cb, char *why) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted && !why[0])
        snprintf(why, 200, "%s", cb.error.localizedDescription.UTF8String ?: "not completed");
}
static id<MTLTexture> texture(NSUInteger format, NSUInteger w, NSUInteger h) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
                                                                                width:w height:h mipmapped:NO];
    t.textureType = MTLTextureType2DArray, t.arrayLength = 3, t.mipmapLevelCount = 3;
    t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    t.storageMode = MTLStorageModeShared;
    return [gDevice newTextureWithDescriptor:t];
}
enum { BY_CPU, BY_BUFFER, BY_TEXTURE, WAYS };
static const char *const kIn[WAYS] = {"replaceRegion", "buffer to texture", "texture to texture"};
static const char *const kOut[WAYS] = {"pass", "getBytes", "texture to buffer"};
static NSMutableData *rows_of(NSUInteger format, int plane, Part p, unsigned salt, NSUInteger row) {
    NSMutableData *d = [NSMutableData dataWithLength:row * p.h];
    for (NSUInteger y = 0; y < p.h; y++)
        for (NSUInteger x = 0; x < p.w; x++)
            put(format, plane, (uint8_t *)d.mutableBytes + y * row + x * bytes_of(format, plane),
                value(plane, p.x + x, p.y + y, salt));
    return d;
}
/* the values value(.., salt) into part p of a level and slice */
static void fill(id<MTLTexture> t, int plane, NSUInteger level, NSUInteger slice, Part p, unsigned salt, int way, char *why) {
    const NSUInteger format = t.pixelFormat, row = (p.w + (p.w & 1 ? 3 : 0)) * bytes_of(format, plane);
    NSData *d = rows_of(format, plane, p, salt, row);
    if (way == BY_CPU) {
        [t replaceRegion:MTLRegionMake2D(p.x, p.y, p.w, p.h) mipmapLevel:level slice:slice withBytes:d.bytes
             bytesPerRow:row bytesPerImage:0];
        return;
    }
    id<MTLBuffer> b = [gDevice newBufferWithLength:256 + d.length options:MTLResourceStorageModeShared];
    memcpy((uint8_t *)b.contents + 256, d.bytes, d.length);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:b sourceOffset:256 sourceBytesPerRow:row sourceBytesPerImage:row * p.h
           sourceSize:MTLSizeMake(p.w, p.h, 1) toTexture:t destinationSlice:slice destinationLevel:level
    destinationOrigin:MTLOriginMake(p.x, p.y, 0) options:option(format, plane)];
    [e endEncoding];
    finish(cb, why);
}
/* from another texture's other slice, where the part lies two columns and one row further */
static void fill_from_texture(id<MTLTexture> t, NSUInteger level, NSUInteger slice, Part p, unsigned salt, char *why) {
    const NSUInteger format = t.pixelFormat, from = (slice + 1) % 3;
    id<MTLTexture> s = texture(format, t.width + (4u << level), t.height + (4u << level));
    for (int plane = 0; plane < 2; plane++) {
        if (!has(format, plane)) continue;
        const NSUInteger row = p.w * bytes_of(format, plane);
        NSData *d = rows_of(format, plane, p, salt, row);
        id<MTLBuffer> b = [gDevice newBufferWithBytes:d.bytes length:d.length options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row * p.h
               sourceSize:MTLSizeMake(p.w, p.h, 1) toTexture:s destinationSlice:from destinationLevel:level
        destinationOrigin:MTLOriginMake(p.x + 2, p.y + 1, 0) options:option(format, plane)];
        [e endEncoding];
        finish(cb, why);
    }
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:s sourceSlice:from sourceLevel:level sourceOrigin:MTLOriginMake(p.x + 2, p.y + 1, 0)
            sourceSize:MTLSizeMake(p.w, p.h, 1) toTexture:t destinationSlice:slice destinationLevel:level
     destinationOrigin:MTLOriginMake(p.x, p.y, 0)];
    [e endEncoding];
    finish(cb, why);
}

static NSString *const kSource =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
     "struct D { float4 c [[color(0)]]; float d [[depth(any)]]; };\n"
     "fragment float4 fs(constant float2 &k [[buffer(0)]]) { return float4(k.x); }\n"
     "fragment D fd(constant float2 &k [[buffer(0)]]) { D o; o.c = float4(k.x); o.d = k.y; return o; }\n";
/* Which of the 16 values each pixel has, by 16 draws that pass where it is equal; 255: none. */
static void draw(id<MTLTexture> t, int plane, NSUInteger level, NSUInteger slice, uint8_t *index, char *why) {
    const NSUInteger format = t.pixelFormat, w = side(t.width, level), h = side(t.height, level);
    MTLTextureDescriptor *c = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                width:w height:h mipmapped:NO];
    c.usage = MTLTextureUsageRenderTarget, c.storageMode = MTLStorageModeShared;
    id<MTLTexture> out = [gDevice newTextureWithDescriptor:c];
    MTLRenderPipelineDescriptor *r = [MTLRenderPipelineDescriptor new];
    r.vertexFunction = [gLibrary newFunctionWithName:@"v"];
    r.fragmentFunction = [gLibrary newFunctionWithName:plane ? @"fs" : @"fd"];
    r.colorAttachments[0].pixelFormat = MTLPixelFormatR8Unorm;
    if (format != S8) r.depthAttachmentPixelFormat = (MTLPixelFormat)format;
    if (format == S8 || format == D32S8) r.stencilAttachmentPixelFormat = (MTLPixelFormat)format;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [gDevice newRenderPipelineStateWithDescriptor:r error:&error];
    if (!pipeline) {
        snprintf(why, 200, "pipeline: %s", error.localizedDescription.UTF8String);
        return;
    }
    MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new];
    MTLStencilDescriptor *equal = [MTLStencilDescriptor new];
    equal.stencilCompareFunction = MTLCompareFunctionEqual;
    if (plane) z.frontFaceStencil = z.backFaceStencil = equal;
    else z.depthCompareFunction = MTLCompareFunctionEqual;
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = out;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 1, 1);
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (format != S8)
        p.depthAttachment.texture = t, p.depthAttachment.level = level, p.depthAttachment.slice = slice,
        p.depthAttachment.loadAction = MTLLoadActionLoad, p.depthAttachment.storeAction = MTLStoreActionStore;
    if (format == S8 || format == D32S8)
        p.stencilAttachment.texture = t, p.stencilAttachment.level = level, p.stencilAttachment.slice = slice,
        p.stencilAttachment.loadAction = MTLLoadActionLoad, p.stencilAttachment.storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:p];
    [e setRenderPipelineState:pipeline];
    [e setDepthStencilState:[gDevice newDepthStencilStateWithDescriptor:z]];
    for (uint32_t i = 0; i < 16; i++) {
        const float k[2] = {(float)i / 255, depth(format, i)};
        [e setFragmentBytes:k length:sizeof(k) atIndex:0];
        if (plane) [e setStencilReferenceValue:kStencil[i]];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [e endEncoding];
    finish(cb, why);
#ifdef STENCIL_ACCESS_HOST
    if (gStandin) { /* the values the pass loaded */
        NSMutableData *m = [NSMutableData dataWithLength:w * h * bytes_of(format, plane)];
        if (!stencil_access_loaded(plane, (uint32_t)bytes_of(format, plane), (uint32_t)w, (uint32_t)h, m.mutableBytes)) snprintf(why, 200, "the pass loaded nothing");
        for (NSUInteger i = 0; i < w * h; i++) {
            index[i] = 255;
            for (uint32_t k = 0; k < 16; k++) {
                uint8_t one[4];
                put(format, plane, one, k);
                if (!memcmp(one, (const uint8_t *)m.bytes + i * bytes_of(format, plane), bytes_of(format, plane)))
                    index[i] = (uint8_t)k;
            }
        }
        return;
    }
#endif
    [out getBytes:index bytesPerRow:w fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
}
/* pixels of part p that are not in the way out as 'want' has them; the bytes around it must stay */
static NSUInteger read_back(id<MTLTexture> t, int plane, NSUInteger level, NSUInteger slice, Part p, const uint8_t *want,
                            NSUInteger w, NSUInteger h, int way, char *why) {
    const size_t cpp = bytes_of(t.pixelFormat, plane);
    NSUInteger wrong = 0;
    if (way == 0) {
        NSMutableData *m = [NSMutableData dataWithLength:w * h];
        memset(m.mutableBytes, 255, w * h);
        draw(t, plane, level, slice, m.mutableBytes, why);
        for (NSUInteger y = 0; y < p.h; y++)
            for (NSUInteger x = 0; x < p.w; x++)
                wrong += ((const uint8_t *)m.bytes)[(p.y + y) * w + p.x + x] != want[(p.y + y) * w + p.x + x];
        return wrong;
    }
    const NSUInteger row = (p.w + 5) * cpp;
    id<MTLBuffer> b = [gDevice newBufferWithLength:row * p.h + 512 options:MTLResourceStorageModeShared];
    uint8_t *m = b.contents;
    memset(m, 0xa5, b.length);
    if (way == 1) {
        [t getBytes:m + 256 bytesPerRow:row bytesPerImage:0 fromRegion:MTLRegionMake2D(p.x, p.y, p.w, p.h) mipmapLevel:level slice:slice];
    } else {
        id<MTLCommandBuffer> cb = [gQueue commandBuffer];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e copyFromTexture:t sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(p.x, p.y, 0)
                sourceSize:MTLSizeMake(p.w, p.h, 1) toBuffer:b destinationOffset:256 destinationBytesPerRow:row
  destinationBytesPerImage:row * p.h options:option(t.pixelFormat, plane)];
        [e endEncoding];
        finish(cb, why);
        m = b.contents;
    }
    for (NSUInteger y = 0; y < p.h; y++)
        for (NSUInteger x = 0; x < p.w + 5; x++) {
            uint8_t one[4] = {0xa5, 0xa5, 0xa5, 0xa5};
            if (x < p.w) put(t.pixelFormat, plane, one, want[(p.y + y) * w + p.x + x]);
            wrong += memcmp(one, m + 256 + y * row + x * cpp, cpp) != 0;
        }
    for (NSUInteger i = 0; i < 256; i++)
        wrong += m[i] != 0xa5 || m[256 + row * p.h + i] != 0xa5;
    return wrong;
}
static void cases(NSUInteger format, NSUInteger tw, NSUInteger th, NSUInteger level, NSUInteger slice) {
    const NSUInteger w = side(tw, level), h = side(th, level);
    const Part all = {0, 0, w, h}, part = {3, 5, w - 12, h - 9}, texel = {w / 2 + 1, h / 2 + 3, 1, 1};
    const char *name = format == S8 ? "Stencil8" : format == D16 ? "Depth16Unorm" : format == D32 ? "Depth32Float" : "Depth32Float_Stencil8";
    for (int in = 0; in < WAYS; in++) {
        for (int whole = 1; whole >= 0; whole--) {
            id<MTLTexture> t = texture(format, tw, th);
            char why[200] = "";
            if (!t) {
                printf("FAIL no %s texture\n", name), gWrong++;
                return;
            }
            NSMutableData *want[2] = {[NSMutableData dataWithLength:w * h], [NSMutableData dataWithLength:w * h]};
            /* every image of the texture has its own values: a copy to a wrong place shows */
            for (int plane = 0; plane < 2; plane++) {
                if (!has(format, plane)) continue;
                for (NSUInteger l = 0; l < 3; l++)
                    for (NSUInteger s = 0; s < 3; s++)
                        if (l != level || s != slice || !whole)
                            fill(t, plane, l, s, (Part){0, 0, side(tw, l), side(th, l)}, (unsigned)(l * 3 + s), format == D32S8 ? BY_BUFFER : BY_CPU, why);
                const Part p = whole ? all : part;
                for (NSUInteger y = 0; y < h; y++)
                    for (NSUInteger x = 0; x < w; x++)
                        ((uint8_t *)want[plane].mutableBytes)[y * w + x] = (uint8_t)value(
                            plane, x, y, x >= p.x && x < p.x + p.w && y >= p.y && y < p.y + p.h ? 11 : (unsigned)(level * 3 + slice));
                /* the CPU reaches only the depth of a combined texture, on Apple's GPU too */
                if (in != BY_TEXTURE) fill(t, plane, level, slice, p, 11, format == D32S8 && plane ? BY_BUFFER : in, why);
            }
            if (in == BY_TEXTURE) fill_from_texture(t, level, slice, whole ? all : part, 11, why);
            for (int plane = 0; plane < 2; plane++) {
                if (!has(format, plane)) continue;
                for (int out = 0; out < WAYS; out++) {
                    if (out == 1 && format == D32S8 && plane) continue;
                    char failed[200] = "";
                    memcpy(failed, why, sizeof(why));
                    NSUInteger wrong = read_back(t, plane, level, slice, all, want[plane].bytes, w, h, out, failed);
                    if (out) wrong += read_back(t, plane, level, slice, part, want[plane].bytes, w, h, out, failed);
                    if (out) wrong += read_back(t, plane, level, slice, texel, want[plane].bytes, w, h, out, failed);
                    gCases++, gWrong += wrong || failed[0];
                    printf("%s %s%s %lux%lu level %lu slice %lu, %s%s, %s: %lu wrong%s%s\n", wrong || failed[0] ? "FAIL" : "ok  ", name,
                           format == D32S8 ? (plane ? " stencil" : " depth") : "", (unsigned long)tw, (unsigned long)th, (unsigned long)level,
                           (unsigned long)slice, kIn[in], whole ? "" : " of a part", kOut[out], (unsigned long)wrong,
                           failed[0] ? ", " : "", failed);
                }
            }
        }
    }
}
/* What is written to only one half of a combined texture leaves the other half as it was, whichever comes last. */
static void halves(NSUInteger level, NSUInteger slice) {
    static const struct {
        int plane, way;
        const char *name;
    } kLast[3] = {{DEPTH, BY_BUFFER, "depth-only copy"},
                  {STENCIL, BY_BUFFER, "stencil-only copy"},
                  {DEPTH, BY_CPU, "replaceRegion"}};
    const NSUInteger w = side(131, level), h = side(156, level);
    const Part all = {0, 0, w, h}, part = {3, 5, w - 12, h - 9};
    for (int i = 0; i < 3; i++) {
        const int last = kLast[i].plane;
        char why[200] = "";
        id<MTLTexture> t = texture(D32S8, 131, 156);
        fill(t, last, level, slice, all, 4, BY_BUFFER, why);
        fill(t, !last, level, slice, all, 2, BY_BUFFER, why);
        fill(t, last, level, slice, part, 9, kLast[i].way, why);
        for (int plane = 0; plane < 2; plane++) {
            NSMutableData *want = [NSMutableData dataWithLength:w * h];
            for (NSUInteger y = 0; y < h; y++)
                for (NSUInteger x = 0; x < w; x++) {
                    const BOOL in = x >= part.x && x < part.x + part.w && y >= part.y && y < part.y + part.h;
                    ((uint8_t *)want.mutableBytes)[y * w + x] = (uint8_t)value(plane, x, y,
                                                                               plane != last ? 2
                                                                               : in          ? 9
                                                                                             : 4);
                }
            for (int out = 0; out < WAYS; out++) {
                if (out == 1 && plane) continue; /* the CPU reaches only the depth */
                char failed[200] = "";
                memcpy(failed, why, sizeof(why));
                const NSUInteger wrong =
                    read_back(t, plane, level, slice, all, want.bytes, w, h, out, failed);
                gCases++, gWrong += wrong || failed[0];
                printf("%s %s level %lu slice %lu, then the %s, %s: %lu wrong%s%s\n",
                       wrong || failed[0] ? "FAIL" : "ok  ", kLast[i].name, (unsigned long)level,
                       (unsigned long)slice, plane ? "stencil" : "depth", kOut[out], (unsigned long)wrong,
                       failed[0] ? ", " : "", failed);
            }
        }
    }
}
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc != 2) return 2;
        if (!strcmp(argv[1], "gpu")) {
            gDevice = MTLCreateSystemDefaultDevice();
        } else {
#ifdef STENCIL_ACCESS_HOST
            gStandin = YES;
            if (!dlopen(argv[1], RTLD_NOW)) {
                printf("FAIL %s\n", dlerror());
                return 1;
            }
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
            gDevice = ((id(*)(id, SEL, mach_port_t))objc_msgSend)([objc_getClass(MALUM_DEVICE_CLASS) alloc],
                                                                  sel_registerName("initWithAcceleratorPort:"), gWebGLHostAccelerator);
            gWebGLHostDevice = gDevice;
            take("setBuffer:offset:atIndex:", (IMP)set_buffer, &gSetBuffer);
            take("setBytes:length:atIndex:", (IMP)set_bytes, &gSetBytes);
            take("dispatchThreads:threadsPerThreadgroup:", (IMP)dispatch, &gDispatch);
#endif
        }
        gQueue = [gDevice newCommandQueue];
        NSError *error = nil;
        gLibrary = [gDevice newLibraryWithSource:kSource options:nil error:&error];
        if (!gDevice || !gQueue || !gLibrary) {
            printf("FAIL no device or library: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        printf("%s\n", gDevice.name.UTF8String);
        static const NSUInteger formats[4] = {S8, D16, D32, D32S8}, sizes[3][2] = {{256, 256}, {131, 156}, {200, 512}};
        for (int f = 0; f < 4; f++)
            for (int s = 0; s < 3; s++)
                for (int at = 0; at < 3; at++) @autoreleasepool {
                    static const NSUInteger where[3][2] = {{0, 0}, {1, 0}, {1, 2}};
                    cases(formats[f], sizes[s][0], sizes[s][1], where[at][0], where[at][1]);
                }
        halves(0, 0);
        halves(1, 2);
        printf("%d of %d cases wrong\n%s\n", gWrong, gCases, gWrong ? "FAILED" : "PASSED");
    }
    return gWrong != 0;
}
#endif
