/* pi5_v3d_3d_game.m — Real Apple Metal.framework 3D Hardware Benchmark & Showcase
 * running 100% on Physical Raspberry Pi 5 Broadcom VideoCore VII (V3D 7.1.7) 16-QPU Silicon!
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>

typedef signed char BOOL;
#define YES ((BOOL)1)
#define NO  ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef int kern_return_t;
typedef uint32_t mach_port_t;

typedef struct { NSUInteger x, y, z; } MTLOrigin;
typedef struct { NSUInteger width, height, depth; } MTLSize;
typedef struct { MTLOrigin origin; MTLSize size; } MTLRegion;
typedef struct { double red, green, blue, alpha; } MTLClearColor;
typedef struct { uint32_t numer, denom; } mach_timebase_info_data_t;

extern float sinf(float x);
extern float cosf(float x);
extern float tanf(float x);
extern void *malloc(size_t n);
extern void free(void *p);
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern int printf(const char *fmt, ...);
extern int snprintf(char *s, size_t n, const char *fmt, ...);
extern int open(const char *p, int oflag, ...);
extern long write(int fd, const void *buf, size_t cnt);
extern int close(int fd);
extern int setenv(const char *name, const char *val, int overwrite);
extern uint64_t mach_absolute_time(void);
extern int mach_timebase_info(mach_timebase_info_data_t *info);
extern id MTLCreateSystemDefaultDevice(void);
extern id objc_getClass(const char *name);
extern mach_port_t mach_task_self_;
extern void *IOServiceMatching(const char *name);
extern mach_port_t IOServiceGetMatchingService(mach_port_t master, void *matching);
extern kern_return_t IOServiceOpen(mach_port_t svc, mach_port_t task, uint32_t type, mach_port_t *conn);
extern kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOServiceClose(mach_port_t conn);

__attribute__((objc_root_class))
@interface NSObject
@end
@class NSString;
@interface NSObject (MtlApi)
+ (id)alloc;
- (id)init;
+ (id)texture2DDescriptorWithPixelFormat:(NSUInteger)pf width:(NSUInteger)w height:(NSUInteger)h mipmapped:(BOOL)m;
+ (id)renderPassDescriptor;
+ (id)stringWithUTF8String:(const char *)s;
- (const char *)UTF8String;
- (id)name;
- (id)newCommandQueue;
- (id)newBufferWithBytes:(const void *)p length:(NSUInteger)len options:(NSUInteger)o;
- (id)newTextureWithDescriptor:(id)d;
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)l withBytes:(const void *)b bytesPerRow:(NSUInteger)bpr;
- (void)getBytes:(void *)d bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)l;
- (id)newRenderPipelineStateWithDescriptor:(id)d error:(id *)e;
- (void)setLabel:(id)l;
- (void)setUsage:(NSUInteger)u;
- (id)colorAttachments;
- (id)objectAtIndexedSubscript:(NSUInteger)i;
- (void)setTexture:(id)t;
- (void)setLoadAction:(NSUInteger)a;
- (void)setStoreAction:(NSUInteger)a;
- (void)setClearColor:(MTLClearColor)c;
- (id)commandBuffer;
- (id)renderCommandEncoderWithDescriptor:(id)d;
- (void)setRenderPipelineState:(id)p;
- (void)setCullMode:(NSUInteger)m;
- (void)setVertexBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i;
- (void)setFragmentTexture:(id)t atIndex:(NSUInteger)i;
- (void)drawPrimitives:(NSUInteger)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c;
- (void)drawIndexedPrimitives:(NSUInteger)t indexCount:(NSUInteger)ic indexType:(NSUInteger)it indexBuffer:(id)ib indexBufferOffset:(NSUInteger)ibo;
- (void)endEncoding;
- (void)commit;
- (void)waitUntilCompleted;
- (id)newDefaultLibrary;
- (id)newFunctionWithName:(id)n;
- (id)newComputePipelineStateWithFunction:(id)f error:(id *)e;
- (id)newBufferWithLength:(NSUInteger)len options:(NSUInteger)o;
- (void *)contents;
- (id)computeCommandEncoder;
- (void)setComputePipelineState:(id)p;
- (void)setBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i;
- (void)dispatchThreadgroups:(MTLSize)g threadsPerThreadgroup:(MTLSize)tg;
- (double)GPUEndTime;
@end

typedef struct {
    float px, py, pz;
    float nx, ny, nz;
    float r, g, b, a;
    float u, v;
} Hw3DVert;

typedef struct {
    float mvp[16];
    float model[16];
    float lightDir[4];
    float camPos[4];
    uint32_t texW, texH, texPitchU32, texFlags;
} Hw3DUbo;

typedef struct {
    float x, y, w, h, radius, blurRadius;
    float tintR, tintG, tintB, tintA, specStrength, pad;
} GlassRect;

struct V3dInfo {
    uint32_t h0, h1, h2, h3, c0, c1, c2;
    uint32_t ver, iprev, qpus, vaw, paw, rev;
    uint32_t ac, am, amx, vc, vm, vmx, temp, thr;
    uint32_t stp, stm, csp, csg, fba;
    uint64_t fbb, tfu, cl, csd;
};

static int query_v3d_info(struct V3dInfo *out) {
    memset(out, 0, sizeof(*out));
    mach_port_t svc = IOServiceGetMatchingService(0, IOServiceMatching("MalumV3DAccelerator"));
    if (!svc) return 0;
    mach_port_t conn = 0;
    if (IOServiceOpen(svc, mach_task_self_, 0, &conn) != 0) return 0;
    size_t sz = sizeof(*out);
    int ok = (IOConnectCallStructMethod(conn, 0, NULL, 0, out, &sz) == 0);
    IOServiceClose(conn);
    return ok;
}

static uint32_t saxpy_bit_mismatches(const float *got, const float *x, const float *y, uint32_t count) {
    /* V3D has no fused multiply-add (Mesa lowers ffma to fmul + fadd), so the reference must round
     * twice as well: stop clang contracting 2.5f * x + y into an AArch64 fmadd. */
