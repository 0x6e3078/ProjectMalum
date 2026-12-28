/* pi5metal3d.m — Native arm64e macOS Big Sur Metal.framework 3D Arena +
 * macOS-27-Style "Liquid Glass" Translucent Frosted Blur Showcase on
 * Raspberry Pi 5 Broadcom VideoCore VII (V3D 7.1.7).
 *
 * Uses Apple's real Metal.framework -> /Library/GPUBundles/MalumV3DMetal.bundle:
 *   - MTLCreateSystemDefaultDevice() -> Broadcom VideoCore VII (V3D 7.1.7)
 *   - MTLRenderCommandEncoder: lit 3D depth-buffered arena + Liquid Glass frosted cards
 *   - MTLBlitCommandEncoder: V3D 7.1.7 Hardware TFU texture copy
 *   - Interactive WASD/Arrows 3D camera + Spacebar laser bolts + live FPS/thermal HUD
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef signed char BOOL;
#define YES ((BOOL)1)
#define NO  ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef double CGFloat;
typedef struct { CGFloat x, y; } NSPoint;
typedef struct { CGFloat width, height; } NSSize;
typedef struct { NSPoint origin; NSSize size; } NSRect;
typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;

typedef void *CGContextRef;
typedef void *CGColorSpaceRef;
typedef void *CGDataProviderRef;
typedef void *CGImageRef;
typedef uint32_t mach_port_t;
typedef int kern_return_t;

extern uint64_t mach_absolute_time(void);
extern int mach_timebase_info(mach_timebase_info_data_t *info);
extern id MTLCreateSystemDefaultDevice(void);

extern CGColorSpaceRef CGColorSpaceCreateDeviceRGB(void);
extern void CGColorSpaceRelease(CGColorSpaceRef cs);
extern CGDataProviderRef CGDataProviderCreateWithData(void *info, const void *data, size_t size, void *releaseData);
extern void CGDataProviderRelease(CGDataProviderRef provider);
extern CGImageRef CGImageCreate(size_t w, size_t h, size_t bpc, size_t bpp, size_t bpr,
    CGColorSpaceRef cs, uint32_t bitmapInfo, CGDataProviderRef provider,
    const CGFloat *decode, BOOL shouldInterpolate, int intent);
extern void CGImageRelease(CGImageRef img);
extern void CGContextDrawImage(CGContextRef ctx, CGRect rect, CGImageRef img);
extern void CGContextSetInterpolationQuality(CGContextRef ctx, int quality);

extern mach_port_t mach_task_self_;
extern const mach_port_t kIOMasterPortDefault;
extern void *IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t master, void *matching);
extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOObjectRelease(mach_port_t obj);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);

struct MalumV3dInfoOut {
    uint32_t hubIdent0, hubIdent1, hubIdent2, hubIdent3;
    uint32_t coreIdent0, coreIdent1, coreIdent2;
    uint32_t ver, iprev, totalQpus, vaWidth, paWidth, boardRev;
    uint32_t armCurHz, armMeasHz, armMaxHz;
    uint32_t v3dCurHz, v3dMeasHz, v3dMaxHz;
    uint32_t tempMilliC, throttled;
    uint32_t selfTestPass, selfTestMBps;
    uint32_t csdSelfTestPass, csdGflopsX10;
    uint32_t fbBlitAvgUs;
    uint64_t fbBlits, tfuJobs, clJobs, csdJobs;
};

typedef struct {
    float x, y, z;
    float nx, ny, nz;
    float r, g, b, a;
} MalumMtlVertex;

typedef struct {
    float mvp[16];
    float lightDir[4];
} MalumMtlUniforms;

typedef struct {
    float x, y, w, h;
    float radius, blurRadius;
    float tintR, tintG, tintB, tintA;
    float specStrength, pad;
} MalumGlassRect;

/* Minimal Obj-C declarations */
@interface NSObject { Class isa; }
+ (id)alloc;
- (id)init;
- (void)release;
@end

@interface NSString : NSObject
+ (id)stringWithUTF8String:(const char *)s;
- (const char *)UTF8String;
@end

@interface NSDate : NSObject
+ (id)distantPast;
@end

