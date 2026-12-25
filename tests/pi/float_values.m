// pow, powr, fmod and frexp at the values that are easy to get wrong without the instructions Apple's GPUs have,
// and shader arguments switched by a float or half function constant. The expectations are what an Apple M1
// returned (macOS 27.4), or C's exact fmod and frexp, which it agrees with in safe math.
// clang -O2 -fobjc-arc -framework Metal -framework Foundation float_values.m -o float_values
// ./float_values: ok / BAD / REFUSED per item, with every wrong value; exit code 1 unless all are ok
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static int gBad;

static NSString *const kMath =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Out { float pow, powr, fmod, frexp; int exponent; };\n"
     "kernel void values(device const float2 *in [[buffer(0)]], device Out *out [[buffer(1)]],\n"
     "                   uint i [[thread_position_in_grid]]) {\n"
     "  const float x = in[i].x, y = in[i].y;\n"
     "  int e;\n"
     "  out[i].pow = pow(x, y);\n"
     "  out[i].powr = powr(x, y);\n"
     "  out[i].fmod = fmod(x, y);\n"
     "  out[i].frexp = frexp(x, e);\n"
     "  out[i].exponent = e;\n"
     "}\n";

static NSString *const kSwitch =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "constant float f [[function_constant(0)]];\n"
     "constant half h [[function_constant(1)]];\n"
     "struct V { float4 p [[position]]; };\n"
     "vertex V vs(uint i [[vertex_id]]) {\n"
     "  V v; v.p = float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); return v;\n"
     "}\n"
     "struct F { float4 c [[color(0)]]; uint m [[sample_mask, function_constant(f)]]; };\n"
     "struct H { float4 c [[color(0)]]; uint m [[sample_mask, function_constant(h)]]; };\n"
     "fragment F fs_float() { F o; o.c = 1; o.m = 0; return o; }\n"
     "fragment H fs_half() { H o; o.c = 1; o.m = 0; return o; }\n";

struct out {
    float pow, powr, fmod, frexp;
    int exponent;
};

static void item(const char *name, int wrong, int checked) {
    printf("%-3s %-14s %d of %d wrong\n", wrong ? "BAD" : "ok", name, wrong, checked);
    gBad += wrong != 0;
}

static void refused(const char *name, NSError *error) {
    printf("REFUSED %s: %.300s\n", name, error ? error.localizedDescription.UTF8String : "no error given");
    gBad++;
}

static bool same(float got, float want, float error) {
    if (isnan(want) || isnan(got)) return isnan(want) && isnan(got);
    return got == want || fabsf(got - want) <= error * fabsf(want);
}