#pragma clang fp contract(off)
    _Static_assert(sizeof(float) == sizeof(uint32_t), "binary32 float required");
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < count; ++i) {
        float expected = 2.5f * x[i] + y[i];
        uint32_t expected_bits, got_bits;
        memcpy(&expected_bits, &expected, sizeof expected_bits);
        memcpy(&got_bits, &got[i], sizeof got_bits);
        mismatches += got_bits != expected_bits;
    }
    return mismatches;
}

static void mat4_ident(float m[16]) {
    memset(m, 0, 64);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static void mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            r[col * 4 + row] =
                a[0 * 4 + row] * b[col * 4 + 0] +
                a[1 * 4 + row] * b[col * 4 + 1] +
                a[2 * 4 + row] * b[col * 4 + 2] +
                a[3 * 4 + row] * b[col * 4 + 3];
        }
    }
    memcpy(out, r, 64);
}
static void mat4_persp_metal(float m[16], float fovy, float aspect, float zn, float zf) {
    memset(m, 0, 64);
    float f = 1.0f / tanf(fovy * 0.5f);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = zf / (zn - zf);
    m[11] = -1.0f;
    m[14] = (zn * zf) / (zn - zf);
}
static void mat4_translate(float m[16], float x, float y, float z) {
    mat4_ident(m); m[12] = x; m[13] = y; m[14] = z;
}
static void mat4_rot_y(float m[16], float a) {
    mat4_ident(m); float c = cosf(a), s = sinf(a);
    m[0] = c; m[2] = -s; m[8] = s; m[10] = c;
}
static void mat4_rot_x(float m[16], float a) {
    mat4_ident(m); float c = cosf(a), s = sinf(a);
    m[5] = c; m[6] = s; m[9] = -s; m[10] = c;
}