@interface NSGraphicsContext : NSObject
+ (id)currentContext;
- (CGContextRef)CGContext;
@end

@interface NSEvent : NSObject
- (NSUInteger)type;
- (unsigned short)keyCode;
@end

@interface NSView : NSObject
- (id)initWithFrame:(NSRect)frame;
- (NSRect)bounds;
- (void)setNeedsDisplay:(BOOL)flag;
@end

@interface NSWindow : NSObject
- (id)initWithContentRect:(NSRect)rect styleMask:(NSUInteger)mask backing:(NSUInteger)backing defer:(BOOL)flag;
- (void)setTitle:(id)title;
- (void)setContentView:(id)view;
- (void)setOpaque:(BOOL)flag;
- (void)display;
- (void)center;
- (void)makeKeyAndOrderFront:(id)sender;
- (void)orderFrontRegardless;
@end

@interface NSApplication : NSObject
+ (id)sharedApplication;
- (BOOL)setActivationPolicy:(NSInteger)policy;
- (void)activateIgnoringOtherApps:(BOOL)flag;
- (void)finishLaunching;
- (id)nextEventMatchingMask:(NSUInteger)mask untilDate:(id)date inMode:(id)mode dequeue:(BOOL)flag;
- (void)sendEvent:(id)ev;
- (void)updateWindows;
@end

@interface MTLTextureDescriptor : NSObject
+ (id)texture2DDescriptorWithPixelFormat:(NSUInteger)pf width:(NSUInteger)w height:(NSUInteger)h mipmapped:(BOOL)m;
@end

@interface MTLRenderPipelineDescriptor : NSObject
- (void)setLabel:(id)l;
@end

@interface MTLRenderPassDescriptor : NSObject
+ (id)renderPassDescriptor;
- (id)colorAttachments;
@end

@interface NSObject (MetalCalls)
- (id)name;
- (id)newCommandQueue;
- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)opts;
- (id)newTextureWithDescriptor:(id)desc;
- (id)newRenderPipelineStateWithDescriptor:(id)desc error:(id *)err;
- (void *)contents;
- (id)commandBuffer;
- (id)renderCommandEncoderWithDescriptor:(id)desc;
- (id)blitCommandEncoder;
- (id)objectAtIndexedSubscript:(NSUInteger)idx;
- (void)setTexture:(id)t;
- (void)setLoadAction:(NSUInteger)a;
- (void)setClearColor:(MTLClearColor)c;
- (void)setRenderPipelineState:(id)pso;
- (void)setCullMode:(NSUInteger)m;
- (void)setVertexBuffer:(id)b offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx;
- (void)drawPrimitives:(NSUInteger)prim vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c;
- (void)copyFromTexture:(id)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz
              toTexture:(id)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl
      destinationOrigin:(MTLOrigin)do_;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
@end

extern id NSDefaultRunLoopMode;

#define FB_W 800
#define FB_H 500
#define FB_PITCH (((FB_W * 4) + 63) & ~63)

static CGColorSpaceRef s_cs = NULL;
static void *s_presentPixels = NULL;

@interface MalumMetalView : NSView
- (void)drawRect:(NSRect)dirtyRect;
- (BOOL)isOpaque;
@end

@implementation MalumMetalView
- (BOOL)isOpaque { return YES; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (!s_presentPixels || !s_cs) return;
    id gctx = [NSGraphicsContext currentContext];
    if (!gctx) return;
    CGContextRef ctx = [gctx CGContext];
    if (!ctx) return;
    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, s_presentPixels, FB_PITCH * FB_H, NULL);
    if (!prov) return;
    CGImageRef img = CGImageCreate(FB_W, FB_H, 8, 32, FB_PITCH, s_cs, 6u | 8192u, prov, NULL, NO, 0);
    CGDataProviderRelease(prov);
    if (!img) return;
    NSRect b = [self bounds];
    CGRect r = {{b.origin.x, b.origin.y}, {b.size.width, b.size.height}};
    CGContextSetInterpolationQuality(ctx, 1);
    CGContextDrawImage(ctx, r, img);
    CGImageRelease(img);
}
@end