// NULL if the pipeline or the command buffer failed.
static id<MTLBuffer> compute(id<MTLComputePipelineState> pso, const float (*in)[2], NSUInteger n,
                             NSError **error) {
    id<MTLBuffer> ib = [gDevice newBufferWithBytes:in
                                            length:n * sizeof(in[0])
                                           options:MTLResourceStorageModeShared];
    id<MTLBuffer> ob = [gDevice newBufferWithLength:n * sizeof(struct out)
                                            options:MTLResourceStorageModeShared];
    memset(ob.contents, 0xee, ob.length);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    [e setBuffer:ib offset:0 atIndex:0];
    [e setBuffer:ob offset:0 atIndex:1];
    [e dispatchThreads:MTLSizeMake(n, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    *error = cb.error;
    return cb.status == MTLCommandBufferStatusCompleted ? ob : nil;
}

static void powers(id<MTLComputePipelineState> pso, const char *mode) {
    static const struct {
        float in[2], pow, powr;
    } k[] = {
        {{3, 0.75f}, 2.2795069f, 2.2795069f},
        {{7, 7}, 823543, 823543},
        {{5.5f, 0.1f}, 1.18586767f, 1.18586767f},
        {{-2, 2}, 4, NAN},
        {{-2, 3}, -8, NAN},
        {{-2, 0.5f}, NAN, NAN},
        {{-3, 0.75f}, NAN, NAN},
        {{-65536, 1}, -65536, NAN},
        {{5, 0}, 1, 1},
        {{0, 0}, 1, NAN},
        {{NAN, 0}, 1, NAN},
        {{0, 2}, 0, 0},
        {{0, -1}, INFINITY, INFINITY},
        {{INFINITY, -1}, 0, 0},
        {{1e6f, 1}, 1e6f, 1e6f},
    };
    enum { N = sizeof(k) / sizeof(k[0]) };
    float in[N][2];
    for (int i = 0; i < N; i++)
        memcpy(in[i], k[i].in, sizeof(in[i]));
    char name[2][24];
    snprintf(name[0], sizeof(name[0]), "pow %s", mode);
    snprintf(name[1], sizeof(name[1]), "powr %s", mode);
    NSError *error = nil;
    id<MTLBuffer> ob = compute(pso, in, N, &error);
    if (!ob) {
        refused(name[0], error);
        return;
    }
    const struct out *o = ob.contents;
    int wrong[2] = {0, 0};
    float worst = 0;
    for (int i = 0; i < N; i++) {
        const float got[2] = {o[i].pow, o[i].powr}, want[2] = {k[i].pow, k[i].powr};
        for (int j = 0; j < 2; j++) {
            if (isfinite(want[j]) && isfinite(got[j]) && want[j] != 0)
                worst = fmaxf(worst, fabsf(got[j] / want[j] - 1));
            // log2 and exp2 are approximations: how close they are is printed, not judged.
            if (same(got[j], want[j], 1e-3f)) continue;
            printf("  BAD %s(%g, %g) = %g, want %g\n", j ? "powr" : "pow", in[i][0], in[i][1], got[j],
                   want[j]);
            wrong[j]++;
        }
    }
    item(name[0], wrong[0], N);
    item(name[1], wrong[1], N);
    printf("    largest relative error of pow and powr, %s: %g\n", mode, worst);
}

// x = m * y for whole m and y: the remainder is 0, but a quotient that is a little too small makes it y.
static void remainders(id<MTLComputePipelineState> pso, const char *mode) {
    enum { SIDE = 64, MORE = 10, N = SIDE * SIDE + MORE };
    // The last four only count in safe math, where Metal asks for 0 ulp. With fast math its accuracy is "Undefined"
    // (Metal Shading Language Specification 4.1, 8.4), and the M1 gives -6e-6 and NaN for the last two.
    const int n = strcmp(mode, "fast") ? N : N - 4;
    static float in[N][2];
    for (int m = 0; m < SIDE; m++)
        for (int y = 0; y < SIDE; y++) {
            in[m * SIDE + y][0] = (float)((m + 1) * (y + 1));
            in[m * SIDE + y][1] = (float)(y + 1);
        }
    static const float more[MORE][2] = {{3, 0.75f},     {-3, 0.75f},  {1e9f, 1536}, {-1e9f, 1536},
                                        {7.5f, 2},      {-7.5f, 2},   {5.3f, 0.7f}, {-5.3f, 0.7f},
                                        {409.5f, 0.1f}, {1, INFINITY}};
    memcpy(in + SIDE * SIDE, more, sizeof(more));
    char name[24];
    snprintf(name, sizeof(name), "fmod %s", mode);
    NSError *error = nil;
    id<MTLBuffer> ob = compute(pso, in, N, &error);
    if (!ob) {
        refused(name, error);
        return;
    }
    const struct out *o = ob.contents;
    int wrong = 0, whole = 0;
    for (int i = 0; i < n; i++) {
        const float want = fmodf(in[i][0], in[i][1]);
        if (o[i].fmod == want) continue;
        whole += i < SIDE * SIDE && o[i].fmod == in[i][1];
        if (wrong++ < 8) printf("  BAD fmod(%g, %g) = %.9g, want %g\n", in[i][0], in[i][1], o[i].fmod, want);
    }
    item(name, wrong, n);
    if (whole) printf("    %d of them are y instead of 0\n", whole);
}

static void fractions(id<MTLComputePipelineState> pso, const char *mode) {
    static const float in[][2] = {
        {3, 1},           {-3, 1},     {1e9f, 1},    {0, 1},         {0.5f, 1},     {0x1p-126f, 1},
        {0x1.8p-127f, 1}, {1e-40f, 1}, {-1e-40f, 1}, {0x1p-149f, 1}, {INFINITY, 1}, {NAN, 1},
    };
    enum { N = sizeof(in) / sizeof(in[0]) };
    char name[24];
    snprintf(name, sizeof(name), "frexp %s", mode);
    NSError *error = nil;
    id<MTLBuffer> ob = compute(pso, in, N, &error);
    if (!ob) {
        refused(name, error);
        return;
    }
    const struct out *o = ob.contents;
    int wrong = 0;
    for (int i = 0; i < N; i++) {
        int e = 0;
        const float want = frexpf(in[i][0], &e);
        if (!isfinite(in[i][0])) e = 0; // C leaves it open, the M1 gives 0
        if (same(o[i].frexp, want, 0) && o[i].exponent == e) continue;
        printf("  BAD frexp(%g) = %g, %d, want %g, %d\n", in[i][0], o[i].frexp, o[i].exponent, want, e);
        wrong++;
    }
    item(name, wrong, N);
}

// The fragment writes 0 to its sample mask if the constant switches that output on: nothing is drawn then.
static int drawn(id<MTLLibrary> lib, NSString *name, MTLFunctionConstantValues *constants) {
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vs"];
    d.fragmentFunction = [lib newFunctionWithName:name constantValues:constants error:&error];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso =
        d.fragmentFunction ? [gDevice newRenderPipelineStateWithDescriptor:d error:&error] : nil;
    if (!pso) {
        refused(name.UTF8String, error);
        return -1;
    }
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                           width:4
                                                          height:4
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [gDevice newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
    rp.colorAttachments[0].texture = t;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:pso];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        refused(name.UTF8String, cb.error);
        return -1;
    }
    uint8_t px[4 * 4 * 4];
    [t getBytes:px bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
    return px[4 * 5] != 0;
}

static void switches(void) {
    NSError *error = nil;
    id<MTLLibrary> lib = [gDevice newLibraryWithSource:kSwitch options:nil error:&error];
    if (!lib) {
        refused("switches", error);
        return;
    }
    // 1e-40 is a denormal float and 0 as a half.
    static const struct {
        float value;
        bool on[2];
    } k[] = {{0, {0, 0}}, {-0.0f, {1, 1}}, {1.5f, {1, 1}}, {NAN, {1, 1}}, {1e-40f, {1, 0}}, {-1, {1, 1}}};
    int wrong = 0, checked = 0;
    for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
        const _Float16 half = (_Float16)k[i].value;
        MTLFunctionConstantValues *constants = [MTLFunctionConstantValues new];
        [constants setConstantValue:&k[i].value type:MTLDataTypeFloat atIndex:0];
        [constants setConstantValue:&half type:MTLDataTypeHalf atIndex:1];
        for (int j = 0; j < 2; j++) {
            const int d = drawn(lib, j ? @"fs_half" : @"fs_float", constants);
            if (d < 0) return;
            checked++;
            if (d == !k[i].on[j]) continue;
            printf("  BAD %s constant %g switches the argument %s\n", j ? "half" : "float", k[i].value,
                   d ? "off" : "on");
            wrong++;
        }
    }
    item("switches", wrong, checked);
}

int main(void) {
    @autoreleasepool {
        gDevice = MTLCreateSystemDefaultDevice();
        gQueue = [gDevice newCommandQueue];
        if (!gQueue) {
            printf("REFUSED no Metal device\n");
            return 1;
        }
        printf("%s, macOS %s\n", gDevice.name.UTF8String,
               NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
        for (int fast = 0; fast < 2; fast++) {
            const char *mode = fast ? "fast" : "safe";
            MTLCompileOptions *options = [MTLCompileOptions new];
            options.mathMode = fast ? MTLMathModeFast : MTLMathModeSafe;
            options.mathFloatingPointFunctions =
                fast ? MTLMathFloatingPointFunctionsFast : MTLMathFloatingPointFunctionsPrecise;
            NSError *error = nil;
            id<MTLLibrary> lib = [gDevice newLibraryWithSource:kMath options:options error:&error];
            id<MTLFunction> f = [lib newFunctionWithName:@"values"];
            id<MTLComputePipelineState> pso =
                f ? [gDevice newComputePipelineStateWithFunction:f error:&error] : nil;
            if (!pso) {
                refused(mode, error);
                continue;
            }
            powers(pso, mode);
            remainders(pso, mode);
            fractions(pso, mode);
        }
        switches();
        printf(gBad ? "%d items are not ok\n" : "all ok\n", gBad);
    }
    return gBad != 0;
}