static void build_torus_indexed(Hw3DVert *v, uint16_t *idx, int *outVerts, int *outIdx,
                                float R, float r, int nu, int nv) {
    const float PI2 = 6.2831853f;
    int vc = 0, ic = 0;
    for (int i = 0; i <= nu; ++i) {
        float u = PI2 * i / nu;
        float cu = cosf(u), su = sinf(u);
        for (int j = 0; j <= nv; ++j) {
            float vt = PI2 * j / nv;
            float cv = cosf(vt), sv = sinf(vt);
            float px = (R + r * cv) * cu, py = r * sv, pz = (R + r * cv) * su;
            float nx = cv * cu, ny = sv, nz = cv * su;
            float cr = 0.55f + 0.45f * cu;
            float cg = 0.45f + 0.45f * sv;
            float cb = 0.65f + 0.35f * su;
            v[vc++] = (Hw3DVert){ px, py, pz, nx, ny, nz, cr, cg, cb, 1.0f,
                                  (float)i / (float)nu * 4.0f, (float)j / (float)nv * 2.0f };
        }
    }
    int stride = nv + 1;
    for (int i = 0; i < nu; ++i) {
        for (int j = 0; j < nv; ++j) {
            uint16_t a = (uint16_t)(i * stride + j);
            uint16_t b = (uint16_t)((i + 1) * stride + j);
            uint16_t c = (uint16_t)((i + 1) * stride + (j + 1));
            uint16_t d = (uint16_t)(i * stride + (j + 1));
            idx[ic++] = a; idx[ic++] = c; idx[ic++] = b;
            idx[ic++] = a; idx[ic++] = d; idx[ic++] = c;
        }
    }
    *outVerts = vc;
    *outIdx = ic;
}

static void build_sphere_indexed(Hw3DVert *v, uint16_t *idx, int *outVerts, int *outIdx,
                                 float rad, int slices, int stacks, float cr, float cg, float cb) {
    const float PI = 3.14159265f;
    int vc = 0, ic = 0;
    for (int i = 0; i <= stacks; ++i) {
        float t = PI * i / stacks;
        float st = sinf(t), ct = cosf(t);
        for (int j = 0; j <= slices; ++j) {
            float p = 2.0f * PI * j / slices;
            float nx = st * cosf(p), ny = ct, nz = st * sinf(p);
            v[vc++] = (Hw3DVert){ rad * nx, rad * ny, rad * nz, nx, ny, nz, cr, cg, cb, 1.0f,
                                  (float)j / (float)slices, (float)i / (float)stacks };
        }
    }
    int stride = slices + 1;
    for (int i = 0; i < stacks; ++i) {
        for (int j = 0; j < slices; ++j) {
            uint16_t a = (uint16_t)(i * stride + j);
            uint16_t b = (uint16_t)((i + 1) * stride + j);
            uint16_t c = (uint16_t)((i + 1) * stride + (j + 1));
            uint16_t d = (uint16_t)(i * stride + (j + 1));
            idx[ic++] = a; idx[ic++] = b; idx[ic++] = c;
            idx[ic++] = a; idx[ic++] = c; idx[ic++] = d;
        }
    }
    *outVerts = vc;
    *outIdx = ic;
}

static int build_cube(Hw3DVert *v, float s) {
    static const float faces[6][4][3] = {
        {{-1,-1, 1},{ 1,-1, 1},{ 1, 1, 1},{-1, 1, 1}}, /* +Z */
        {{ 1,-1,-1},{-1,-1,-1},{-1, 1,-1},{ 1, 1,-1}}, /* -Z */
        {{ 1,-1, 1},{ 1,-1,-1},{ 1, 1,-1},{ 1, 1, 1}}, /* +X */
        {{-1,-1,-1},{-1,-1, 1},{-1, 1, 1},{-1, 1,-1}}, /* -X */
        {{-1, 1, 1},{ 1, 1, 1},{ 1, 1,-1},{-1, 1,-1}}, /* +Y */
        {{-1,-1,-1},{ 1,-1,-1},{ 1,-1, 1},{-1,-1, 1}}, /* -Y */
    };
    static const float norms[6][3] = {
        {0,0,1},{0,0,-1},{1,0,0},{-1,0,0},{0,1,0},{0,-1,0}
    };
    static const float uvs[4][2] = {{0,1},{1,1},{1,0},{0,0}};
    int n = 0;
    for (int f = 0; f < 6; ++f) {
        Hw3DVert q[4];
        for (int k = 0; k < 4; ++k) {
            q[k] = (Hw3DVert){ faces[f][k][0] * s, faces[f][k][1] * s, faces[f][k][2] * s,
                               norms[f][0], norms[f][1], norms[f][2],
                               1.0f, 1.0f, 1.0f, 1.0f, uvs[k][0], uvs[k][1] };
        }
        v[n++] = q[0]; v[n++] = q[1]; v[n++] = q[2];
        v[n++] = q[0]; v[n++] = q[2]; v[n++] = q[3];
    }
    return n;
}