/* 4x4 column-major matrix math */
static void mat4_mul(float *out, const float *a, const float *b) {
    float r[16];
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row)
            r[c*4+row] = a[0*4+row]*b[c*4+0] + a[1*4+row]*b[c*4+1] +
                         a[2*4+row]*b[c*4+2] + a[3*4+row]*b[c*4+3];
    memcpy(out, r, sizeof(r));
}

static void mat4_persp(float *m, float fovRad, float aspect, float zn, float zf) {
    memset(m, 0, 64);
    float f = 1.0f / tanf(fovRad * 0.5f);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (zf + zn) / (zn - zf);
    m[11] = -1.0f;
    m[14] = (2.0f * zf * zn) / (zn - zf);
}

static void mat4_view(float *m, float camX, float camY, float camZ, float yawRad) {
    float c = cosf(yawRad), s = sinf(yawRad);
    float R[16] = { c,0,-s,0,  0,1,0,0,  s,0,c,0,  0,0,0,1 };
    float T[16] = { 1,0,0,0,  0,1,0,0,  0,0,1,0,  -camX,-camY,-camZ,1 };
    mat4_mul(m, R, T);
}

static int push_quad(MalumMtlVertex *v, int n, float x0, float y0, float z0, float x1, float y1, float z1,
                     float x2, float y2, float z2, float x3, float y3, float z3, float nx, float ny, float nz,
                     float r, float g, float b) {
    MalumMtlVertex a = {x0, y0, z0, nx, ny, nz, r, g, b, 1.0f};
    MalumMtlVertex c0 = {x1, y1, z1, nx, ny, nz, r, g, b, 1.0f};
    MalumMtlVertex c1 = {x2, y2, z2, nx, ny, nz, r, g, b, 1.0f};
    MalumMtlVertex d = {x3, y3, z3, nx, ny, nz, r, g, b, 1.0f};
    v[n++] = a; v[n++] = c0; v[n++] = c1;
    v[n++] = a; v[n++] = c1; v[n++] = d;
    return n;
}

static int push_box(MalumMtlVertex *v, int n, float cx, float cy, float cz, float sx, float sy, float sz,
                    float rotY, float rotX, float r, float g, float b) {
    float hx = sx * 0.5f, hy = sy * 0.5f, hz = sz * 0.5f;
    float cy_ = cosf(rotY), sy_ = sinf(rotY), cx_ = cosf(rotX), sx_ = sinf(rotX);
    const float corners[8][3] = {
        {-hx,-hy, hz}, { hx,-hy, hz}, { hx, hy, hz}, {-hx, hy, hz},
        {-hx,-hy,-hz}, { hx,-hy,-hz}, { hx, hy,-hz}, {-hx, hy,-hz}
    };
    float tc[8][3];
    for (int i = 0; i < 8; ++i) {
        float x = corners[i][0], y = corners[i][1], z = corners[i][2];
        float y1 = y * cx_ - z * sx_, z1 = y * sx_ + z * cx_;
        float x2 = x * cy_ + z1 * sy_, z2 = -x * sy_ + z1 * cy_;
        tc[i][0] = x2 + cx; tc[i][1] = y1 + cy; tc[i][2] = z2 + cz;
    }
    const int faces[6][4] = {
        {0,1,2,3}, {5,4,7,6}, {4,0,3,7}, {1,5,6,2}, {3,2,6,7}, {4,5,1,0}
    };
    const float norms[6][3] = {
        {0,0,1}, {0,0,-1}, {-1,0,0}, {1,0,0}, {0,1,0}, {0,-1,0}
    };
    for (int f = 0; f < 6; ++f) {
        float nx = norms[f][0], ny = norms[f][1], nz = norms[f][2];
        float ny1 = ny * cx_ - nz * sx_, nz1 = ny * sx_ + nz * cx_;
        float nx2 = nx * cy_ + nz1 * sy_, nz2 = -nx * sy_ + nz1 * cy_;
        int i0=faces[f][0], i1=faces[f][1], i2=faces[f][2], i3=faces[f][3];
        n = push_quad(v, n,
            tc[i0][0],tc[i0][1],tc[i0][2], tc[i1][0],tc[i1][1],tc[i1][2],
            tc[i2][0],tc[i2][1],tc[i2][2], tc[i3][0],tc[i3][1],tc[i3][2],
            nx2, ny1, nz2, r, g, b);
    }
    return n;
}

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / ((double)tb.denom * 1e9);
}