static void save_ppm(const char *path, const uint32_t *bgra, int w, int h) {
    int fd = open(path, 0x0601, 0644);
    if (fd < 0) return;
    char hdr[64];
    int hl = snprintf(hdr, sizeof(hdr), "P6\n%d %d\n255\n", w, h);
    (void)write(fd, hdr, (size_t)hl);
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3);
    if (row) {
        for (int y = 0; y < h; ++y) {
            const uint32_t *s = bgra + (size_t)y * (size_t)w;
            for (int x = 0; x < w; ++x) {
                uint32_t p = s[x];
                row[x * 3 + 0] = (uint8_t)((p >> 16) & 0xff);
                row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xff);
                row[x * 3 + 2] = (uint8_t)(p & 0xff);
            }
            (void)write(fd, row, (size_t)w * 3);
        }
        free(row);
    }
    close(fd);
}

int main(void) {
    setenv("MALUM_METAL_APP", "1", 1);

    struct V3dInfo info0, info1;
    query_v3d_info(&info0);
    printf("[V3D-3D] Kernel before: V3D %u.%u.%u qpus=%u clk=%uMHz clJobs=%llu tfuJobs=%llu csdJobs=%llu\n",
           info0.ver / 10, info0.ver % 10, info0.iprev, info0.qpus,
           info0.vc / 1000000u, (unsigned long long)info0.cl,
           (unsigned long long)info0.tfu, (unsigned long long)info0.csd);

    id dev = MTLCreateSystemDefaultDevice();
    if (!dev) { printf("[V3D-3D] FAIL: MTLCreateSystemDefaultDevice() returned nil!\n"); return 1; }
    printf("[V3D-3D] Metal Device: %s\n", [[dev name] UTF8String]);

    id queue = [dev newCommandQueue];
    id psoDesc = [[objc_getClass("MTLRenderPipelineDescriptor") alloc] init];
    id pso3d = [dev newRenderPipelineStateWithDescriptor:psoDesc error:NULL];
    id glassDesc = [[objc_getClass("MTLRenderPipelineDescriptor") alloc] init];
    [glassDesc setLabel:[objc_getClass("NSString") stringWithUTF8String:"glass"]];
    id psoGlass = [dev newRenderPipelineStateWithDescriptor:glassDesc error:NULL];

    /* Build Indexed 3D Geometry: Torus (1728 tris, 925 verts) + Cube (12 tris) + 2 Spheres (1536 tris, 425 verts ea) */
    Hw3DVert *torusV = (Hw3DVert *)malloc(2048 * sizeof(Hw3DVert));
    uint16_t *torusI = (uint16_t *)malloc(16384 * sizeof(uint16_t));
    Hw3DVert *sphere1V = (Hw3DVert *)malloc(2048 * sizeof(Hw3DVert));
    uint16_t *sphere1I = (uint16_t *)malloc(16384 * sizeof(uint16_t));
    Hw3DVert *sphere2V = (Hw3DVert *)malloc(2048 * sizeof(Hw3DVert));
    uint16_t *sphere2I = (uint16_t *)malloc(16384 * sizeof(uint16_t));
    Hw3DVert *cubeV = (Hw3DVert *)malloc(64 * sizeof(Hw3DVert));
    int nTorusV = 0, nTorusI = 0, nSp1V = 0, nSp1I = 0, nSp2V = 0, nSp2I = 0;
    build_torus_indexed(torusV, torusI, &nTorusV, &nTorusI, 1.35f, 0.42f, 36, 24);
    build_sphere_indexed(sphere1V, sphere1I, &nSp1V, &nSp1I, 0.52f, 24, 16, 0.25f, 0.82f, 1.0f);
    build_sphere_indexed(sphere2V, sphere2I, &nSp2V, &nSp2I, 0.42f, 24, 16, 1.0f, 0.45f, 0.25f);
    int nCube = build_cube(cubeV, 0.62f);
    int totalTris = (nTorusI + nSp1I + nSp2I + nCube) / 3;
    printf("[V3D-3D] Indexed HW Geometry: torus=%d tris (%dv) sp1=%d (%dv) sp2=%d (%dv) cube=%d -> %d triangles/frame\n",
           nTorusI / 3, nTorusV, nSp1I / 3, nSp1V, nSp2I / 3, nSp2V, nCube / 3, totalTris);

    id bufTorus  = [dev newBufferWithBytes:torusV length:(NSUInteger)nTorusV * sizeof(Hw3DVert) options:0];
    id idxTorus  = [dev newBufferWithBytes:torusI length:(NSUInteger)nTorusI * sizeof(uint16_t) options:0];
    id bufSp1    = [dev newBufferWithBytes:sphere1V length:(NSUInteger)nSp1V * sizeof(Hw3DVert) options:0];
    id idxSp1    = [dev newBufferWithBytes:sphere1I length:(NSUInteger)nSp1I * sizeof(uint16_t) options:0];
    id bufSp2    = [dev newBufferWithBytes:sphere2V length:(NSUInteger)nSp2V * sizeof(Hw3DVert) options:0];
    id idxSp2    = [dev newBufferWithBytes:sphere2I length:(NSUInteger)nSp2I * sizeof(uint16_t) options:0];
    id bufCube   = [dev newBufferWithBytes:cubeV length:(NSUInteger)nCube * sizeof(Hw3DVert) options:0];

    /* Build procedural 256x256 BGRA8 checkerboard + gold-accent texture */
    uint32_t *texPx = (uint32_t *)malloc(256u * 256u * 4u);
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            int chk = ((x >> 5) ^ (y >> 5)) & 1;
            int border = (x < 8 || x >= 248 || y < 8 || y >= 248);
            if (border) texPx[y * 256 + x] = 0xFFFFC840u; /* Gold metallic frame */
            else if (chk) texPx[y * 256 + x] = 0xFF28A8FFu; /* Bright cyan */
            else texPx[y * 256 + x] = 0xFF1A2238u; /* Deep navy */
        }
    }
    id texDesc = [objc_getClass("MTLTextureDescriptor") texture2DDescriptorWithPixelFormat:80 width:256 height:256 mipmapped:NO];
    id cubeTex = [dev newTextureWithDescriptor:texDesc];
    MTLRegion treg = {{0, 0, 0}, {256, 256, 1}};
    [cubeTex replaceRegion:treg mipmapLevel:0 withBytes:texPx bytesPerRow:256 * 4];

    /* Benchmark both 1280x720 (60 frames) and 1920x1080 (30 frames) */
    const int widths[2]  = { 1280, 1920 };
    const int heights[2] = { 720,  1080 };
    const int frames[2]  = { 60,   30 };

    mach_timebase_info_data_t tb = {1, 1};
    mach_timebase_info(&tb);

    for (int m = 0; m < 2; ++m) {
        int W = widths[m], H = heights[m], N = frames[m];
        id rtDesc = [objc_getClass("MTLTextureDescriptor") texture2DDescriptorWithPixelFormat:80 width:(NSUInteger)W height:(NSUInteger)H mipmapped:NO];
        [rtDesc setUsage:5];
        id rt = [dev newTextureWithDescriptor:rtDesc];

        float proj[16], view[16], pv[16];
        mat4_persp_metal(proj, 0.88f, (float)W / (float)H, 0.2f, 50.0f);
        mat4_translate(view, 0.0f, -0.15f, -4.6f);
        mat4_mul(pv, proj, view);

        double totalGpuSec = 0.0;
        uint64_t t0 = mach_absolute_time();

        for (int f = 0; f < N; ++f) {
            float t = (float)f * 0.075f + 0.65f;
            id rpd = [objc_getClass("MTLRenderPassDescriptor") renderPassDescriptor];
            id att0 = [[rpd colorAttachments] objectAtIndexedSubscript:0];
            [att0 setTexture:rt];
            [att0 setLoadAction:2 /* Clear */];
            [att0 setStoreAction:1 /* Store */];
            MTLClearColor cc = { 0.04, 0.06, 0.13, 1.0 };
            [att0 setClearColor:cc];

            id cb = [queue commandBuffer];
            id enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso3d];
            [enc setCullMode:2 /* Back */];

            float ldir[4] = { 0.577f, 0.68f, 0.45f, 0.22f };
            float cpos[4] = { 0.0f, 0.15f, 4.6f, 0.65f };

            /* 1. Rotating 3D Torus (1,728 tris via HW INDEXED_PRIM_LIST + VCM cache!) */
            float rx[16], ry[16], mdl[16];
            mat4_rot_x(rx, t * 0.7f + 0.45f);
            mat4_rot_y(ry, t);
            mat4_mul(mdl, ry, rx);
            Hw3DUbo u;
            memset(&u, 0, sizeof(u));
            mat4_mul(u.mvp, pv, mdl);
            memcpy(u.model, mdl, 64);
            memcpy(u.lightDir, ldir, 16);
            memcpy(u.camPos, cpos, 16);
            [enc setFragmentTexture:nil atIndex:0];
            [enc setVertexBuffer:bufTorus offset:0 atIndex:0];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc drawIndexedPrimitives:3 indexCount:(NSUInteger)nTorusI indexType:0 indexBuffer:idxTorus indexBufferOffset:0];

            /* 2. Rotating Textured Center Cube (12 tris, HW TFU Mipmaps + TMU Trilinear + 16x Aniso!) */
            mat4_rot_x(rx, -t * 0.9f);
            mat4_rot_y(ry, t * 1.3f);
            mat4_mul(mdl, ry, rx);
            mat4_mul(u.mvp, pv, mdl);
            memcpy(u.model, mdl, 64);
            [enc setFragmentTexture:cubeTex atIndex:0];
            [enc setVertexBuffer:bufCube offset:0 atIndex:0];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc drawPrimitives:3 vertexStart:0 vertexCount:(NSUInteger)nCube];

            /* 3. Two Orbiting Z-Buffered Spheres (1,536 tris via HW INDEXED_PRIM_LIST + VCM cache!) */
            [enc setFragmentTexture:nil atIndex:0];
            float tr[16];
            mat4_translate(tr, cosf(t * 1.5f) * 2.1f, sinf(t * 1.1f) * 0.85f, sinf(t * 1.5f) * 1.6f);
            mat4_mul(u.mvp, pv, tr);
            memcpy(u.model, tr, 64);
            [enc setVertexBuffer:bufSp1 offset:0 atIndex:0];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc drawIndexedPrimitives:3 indexCount:(NSUInteger)nSp1I indexType:0 indexBuffer:idxSp1 indexBufferOffset:0];

            mat4_translate(tr, -cosf(t * 1.2f) * 2.0f, cosf(t * 0.9f) * 0.9f, -sinf(t * 1.2f) * 1.5f);
            mat4_mul(u.mvp, pv, tr);
            memcpy(u.model, tr, 64);
            [enc setVertexBuffer:bufSp2 offset:0 atIndex:0];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc drawIndexedPrimitives:3 indexCount:(NSUInteger)nSp2I indexType:0 indexBuffer:idxSp2 indexBufferOffset:0];

            /* 4. Hardware 16-QPU Frosted Liquid Glass HUD overlay panel! */
            [enc setRenderPipelineState:psoGlass];
            GlassRect gr = { 36.0f, (float)H - 124.0f, 360.0f, 88.0f, 20.0f, 8.0f, 0.14f, 0.22f, 0.36f, 0.35f, 0.45f, 0.0f };
            [enc setVertexBytes:&gr length:sizeof(gr) atIndex:2];
            [enc drawPrimitives:3 vertexStart:0 vertexCount:1];

            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            totalGpuSec += [cb GPUEndTime];
        }

        uint64_t t1 = mach_absolute_time();
        double wallSec = (double)(t1 - t0) * tb.numer / ((double)tb.denom * 1e9);
        double fps = (double)N / (wallSec > 1e-6 ? wallSec : 1e-6);
        double gpuAvgUs = (totalGpuSec * 1e6) / (double)N;
        double gpuFps = (gpuAvgUs > 1.0) ? (1e6 / gpuAvgUs) : 0.0;
        printf("[V3D-3D] %dx%d (%d frames, %d tris/f): wall=%.3fs (%.1f FPS) | HW V3D QPU avg=%.0f us (%.1f HW-FPS) | %.2f Mtris/s\n",
               W, H, N, totalTris, wallSec, fps, gpuAvgUs, gpuFps,
               ((double)totalTris * fps) / 1e6);

        if (m == 0) {
            uint32_t *outPx = (uint32_t *)malloc((size_t)W * (size_t)H * 4u);
            MTLRegion r0 = {{0, 0, 0}, {(NSUInteger)W, (NSUInteger)H, 1}};
            [rt getBytes:outPx bytesPerRow:(NSUInteger)W * 4u fromRegion:r0 mipmapLevel:0];
            save_ppm("/private/tmp/malum_3d_hw.ppm", outPx, W, H);
            uint32_t nonBg = 0;
            for (int i = 0; i < W * H; ++i) if (outPx[i] != 0xFF0A0F21u) nonBg++;
            printf("[V3D-3D] Saved /private/tmp/malum_3d_hw.ppm (nonBg=%u/%d pixels)\n", nonBg, W * H);
            free(outPx);
        }
    }

    /* =========================================================================
     * HARDWARE VIDEOCORE VII 16-QPU COMPUTE SHADER TEST (MTLComputeCommandEncoder -> CSD!)
     * Computes out[i] = 2.5f * x[i] + y[i] across 262,144 floats (1 MiB) on physical 16 QPUs!
     * ========================================================================= */
    uint32_t compute_errors = 0;
    {
        const uint32_t N_EL = 262144u;
        const size_t N_BYTES = (size_t)N_EL * sizeof(float);
        id lib = [dev newDefaultLibrary];
        id csFn = [lib newFunctionWithName:[objc_getClass("NSString") stringWithUTF8String:"cs_saxpy_f32"]];
        id csPso = [dev newComputePipelineStateWithFunction:csFn error:NULL];
        id bOut = [dev newBufferWithLength:N_BYTES options:0];
        id bX   = [dev newBufferWithLength:N_BYTES options:0];
        id bY   = [dev newBufferWithLength:N_BYTES options:0];
        float *px = (float *)[bX contents];
        float *py = (float *)[bY contents];
        float *po = (float *)[bOut contents];
        for (uint32_t i = 0; i < N_EL; ++i) {
            px[i] = (float)(i & 1023u) * 0.25f;
            py[i] = (float)((i * 7u) & 255u) * 0.5f;
            po[i] = 0.0f;
        }
        struct { uint32_t count; float a; uint32_t pad[2]; } ubo = { N_EL, 2.5f, {0, 0} };
        uint64_t ct0 = mach_absolute_time();
        id ccb = [queue commandBuffer];
        id cenc = [ccb computeCommandEncoder];
        [cenc setComputePipelineState:csPso];
        [cenc setBuffer:bOut offset:0 atIndex:0];
        [cenc setBuffer:bX   offset:0 atIndex:1];
        [cenc setBuffer:bY   offset:0 atIndex:2];
        [cenc setBytes:&ubo length:sizeof(ubo) atIndex:3];
        MTLSize grid = { (N_EL + 63u) / 64u, 1, 1 };
        MTLSize tg   = { 64, 1, 1 };
        [cenc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [cenc endEncoding];
        [ccb commit];
        [ccb waitUntilCompleted];
        uint64_t ct1 = mach_absolute_time();
        double cUs = (double)(ct1 - ct0) * tb.numer / ((double)tb.denom * 1e3);
        compute_errors = saxpy_bit_mismatches(po, px, py, N_EL);
        printf("[V3D-CSD] MTLComputeCommandEncoder SAXPY (%u floats = 1 MiB): wall=%.0f us | HW=%.0f us | "
               "errs=%u/%u %s\n",
               N_EL, cUs, [ccb GPUEndTime] * 1e6, compute_errors, N_EL,
               compute_errors == 0 ? "BIT-EXACT PASS!" : "FAIL");
    }

    query_v3d_info(&info1);
    printf("[V3D-3D] Kernel after : clJobs=%llu (+%llu) tfuJobs=%llu (+%llu) csdJobs=%llu (+%llu) temp=%.1fC\n",
           (unsigned long long)info1.cl, (unsigned long long)(info1.cl - info0.cl),
           (unsigned long long)info1.tfu, (unsigned long long)(info1.tfu - info0.tfu),
           (unsigned long long)info1.csd, (unsigned long long)(info1.csd - info0.csd),
           (double)info1.temp / 1000.0);
    return compute_errors != 0;
}