extern id objc_getClass(const char *name);

int main(void) {
    @autoreleasepool {
        mach_port_t v3dSvc =
            IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MalumV3DAccelerator"));
        id dev = MTLCreateSystemDefaultDevice();
        if (!dev && v3dSvc) {
            Class cls = (Class)objc_getClass("MalumV3DMTLDevice");
            if (cls)
                dev = [[cls alloc] performSelector:@selector(initWithAcceleratorPort:)
                                        withObject:(id)(uintptr_t)v3dSvc];
        }
    if (!dev) { fprintf(stderr, "[PI5METAL3D] FAIL: no Metal device!\n"); return 1; }
    const char *devName = [[dev name] UTF8String];
    printf("[PI5METAL3D] Metal Device: %s\n", devName ? devName : "?");
    fflush(stdout);

    id queue = [dev newCommandQueue];
    id tdesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:80 width:FB_W height:FB_H mipmapped:NO];
    id renderTex  = [dev newTextureWithDescriptor:tdesc];
    id presentTex = [dev newTextureWithDescriptor:tdesc];
    id vbo = [dev newBufferWithLength:sizeof(MalumMtlVertex) * 8192 options:0];

    id pdesc3d = [[MTLRenderPipelineDescriptor alloc] init];
    [pdesc3d setLabel:[NSString stringWithUTF8String:"lit3d"]];
    id pso3d = [dev newRenderPipelineStateWithDescriptor:pdesc3d error:NULL];

    id pdescGlass = [[MTLRenderPipelineDescriptor alloc] init];
    [pdescGlass setLabel:[NSString stringWithUTF8String:"glass"]];
    id psoGlass = [dev newRenderPipelineStateWithDescriptor:pdescGlass error:NULL];

    s_cs = CGColorSpaceCreateDeviceRGB();
    s_presentPixels = [presentTex contents];

    mach_port_t v3dConn = 0;
    mach_port_t svc =
        IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MalumV3DAccelerator"));
    if (svc) { IOServiceOpen(svc, mach_task_self_, 0, &v3dConn); IOObjectRelease(svc); }

    NSApplication *app = [NSApplication sharedApplication];
    [app setActivationPolicy:0];
    [app finishLaunching];

    NSRect frame = {{112.0, 120.0}, {(CGFloat)FB_W, (CGFloat)FB_H}};
    NSWindow *win = [[NSWindow alloc] initWithContentRect:frame styleMask:(1|2|4|8) backing:2 defer:NO];
    [win setOpaque:YES];
    [win setTitle:[NSString stringWithUTF8String:"Pi 5 Metal 3D + Liquid Glass | Initializing..."]];
    NSRect vr = {{0.0, 0.0}, {(CGFloat)FB_W, (CGFloat)FB_H}};
    NSView *view = [[MalumMetalView alloc] initWithFrame:vr];
    [win setContentView:view];
    [win center];
    [win makeKeyAndOrderFront:nil];
    [win orderFrontRegardless];
    [app activateIgnoringOtherApps:YES];

    float camX = 0.0f, camZ = 10.5f, yaw = 0.0f;
    int kW = 0, kS = 0, kA = 0, kD = 0, score = 0;
    float boltX = 0.0f, boltZ = -99.0f, boltVx = 0.0f, boltVz = 0.0f;
    double tPrev = now_sec(), tFps = tPrev, tAnim = 0.0;
    int frames = 0;

    float proj[16];
    mat4_persp(proj, 1.02f, (float)FB_W / (float)FB_H, 0.5f, 80.0f);

    for (;;) {
        @autoreleasepool {
        for (;;) {
            id ev = [app nextEventMatchingMask:0xFFFFFFFFFFFFFFFFULL
                                     untilDate:[NSDate distantPast]
                                        inMode:NSDefaultRunLoopMode
                                       dequeue:YES];
            if (!ev) break;
            NSUInteger t = [ev type];
            if (t == 10 || t == 11) {
                int down = (t == 10);
                unsigned short kc = [ev keyCode];
                if (kc == 0x35 && down) return 0;
                if (kc == 0x0d || kc == 0x7e) kW = down;
                if (kc == 0x01 || kc == 0x7d) kS = down;
                if (kc == 0x00 || kc == 0x7b) kA = down;
                if (kc == 0x02 || kc == 0x7c) kD = down;
                if (kc == 0x31 && down) {
                    boltX = camX; boltZ = camZ;
                    boltVx = sinf(yaw) * 20.0f; boltVz = -cosf(yaw) * 20.0f;
                }
                continue;
            }
            [app sendEvent:ev];
        }

        double now = now_sec();
        float dt = (float)(now - tPrev); if (dt > 0.1f) dt = 0.1f;
        tPrev = now; tAnim += dt;

        if (kA) yaw -= 1.6f * dt;
        if (kD) yaw += 1.6f * dt;
        float fwd = (float)(kW - kS) * 6.5f * dt;
        camX += sinf(yaw) * fwd; camZ -= cosf(yaw) * fwd;
        if (boltZ > -50.0f) {
            boltX += boltVx * dt; boltZ += boltVz * dt;
            if (boltX*boltX + boltZ*boltZ < 4.0f) { score += 100; boltZ = -99.0f; }
        }

        /* Build dynamic 3D scene geometry into V3D MMU-backed MTLBuffer */
        MalumMtlVertex *verts = (MalumMtlVertex *)[vbo contents];
        int nv = 0;
        /* 12x12 lit checkerboard arena floor */
        for (int gx = -6; gx < 6; ++gx) {
            for (int gz = -6; gz < 6; ++gz) {
                float cr = ((gx + gz) & 1) ? 0.16f : 0.08f;
                float cg = ((gx + gz) & 1) ? 0.24f : 0.12f;
                float cb = ((gx + gz) & 1) ? 0.42f : 0.22f;
                nv = push_quad(verts, nv,
                    (float)gx*2.0f, 0.0f, (float)(gz+1)*2.0f,
                    (float)(gx+1)*2.0f, 0.0f, (float)(gz+1)*2.0f,
                    (float)(gx+1)*2.0f, 0.0f, (float)gz*2.0f,
                    (float)gx*2.0f, 0.0f, (float)gz*2.0f,
                    0, 1, 0, cr, cg, cb);
            }
        }
        /* Central rotating glowing ruby/orange core cube */
        nv = push_box(verts, nv, 0.0f, 2.2f + 0.35f * sinf((float)tAnim * 2.5f), 0.0f,
                      2.3f, 2.3f, 2.3f, (float)tAnim * 0.95f, (float)tAnim * 0.45f,
                      1.0f, 0.36f, 0.14f);
        /* 8 orbiting neon 3D pillars */
        for (int i = 0; i < 8; ++i) {
            float ang = (float)i * 0.785398f + (float)tAnim * 0.35f;
            float px = cosf(ang) * 7.2f, pz = sinf(ang) * 7.2f;
            nv = push_box(verts, nv, px, 2.0f, pz, 0.95f, 4.0f, 0.95f,
                          (float)tAnim * 0.7f + i * 0.5f, 0.0f,
                          0.2f + 0.75f*(i & 1), 0.78f, 0.96f - 0.5f*((i >> 1) & 1));
        }
        /* Active laser bolt */
        if (boltZ > -50.0f) {
            nv = push_box(verts, nv, boltX, 1.5f, boltZ, 0.55f, 0.55f, 0.55f,
                          (float)tAnim * 4.0f, 0.0f, 0.2f, 1.0f, 0.35f);
        }

        /* Compute MVP + orbiting directional light */
        float viewM[16];
        mat4_view(viewM, camX, 1.9f, camZ, yaw);
        MalumMtlUniforms u;
        mat4_mul(u.mvp, proj, viewM);
        float lAng = (float)tAnim * 0.8f;
        float lx = 0.55f * sinf(lAng), ly = 0.78f, lz = 0.55f * cosf(lAng);
        float invL = 1.0f / sqrtf(lx*lx + ly*ly + lz*lz);
        u.lightDir[0] = lx*invL; u.lightDir[1] = ly*invL; u.lightDir[2] = lz*invL; u.lightDir[3] = 0.28f;

        /* 3 macOS-27-style Liquid Glass translucent frosted panels over live 3D scene! */
        MalumGlassRect glass[3] = {
            /* Top floating Liquid Glass toolbar pill */
            {180.0f, 18.0f, 440.0f, 48.0f, 22.0f, 7.0f, 0.72f, 0.86f, 1.00f, 0.22f, 1.00f, 0.0f},
            /* Left translucent Liquid Glass sidebar card */
            {18.0f, 90.0f, 165.0f, 310.0f, 20.0f, 8.0f, 0.65f, 0.78f, 0.98f, 0.18f, 0.95f, 0.0f},
            /* Bottom floating Liquid Glass Dock / Controls capsule */
            {210.0f, 424.0f, 380.0f, 56.0f, 26.0f, 7.0f, 0.82f, 0.88f, 1.00f, 0.24f, 1.10f, 0.0f},
        };

        /* Encode REAL Apple Metal.framework CommandBuffer -> MalumV3DMetal.bundle -> V3D 7.1.7 */
        id cb = [queue commandBuffer];
        id rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        id att0 = [[rpd colorAttachments] objectAtIndexedSubscript:0];
        [att0 setTexture:renderTex];
        [att0 setLoadAction:2 /* MTLLoadActionClear */];
        [att0 setClearColor:(MTLClearColor){0.04, 0.07, 0.16, 1.0}];

        id enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso3d];
        [enc setCullMode:2 /* MTLCullModeBack */];
        [enc setVertexBuffer:vbo offset:0 atIndex:0];
        [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
        [enc drawPrimitives:3 /* MTLPrimitiveTypeTriangle */ vertexStart:0 vertexCount:(NSUInteger)nv];

        /* Liquid Glass frosted translucent backdrop blur + specular refraction pass */
        [enc setRenderPipelineState:psoGlass];
        [enc setVertexBytes:glass length:sizeof(glass) atIndex:2];
        [enc drawPrimitives:3 vertexStart:0 vertexCount:3];
        [enc endEncoding];

        /* Hardware V3D 7.1.7 TFU Blit renderTex -> presentTex */
        id blit = [cb blitCommandEncoder];
        MTLOrigin z0 = {0, 0, 0};
        MTLSize sz = {FB_W, FB_H, 1};
        [blit copyFromTexture:renderTex sourceSlice:0 sourceLevel:0 sourceOrigin:z0 sourceSize:sz
                    toTexture:presentTex destinationSlice:0 destinationLevel:0 destinationOrigin:z0];
        [blit endEncoding];

        [cb commit];
        [cb waitUntilCompleted];

        [view setNeedsDisplay:YES];
        [win display];
        [app updateWindows];
        frames++;

        if (now - tFps >= 1.0) {
            double fps = (double)frames / (now - tFps);
            frames = 0; tFps = now;
            char title[192];
            struct MalumV3dInfoOut info;
            size_t isz = sizeof(info);
            memset(&info, 0, isz);
            if (v3dConn && IOConnectCallStructMethod(v3dConn, 0, NULL, 0, &info, &isz) == 0) {
                snprintf(title, sizeof(title),
                         "Pi 5 Metal 3D + Liquid Glass | %.1f FPS | Score=%d | V3D 7.1 (cl=%llu tfu=%llu) | %u.%u C",
                         fps, score, info.clJobs, info.tfuJobs,
                         info.tempMilliC / 1000, (info.tempMilliC % 1000) / 100);
            } else {
                snprintf(title, sizeof(title),
                         "Pi 5 Metal 3D + Liquid Glass | %.1f FPS | Score=%d | %s",
                         fps, score, devName ? devName : "V3D 7.1");
            }
            [win setTitle:[NSString stringWithUTF8String:title]];
            printf("[PI5METAL3D] %s\n", title);
            fflush(stdout);
        }
        }
    }
    return 0;
    }
}
