// Values Metal defines and that are easy to get wrong on another GPU: compare-exchange results, SIMD and
// quad-group functions, bool indices, saturating conversions, sRGB packing, border colours, bicubic
// filtering, 1D arrays, and a few device queries. Every expectation is what Apple's GPU returns (this
// program passes on an M1); SIMD-group results are computed for the pipeline's own width.
// clang -O2 -fobjc-arc -framework Metal -framework Foundation metal_values.m -o metal_values
// ./metal_values [-v] [name...]: ok / BAD / REFUSED per item; exit code 1 unless all are ok
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static const char *gItem;
static int gVerbose, gWrong, gChecked, gRefused, gItemsBad;

#define HEAD "#include <metal_stdlib>\nusing namespace metal;\n"

static void refused(NSString *why) {
    printf("REFUSED  %-14s %.300s\n", gItem, why.UTF8String);
    gRefused = 1;
}

static bool check(bool ok, NSString *format, ...) NS_FORMAT_FUNCTION(2, 3);
static bool check(bool ok, NSString *format, ...) {
    gChecked++;
    if (ok && !gVerbose) return true;
    if (!ok && ++gWrong > 12 && !gVerbose) return false;
    va_list ap;
    va_start(ap, format);
    NSString *s = [[NSString alloc] initWithFormat:format arguments:ap];
    va_end(ap);
    printf("  %s %-14s %s\n", ok ? "ok " : "BAD", gItem, s.UTF8String);
    return ok;
}

static id<MTLLibrary> library(NSString *source) {
    NSError *error = nil;
    id<MTLLibrary> lib = [gDevice newLibraryWithSource:source options:nil error:&error];
    if (!lib) refused(error.localizedDescription);
    return lib;
}

static id<MTLComputePipelineState> pipeline(id<MTLLibrary> lib, NSString *name) {
    if (!lib) return nil;
    NSError *error = nil;
    id<MTLComputePipelineState> pso =
        [gDevice newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
    if (!pso) refused([NSString stringWithFormat:@"%@: %@", name, error.localizedDescription]);
    return pso;
}

static bool finish(id<MTLCommandBuffer> cb, NSString *what) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return true;
    refused([NSString stringWithFormat:@"%@: %@", what, cb.error.localizedDescription]);
    return false;
}

static id<MTLBuffer> buffer(const void *bytes, size_t length) {
    id<MTLBuffer> b = [gDevice newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (bytes)
        memcpy(b.contents, bytes, length);
    else
        memset(b.contents, 0xee, length);
    return b;
}

static bool run(id<MTLComputePipelineState> pso, NSArray<id<MTLBuffer>> *buffers, id<MTLTexture> texture,
                id<MTLSamplerState> sampler, NSUInteger threads, NSUInteger group) {
    if (!pso) return false;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    [e setComputePipelineState:pso];
    for (NSUInteger i = 0; i < buffers.count; i++)
        [e setBuffer:buffers[i] offset:0 atIndex:i];
    if (texture) [e setTexture:texture atIndex:0];
    if (sampler) [e setSamplerState:sampler atIndex:0];
    [e dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(group, 1, 1)];
    [e endEncoding];
    return finish(cb, pso.label ?: @"kernel");
}

// ---- 1. atomic_compare_exchange_weak_explicit: memory, return value and 'expected' of every thread
static void cas(void) {
    id<MTLLibrary> lib = library(
        @HEAD
        "kernel void own(device atomic_uint *mem [[buffer(0)]], device uint4 *out [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) {\n"
        "  uint expected = i & 1 ? 7777 : i * 3;\n" // every other thread expects the wrong value
        "  bool ok = false; int tries = 0;\n"
        "  do { uint e = expected;\n"
        "    ok = atomic_compare_exchange_weak_explicit(mem + i, &e, i + 100000, memory_order_relaxed,\n"
        "                                               memory_order_relaxed);\n"
        "    out[i] = uint4(ok, e, ++tries, 1);\n"
        "  } while (!ok && out[i].y == expected && tries < 1000);\n}\n"
        "kernel void once(device atomic_uint *mem [[buffer(0)]], device uint4 *out [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) {\n"
        "  uint e = i * 3;\n"
        "  bool ok = atomic_compare_exchange_weak_explicit(mem + i, &e, i + 100000, memory_order_relaxed,\n"
        "                                                  memory_order_relaxed);\n"
        "  out[i] = ok ? uint4(1, e, 0, 1) : uint4(0, e, 0, 1);\n}\n"
        "kernel void local(threadgroup atomic_uint *mem [[threadgroup(0)]], device uint4 *out "
        "[[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]], uint l [[thread_position_in_threadgroup]]) {\n"
        "  atomic_store_explicit(mem + l, i * 3, memory_order_relaxed);\n"
        "  uint e = i & 1 ? 7777 : i * 3;\n"
        "  bool ok = atomic_compare_exchange_weak_explicit(mem + l, &e, i + 100000, memory_order_relaxed,\n"
        "                                                  memory_order_relaxed);\n"
        "  out[i] = uint4(ok, e, atomic_load_explicit(mem + l, memory_order_relaxed), 1);\n}\n"
        // one location for all: each thread takes a ticket, the one it saw when it succeeded
        "kernel void ticket(device atomic_uint *mem [[buffer(0)]], device uint4 *out [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) {\n"
        "  uint e = atomic_load_explicit(mem, memory_order_relaxed); uint wins = 0;\n"
        "  while (!atomic_compare_exchange_weak_explicit(mem, &e, e + 1, memory_order_relaxed,\n"
        "                                                memory_order_relaxed)) wins++;\n"
        "  out[i] = uint4(1, e, wins, 1);\n}\n");
    enum { N = 96 };
    uint32_t init[N];
    for (uint32_t i = 0; i < N; i++)
        init[i] = i * 3;
    for (int kind = 0; kind < 4; kind++) {
        NSString *name = @[ @"own", @"once", @"local", @"ticket" ][kind];
        id<MTLComputePipelineState> pso = pipeline(lib, name);
        if (!pso) continue;
        id<MTLBuffer> mem = buffer(init, sizeof(init)), out = buffer(NULL, N * 16);
        if (kind == 3) *(uint32_t *)mem.contents = 0;
        if (kind == 2) {
            id<MTLCommandBuffer> cb = [gQueue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:pso];
            [e setBuffer:out offset:0 atIndex:1];
            [e setThreadgroupMemoryLength:32 * 4 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(N / 32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [e endEncoding];
            if (!finish(cb, name)) continue;
        } else if (!run(pso, @[ mem, out ], nil, nil, N, 32))
            continue;
        const uint32_t *m = mem.contents, *o = out.contents;
        uint32_t seen[N] = {0};
        for (uint32_t i = 0; i < N; i++, o += 4) {
            if (kind == 3) {
                if (check(o[1] < N && !seen[o[1]], @"ticket[%u]: ticket %u", i, o[1])) seen[o[1]] = 1;
                continue;
            }
            const bool want = kind == 1 || !(i & 1);
            const uint32_t now = kind == 2 ? o[2] : m[i];
            check(o[0] == want && o[1] == i * 3 && now == (want ? i + 100000 : i * 3),
                  @"%@[%u]: returned %u (want %d), expected became %u, memory %u", name, i, o[0], want, o[1],
                  now);
        }
        if (kind == 3) check(m[0] == N, @"ticket: memory %u, want %u", m[0], (uint32_t)N);
    }
}

// ---- 2. quad_broadcast_first: the first active lane of the thread's own quad
// The atomics keep the branches real: without them Apple's compiler computes both sides for every lane.
static void quad_first(void) {
    id<MTLLibrary> lib = library(
        @HEAD
        "kernel void q(device uint4 *out [[buffer(0)]], device atomic_uint *at [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]],\n"
        "    uint lane [[thread_index_in_quadgroup]]) {\n"
        "  uint all = quad_broadcast_first(i + 1000), some = 0, turn = 0;\n"
        "  if (lane >= 2) some = quad_broadcast_first(atomic_fetch_add_explicit(at + i, 1, "
        "memory_order_relaxed) + i + 2000);\n"
        "  if (lane != (i / 4) % 4)\n"
        "    turn = quad_broadcast_first(atomic_fetch_and_explicit(at + i, 0, memory_order_relaxed) * 0 + i "
        "+ 3000);\n"
        "  float3 f = quad_broadcast_first(float3(i, i * 0.5f, -float(i)));\n"
        "  short s = quad_broadcast_first(short(-int(i)));\n"
        "  bool vec = all == uint(f.x) + 1000 && f.y == f.x * 0.5f && f.z == -f.x && s == short(-f.x);\n"
        "  out[i] = uint4(all, some, turn, vec);\n}\n");
    enum { N = 64 };
    uint32_t zero[N] = {0};
    id<MTLBuffer> out = buffer(NULL, N * 16);
    if (!run(pipeline(lib, @"q"), @[ out, buffer(zero, sizeof(zero)) ], nil, nil, N, N)) return;
    const uint32_t *o = out.contents;
    for (uint32_t i = 0; i < N; i++, o += 4) {
        const uint32_t base = i & ~3u, lane = i & 3, skip = (i / 4) % 4;
        const uint32_t some = lane >= 2 ? base + 2 + 2000 : 0;
        const uint32_t turn = lane != skip ? base + (skip == 0) + 3000 : 0;
        check(o[0] == base + 1000 && o[1] == some && o[2] == turn && o[3] == 1,
              @"[%u]: %u %u %u vec %u, want %u %u %u 1", i, o[0], o[1], o[2], o[3], base + 1000, some, turn);
    }
}

// ---- 3. simd_shuffle_and_fill_up / _down, with and without modulo, shifts 0 .. the full width
static void fill(void) {
    enum { N = 64 };
    id<MTLLibrary> probe = library(@HEAD "kernel void w(device uint *o [[buffer(0)]],\n"
                                         "    uint i [[thread_position_in_grid]]) { o[i] = simd_sum(1u); }");
    id<MTLComputePipelineState> p = pipeline(probe, @"w");
    if (!p) return;
    const uint32_t w = (uint32_t)p.threadExecutionWidth;
    const uint32_t shifts[] = {0, 1, 3, w / 2, w - 1, w}, mods[] = {0, 4, 8, 16};
    for (int m = 0; m < 4; m++) {
        const uint32_t mod = mods[m] ? mods[m] : w;
        for (int s = 0; s < 6; s++) {
            const uint32_t d = shifts[s];
            if (d > mod) continue;
            NSString *args = mods[m] ? [NSString stringWithFormat:@"%u, %u", d, mods[m]] : @(d).stringValue;
            NSString *src = [NSString
                stringWithFormat:
                    @HEAD
                    "kernel void f(device uint4 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
                    "  float2 a = float2(i, -float(i)), b = a + float2(1000, -1000);\n"
                    "  float2 up = simd_shuffle_and_fill_up(a, b, %@), dn = simd_shuffle_and_fill_down(a, b, "
                    "%@);\n"
                    "  out[i] = uint4(uint(up.x), uint(dn.x), up.y == -up.x, dn.y == -dn.x);\n}\n",
                    args, args];
            id<MTLBuffer> out = buffer(NULL, N * 16);
            if (!run(pipeline(library(src), @"f"), @[ out ], nil, nil, N, N)) return;
            const uint32_t *o = out.contents;
            for (uint32_t i = 0; i < N; i++, o += 4) {
                const uint32_t l = i % mod, seg = i - l;
                const uint32_t up = l >= d ? i - d : seg + l + mod - d + 1000;
                const uint32_t dn = l + d < mod ? i + d : seg + l + d - mod + 1000;
                check(o[0] == up && o[1] == dn && o[2] && o[3],
                      @"width %u, modulo %u, shift %u [%u]: up %u down %u, want %u %u", w, mods[m], d, i,
                      o[0], o[1], up, dn);
            }
        }
    }
}

// ---- 4. threads_per_threadgroup / dispatch_threads_per_threadgroup in edge groups (more: grid_size.m)
static void edges(void) {
    id<MTLLibrary> lib = library(
        @HEAD "kernel void e(device uint2 *out [[buffer(0)]], uint i [[thread_position_in_grid]],\n"
              "    uint now [[threads_per_threadgroup]], uint asked [[dispatch_threads_per_threadgroup]]) {\n"
              "  out[i] = uint2(now, asked);\n}\n");
    id<MTLComputePipelineState> pso = pipeline(lib, @"e");
    for (uint32_t n = 33; n <= 100; n += 67) {
        id<MTLBuffer> out = buffer(NULL, n * 8);
        if (!run(pso, @[ out ], nil, nil, n, 32)) return;
        const uint32_t *o = out.contents;
        for (uint32_t i = 0; i < n; i++, o += 2) {
            const uint32_t want = i / 32 == n / 32 ? n % 32 : 32;
            check(o[0] == want && o[1] == 32, @"%u threads [%u]: %u %u, want %u 32", n, i, o[0], o[1], want);
        }
    }
}

// ---- 5. v[b] with a bool index
// Writing a float4 this way isn't checked: an M1 also changes component b + 2 then, which nobody should copy.
static void bool_index(void) {
    id<MTLLibrary> lib = library(
        @HEAD "kernel void b(device const uint *in [[buffer(0)]], device float4 *out [[buffer(1)]],\n"
              "    device const packed_float2 *vec [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
              "  bool x = in[i] > 5;\n"
              "  float2 v = float2(vec[i]); float4 w = float4(v, v * 2);\n"
              "  float2 r = v; r[x] = 50; float4 q = w; q[uint(x)] = 60;\n"
              "  out[i * 2] = float4(v[x], w[x], r);\n"
              "  out[i * 2 + 1] = q;\n}\n"
              "kernel void a(device const uint *in [[buffer(0)]], device float4 *out [[buffer(1)]],\n"
              "    uint i [[thread_position_in_grid]]) {\n"
              "  bool x = in[i] > 5; float arr[2] = { float(i), float(i) + 100 };\n"
              "  float before = arr[x]; arr[x] = 7; float2x2 m = float2x2(float2(1, 2), float2(3, 4));\n"
              "  out[i] = float4(before, arr[0], arr[1], m[x][!x]);\n}\n");
    enum { N = 32 };
    uint32_t in[N];
    float vec[N * 2];
    for (int i = 0; i < N; i++)
        in[i] = (i * 7) % 11, vec[i * 2] = i + 1, vec[i * 2 + 1] = -i - 0.5f;
    id<MTLBuffer> ib = buffer(in, sizeof(in)), out = buffer(NULL, N * 32);
    if (run(pipeline(lib, @"b"), @[ ib, out, buffer(vec, sizeof(vec)) ], nil, nil, N, N)) {
        const float *o = out.contents;
        for (int i = 0; i < N; i++, o += 8) {
            const int x = in[i] > 5;
            const float *v = vec + i * 2;
            const float want[8] = {v[x],          v[x],          x ? v[0] : 50, x ? 50 : v[1],
                                   x ? v[0] : 60, x ? 60 : v[1], v[0] * 2,      v[1] * 2};
            check(!memcmp(o, want, 32), @"vector [%d] index %d: %g %g | %g %g | %g %g %g %g", i, x, o[0],
                  o[1], o[2], o[3], o[4], o[5], o[6], o[7]);
        }
    }
    out = buffer(NULL, N * 16);
    if (run(pipeline(lib, @"a"), @[ ib, out ], nil, nil, N, N)) {
        const float *o = out.contents;
        for (int i = 0; i < N; i++, o += 4) {
            const int x = in[i] > 5;
            const float want[4] = {i + 100 * x, x ? i : 7, x ? 7 : i + 100, x ? 3 : 2};
            check(!memcmp(o, want, 16), @"array [%d] index %d: %g %g %g %g", i, x, o[0], o[1], o[2], o[3]);
        }
    }
}

// ---- 6. float and half to narrow integers
static double clampd(double v, double lo, double hi) {
    return isnan(v) ? 0 : trunc(fmin(fmax(v, lo), hi));
}
static void convert(void) {
    static const float x[] = {0,      -0.0f,    0.99f,  -0.99f, 1.5f,     -1.5f,     126.9f, 127,     128,
                              200.7f, 255,      255.9f, 256,    300,      -127.5f,   -128,   -128.9f, -129,
                              -300,   32766.9f, 32767,  32768,  40000,    65504,     65535,  65536,   70000,
                              -32767, -32768,   -32769, -40000, -65504,   -70000,    1e9f,   -1e9f,   3e9f,
                              5e9f,   -3e9f,    1e20f,  -1e20f, INFINITY, -INFINITY, NAN,    -NAN,    1e-20f};
    enum { N = sizeof(x) / sizeof(x[0]) };
    id<MTLLibrary> lib = library(
        @HEAD
        "struct R { int v[12]; };\n"
        "template <typename T> void go(device R *out, T f, uint i) {\n"
        "  device R &r = out[i];\n"
        "  r.v[0] = char(f); r.v[1] = uchar(f); r.v[2] = short(f); r.v[3] = ushort(f);\n"
        "  r.v[4] = int(f); r.v[5] = as_type<int>(uint(f));\n"
        "  vec<T, 2> p = vec<T, 2>(f, 1);\n"
        "  r.v[6] = char2(p).x; r.v[7] = uchar2(p).x; r.v[8] = short2(p).x; r.v[9] = ushort2(p).x;\n"
        "  r.v[10] = int2(p).x; r.v[11] = as_type<int>(uint2(p).x);\n}\n"
        "kernel void f(device const float *in [[buffer(0)]], device R *out [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) { go(out, in[i], i); }\n"
        "kernel void h(device const half *in [[buffer(0)]], device R *out [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) { go(out, in[i], i); }\n"
        // stored narrow, not widened
        "struct S { char c; uchar uc; short s; ushort us; };\n"
        "kernel void n(device const float *in [[buffer(0)]], device S *out [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) { float f = in[i]; out[i] = { char(f), uchar(f), short(f),\n"
        "    ushort(f) }; }\n");
    static const char *kTo[] = {"char", "uchar", "short", "ushort", "int", "uint"};
    static const double lo[] = {-128, 0, -32768, 0, -2147483648.0, 0};
    static const double hi[] = {127, 255, 32767, 65535, 2147483647.0, 4294967295.0};
    __fp16 half[N];
    for (int i = 0; i < N; i++)
        half[i] = (__fp16)x[i];
    for (int k = 0; k < 3; k++) {
        id<MTLBuffer> in = k == 1 ? buffer(half, sizeof(half)) : buffer(x, sizeof(x)),
                      out = buffer(NULL, N * 48);
        if (!run(pipeline(lib, @[ @"f", @"h", @"n" ][k]), @[ in, out ], nil, nil, N, N)) continue;
        for (int i = 0; i < N; i++) {
            const double v = k == 1 ? (double)half[i] : (double)x[i];
            for (int t = 0; t < (k == 2 ? 4 : 12); t++) {
                const double want = clampd(v, lo[t % 6], hi[t % 6]);
                double got;
                if (k == 2) {
                    const uint8_t *s = (const uint8_t *)out.contents + i * 6;
                    got = t == 0   ? (double)(int8_t)s[0]
                          : t == 1 ? (double)s[1]
                          : t == 2 ? (double)*(const int16_t *)(s + 2)
                                   : (double)*(const uint16_t *)(s + 4);
                } else {
                    const int32_t r = ((const int32_t *)out.contents)[i * 12 + t];
                    got = t % 6 == 5 ? (double)(uint32_t)r : (double)r;
                }
                check(got == want, @"%s %g to %s%s: %.0f, want %.0f", k == 1 ? "half" : "float", v,
                      kTo[t % 6],
                      t > 5    ? "2"
                      : k == 2 ? " in memory"
                               : "",
                      got, want);
            }
        }
    }
}

// The same, but computed from a function constant before the shader runs. Only values inside the range: for the
// others Apple's compiler leaves the result undefined (an M1 doesn't even store it).
static void convert_constant(void) {
    static const float x[] = {0,      1.9f,  -1.9f, 126.9f, -127.9f, 254.9f, 32766,
                              -32767, 65534, 2e9f,  -2e9f,  3e9f,    4e9f};
    static const double lo[] = {-128, 0, -32768, 0, -2147483648.0, 0};
    static const double hi[] = {127, 255, 32767, 65535, 2147483647.0, 4294967295.0};
    static const char *kTo[] = {"char", "uchar", "short", "ushort", "int", "uint"};
    id<MTLLibrary> lib = library(@HEAD "constant float K [[function_constant(0)]];\n"
                                       "constant char A = char(K); constant uchar B = uchar(K);\n"
                                       "constant short C = short(K); constant ushort D = ushort(K);\n"
                                       "constant int E = int(K); constant uint F = uint(K);\n"
                                       "kernel void f(device int *out [[buffer(0)]]) {\n"
                                       "  out[0] = A; out[1] = B; out[2] = C; out[3] = D; out[4] = E;\n"
                                       "  out[5] = as_type<int>(F); }\n");
    for (unsigned i = 0; i < sizeof(x) / sizeof(x[0]); i++) {
        MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
        [v setConstantValue:&x[i] type:MTLDataTypeFloat atIndex:0];
        NSError *e = nil;
        id<MTLFunction> f = [lib newFunctionWithName:@"f" constantValues:v error:&e];
        id<MTLComputePipelineState> ps = f ? [gDevice newComputePipelineStateWithFunction:f error:&e] : nil;
        id<MTLBuffer> out = buffer(NULL, 24);
        check(ps != nil, @"constant %g: %@", x[i], e.localizedDescription);
        if (!ps || !run(ps, @[ out ], nil, nil, 1, 1)) continue;
        for (int t = 0; t < 6; t++) {
            if (clampd(x[i], lo[t], hi[t]) != trunc(x[i])) continue;
            const int32_t r = ((const int32_t *)out.contents)[t];
            const double got = t == 5 ? (double)(uint32_t)r : (double)r, want = clampd(x[i], lo[t], hi[t]);
            check(got == want, @"constant %g to %s: %.0f, want %.0f", x[i], kTo[t], got, want);
        }
    }
}

// ---- 7. pack_*_to_srgb_unorm4x8 / unpack_unorm4x8_srgb_to_*
static double to_linear(double c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
static double to_srgb(double c) {
    c = isnan(c) ? 0 : fmin(fmax(c, 0), 1);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055;
}
static void srgb(void) {
    id<MTLLibrary> lib = library(
        @HEAD
        "kernel void u(device float4 *out [[buffer(0)]], device float4 *outh [[buffer(1)]],\n"
        "    uint i [[thread_position_in_grid]]) {\n"
        "  uint p = i | (255 - i) << 8 | (i ^ 85) << 16 | i << 24;\n"
        "  out[i] = unpack_unorm4x8_srgb_to_float(p); outh[i] = float4(unpack_unorm4x8_srgb_to_half(p));\n}\n"
        "kernel void p(device uint2 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
        "  float x = (float(i) - 64) / 1024; float4 c = float4(x, 1 - x, x * x, x);\n"
        "  out[i] = uint2(pack_float_to_srgb_unorm4x8(c), pack_half_to_srgb_unorm4x8(half4(c)));\n}\n");
    id<MTLBuffer> f = buffer(NULL, 256 * 16), h = buffer(NULL, 256 * 16);
    if (run(pipeline(lib, @"u"), @[ f, h ], nil, nil, 256, 32))
        for (int i = 0; i < 256; i++) {
            const double in[4] = {i / 255., (255 - i) / 255., (i ^ 85) / 255., i / 255.};
            for (int c = 0; c < 4; c++) {
                const double want = c < 3 ? to_linear(in[c]) : in[c];
                const double a = ((float *)f.contents)[i * 4 + c], b = ((float *)h.contents)[i * 4 + c];
                check(fabs(a - want) < 6e-4 && fabs(b - want) < 1.2e-3,
                      @"unpack %d.%c: %.5f, half %.5f, want %.5f", i, "rgba"[c], a, b, want);
            }
        }
    enum { N = 1152 };
    id<MTLBuffer> p = buffer(NULL, N * 8);
    if (run(pipeline(lib, @"p"), @[ p ], nil, nil, N, 32))
        for (int i = 0; i < N; i++) {
            const double x = (i - 64) / 1024., in[4] = {x, 1 - x, x * x, x};
            for (int c = 0; c < 4; c++) {
                const double want = 255 * (c < 3 ? to_srgb(in[c]) : fmin(fmax(in[c], 0), 1));
                const int a = ((uint8_t *)p.contents)[i * 8 + c], b = ((uint8_t *)p.contents)[i * 8 + 4 + c];
                check(fabs(a - want) < 0.75 && fabs(b - want) < 0.9, @"pack %g.%c: %d, half %d, want %.2f",
                      in[c], "rgba"[c], a, b, want);
            }
        }
}

// ---- 8, 9. samplers: made by the app and constexpr, in a kernel and in a fragment function
enum { TW = 8, TH = 8 };
static float texel(int x, int y) {
    return (float)((x * 5 + y * 3) % 13) / 13;
}
static id<MTLTexture> picture(void) {
    MTLTextureDescriptor *d =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                           width:TW
                                                          height:TH
                                                       mipmapped:NO];
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [gDevice newTextureWithDescriptor:d];
    __fp16 px[TH][TW][4];
    for (int y = 0; y < TH; y++)
        for (int x = 0; x < TW; x++)
            px[y][x][0] = texel(x, y), px[y][x][1] = x, px[y][x][2] = y, px[y][x][3] = 0.5;
    [t replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:px bytesPerRow:TW * 8];
    return t;
}

// samples at coord[i]; fragment: one pixel per coordinate of a N x 1 RGBA32Float target
static bool sampled(id<MTLLibrary> lib, NSString *fn, bool fragment, id<MTLSamplerState> smp,
                    const float *coord, int n, float *result) {
    id<MTLTexture> t = picture();
    id<MTLBuffer> in = buffer(coord, n * 8), out = buffer(NULL, n * 16);
    if (!fragment) {
        if (!run(pipeline(lib, [@"k_" stringByAppendingString:fn]), @[ in, out ], t, smp, n, 32))
            return false;
        memcpy(result, out.contents, n * 16);
        return true;
    }
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                           width:n
                                                          height:1
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [gDevice newTextureWithDescriptor:td];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"full"];
    pd.fragmentFunction = [lib newFunctionWithName:[@"f_" stringByAppendingString:fn]];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    NSError *error = nil;
    id<MTLRenderPipelineState> pso = [gDevice newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!pso) {
        refused([NSString stringWithFormat:@"f_%@: %@", fn, error.localizedDescription]);
        return false;
    }
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:pso];
    [e setFragmentBuffer:in offset:0 atIndex:0];
    [e setFragmentTexture:t atIndex:0];
    if (smp) [e setFragmentSamplerState:smp atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (!finish(cb, fn)) return false;
    [target getBytes:result bytesPerRow:n * 16 fromRegion:MTLRegionMake2D(0, 0, n, 1) mipmapLevel:0];
    return true;
}

static NSString *sampler_source(NSArray<NSArray<NSString *> *> *constexprs) {
    NSMutableString *s = [NSMutableString
        stringWithString:@HEAD
        "vertex float4 full(uint v [[vertex_id]]) { return float4(v == 1 ? 3 : -1, v == 2 ? 3 : -1, 0, 1); "
        "}\n"
        "kernel void k_app(device const float2 *c [[buffer(0)]], device float4 *out [[buffer(1)]],\n"
        "    texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], uint i "
        "[[thread_position_in_grid]]) {\n"
        "  out[i] = t.sample(s, c[i], level(0)); }\n"
        "fragment float4 f_app(float4 p [[position]], device const float2 *c [[buffer(0)]],\n"
        "    texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  return t.sample(s, c[uint(p.x)], level(0)); }\n"];
    for (NSArray<NSString *> *c in constexprs)
        [s appendFormat:
                @"constexpr sampler s_%@(%@);\n"
                 "kernel void k_%@(device const float2 *c [[buffer(0)]], device float4 *out [[buffer(1)]],\n"
                 "    texture2d<float> t [[texture(0)]], uint i [[thread_position_in_grid]]) {\n"
                 "  out[i] = t.sample(s_%@, c[i], level(0)); }\n"
                 "fragment float4 f_%@(float4 p [[position]], device const float2 *c [[buffer(0)]],\n"
                 "    texture2d<float> t [[texture(0)]]) { return t.sample(s_%@, c[uint(p.x)], level(0)); "
                 "}\n",
                c[0], c[1], c[0], c[0], c[0], c[0]];
    return s;
}

static void bspline(float t, float w[4]) {
    w[0] = (1 - t) * (1 - t) * (1 - t) / 6, w[1] = (3 * t * t * t - 6 * t * t + 4) / 6;
    w[2] = (-3 * t * t * t + 3 * t * t + 3 * t + 1) / 6, w[3] = t * t * t / 6;
}
static void catmull(float t, float w[4]) {
    w[0] = ((-t + 2) * t - 1) * t / 2, w[1] = ((3 * t - 5) * t * t + 2) / 2;
    w[2] = ((-3 * t + 4) * t + 1) * t / 2, w[3] = (t - 1) * t * t / 2;
}
static float cubic(void (*weights)(float, float[4]), float u, float v) { // clamp to edge
    const float x = u * TW - 0.5f, y = v * TH - 0.5f;
    const int x0 = (int)floorf(x), y0 = (int)floorf(y);
    float wx[4], wy[4], sum = 0;
    weights(x - x0, wx), weights(y - y0, wy);
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {
            const int px = x0 - 1 + i, py = y0 - 1 + j;
            sum += wx[i] * wy[j] *
                   texel(px < 0     ? 0
                         : px >= TW ? TW - 1
                                    : px,
                         py < 0     ? 0
                         : py >= TH ? TH - 1
                                    : py);
        }
    return sum;
}

static void bicubic(void) {
    enum { N = 64 };
    float c[N][2], got[N][4];
    for (int i = 0; i < N; i++)
        c[i][0] = (i % 13 + 0.37f) / 13, c[i][1] = (i % 7 + 0.61f) / 7;
    id<MTLLibrary> lib = library(sampler_source(@[ @[ @"cubic", @"filter::bicubic" ] ]));
    if (!lib) return;
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    id<MTLSamplerState> app = nil;
    @try { // no public name: the value the shading language's filter has
        d.minFilter = d.magFilter = (MTLSamplerMinMagFilter)2;
        app = [gDevice newSamplerStateWithDescriptor:d];
    } @catch (NSException *e) {
        printf("  --  %-14s MTLSamplerMinMagFilter 2: %s\n", gItem, e.reason.UTF8String);
    }
    for (int k = 0; k < 4; k++) {
        if (k >= 2 && !app) continue;
        if (!sampled(lib, k < 2 ? @"cubic" : @"app", k & 1, k < 2 ? nil : app, c[0], N, got[0])) continue;
        float worst_b = 0, worst_c = 0;
        for (int i = 0; i < N; i++) {
            worst_b = fmaxf(worst_b, fabsf(got[i][0] - cubic(bspline, c[i][0], c[i][1])));
            worst_c = fmaxf(worst_c, fabsf(got[i][0] - cubic(catmull, c[i][0], c[i][1])));
        }
        check(fminf(worst_b, worst_c) < 0.012f, @"%s, %s: off by %.4f from a B-spline, %.4f from Catmull-Rom",
              k < 2 ? "constexpr" : "app's sampler", k & 1 ? "fragment" : "kernel", worst_b, worst_c);
        printf("  --  %-14s %s, %s: B-spline %.4f, Catmull-Rom %.4f\n", gItem, k < 2 ? "constexpr" : "app's",
               k & 1 ? "fragment" : "kernel", worst_b, worst_c);
    }
}

static void border(void) {
    static const float c[][2] = {{-0.5, 0.3f}, {1.5, 0.3f},    {0.3f, -0.4f}, {0.3f, 1.7f},
                                 {-1, -1},     {0.32f, 0.44f}, {0, 0.4375f},  {1, 0.4375f}};
    enum { N = 8 };
    NSArray *names = @[ @"transparent_black", @"opaque_black", @"opaque_white" ];
    NSMutableArray *all = [NSMutableArray array];
    for (NSString *n in names)
        for (NSString *f in @[ @"nearest", @"linear" ])
            [all addObject:@[
                [NSString stringWithFormat:@"%@_%@", n, f],
                [NSString stringWithFormat:@"address::clamp_to_border, border_color::%@, filter::%@", n, f]
            ]];
    [all addObject:@[ @"zero", @"address::clamp_to_zero" ]];
    id<MTLLibrary> lib = library(sampler_source(all));
    if (!lib) return;
    static const float color[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1, 1}};
    for (int k = 0; k < 26; k++) {
        const int b = k / 4 % 3, linear = k >> 1 & 1, fragment = k & 1, app = k >= 12 && k < 24,
                  zero = k >= 24;
        id<MTLSamplerState> s = nil;
        if (app) {
            MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
            d.sAddressMode = d.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
            d.borderColor = (MTLSamplerBorderColor)b;
            d.minFilter = d.magFilter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            s = [gDevice newSamplerStateWithDescriptor:d];
        }
        NSString *fn = app ? @"app" : zero ? @"zero" : all[b * 2 + linear][0];
        float got[N][4];
        if (!sampled(lib, fn, fragment, s, c[0], N, got[0])) continue;
        for (int i = 0; i < N; i++) {
            const float *bc = color[zero ? 0 : b];
            float want[4];
            if (i < 5) {
                memcpy(want, bc, 16);
            } else if (i == 5) {
                if (linear && !zero) continue; // plain filtering inside
                memcpy(want, (float[4]){texel(2, 3), 2, 3, 0.5}, 16);
            } else { // on the edge: half border, half texel (nearest: which side depends on rounding)
                if (!linear || zero) continue;
                const float in[4] = {texel(i == 6 ? 0 : 7, 3), i == 6 ? 0 : 7, 3, 0.5};
                for (int ch = 0; ch < 4; ch++)
                    want[ch] = (bc[ch] + in[ch]) / 2;
            }
            float off = 0;
            for (int ch = 0; ch < 4; ch++)
                off = fmaxf(off, fabsf(got[i][ch] - want[ch]));
            check(off < 0.03f, @"%@ %d %s%s [%d]: %g %g %g %g, want %g %g %g %g", fn, b,
                  linear ? "linear " : "", fragment ? "fragment" : "kernel", i, got[i][0], got[i][1],
                  got[i][2], got[i][3], want[0], want[1], want[2], want[3]);
        }
    }
}

// ---- 10. texture1d_array: every texel of every layer, by read() and by sample(), and written by a kernel
static void array1d(void) {
    enum { W = 7, L = 5 };
    id<MTLLibrary> lib = library(
        @HEAD
        "kernel void r(texture1d_array<float> t [[texture(0)]], device float4 *out [[buffer(0)]],\n"
        "    uint i [[thread_position_in_grid]]) { out[i] = t.read(i % 7, i / 7); }\n"
        "kernel void s(texture1d_array<float> t [[texture(0)]], device float4 *out [[buffer(0)]],\n"
        "    uint i [[thread_position_in_grid]]) { constexpr sampler n(coord::normalized);\n"
        "  out[i] = t.sample(n, (float(i % 7) + 0.5f) / 7, i / 7); }\n"
        "kernel void z(texture1d_array<float> t [[texture(0)]], device float4 *out [[buffer(0)]],\n"
        "    uint i [[thread_position_in_grid]]) {\n"
        "  out[i] = float4(t.get_width(), t.get_array_size(), 0, 0); }\n"
        "kernel void w(texture1d_array<float, access::write> t [[texture(0)]],\n"
        "    uint i [[thread_position_in_grid]]) { t.write(float4(i, i * 2, i * 3, -1), i % 7, i / 7); }\n");
    if (!lib) return;
    static const MTLPixelFormat formats[] = {MTLPixelFormatRGBA32Float, MTLPixelFormatRGBA16Float,
                                             MTLPixelFormatRGBA8Unorm};
    for (int f = 0; f < 3; f++) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor new];
        d.textureType = MTLTextureType1DArray;
        d.pixelFormat = formats[f];
        d.width = W;
        d.arrayLength = L;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [gDevice newTextureWithDescriptor:d];
        if (!t) {
            refused(@"no texture");
            continue;
        }
        const int bytes = f == 0 ? 16 : f == 1 ? 8 : 4;
        for (int l = 0; l < L; l++) {
            uint8_t row[W * 16];
            for (int x = 0; x < W; x++)
                for (int c = 0; c < 4; c++) {
                    const float v = f == 2 ? (l * 50 + x * 6 + c) / 255.f : l * 100 + x * 4 + c;
                    if (f == 0) ((float *)row)[x * 4 + c] = v;
                    if (f == 1) ((__fp16 *)row)[x * 4 + c] = (__fp16)v;
                    if (f == 2) row[x * 4 + c] = (uint8_t)(l * 50 + x * 6 + c);
                }
            [t replaceRegion:MTLRegionMake1D(0, W)
                  mipmapLevel:0
                        slice:l
                    withBytes:row
                  bytesPerRow:W * bytes
                bytesPerImage:0];
        }
        for (NSString *fn in @[ @"r", @"s", @"z" ]) {
            id<MTLBuffer> out = buffer(NULL, W * L * 16);
            if (!run(pipeline(lib, fn), @[ out ], t, nil, W * L, 32)) continue;
            const float *o = out.contents;
            for (int i = 0; i < W * L; i++, o += 4) {
                const int l = i / W, x = i % W;
                float want[4] = {W, L, 0, 0};
                if (![fn isEqual:@"z"])
                    for (int c = 0; c < 4; c++)
                        want[c] = f == 2 ? (l * 50 + x * 6 + c) / 255.f : l * 100 + x * 4 + c;
                float off = 0;
                for (int c = 0; c < 4; c++)
                    off = fmaxf(off, fabsf(o[c] - want[c]));
                check(off < 1e-3f, @"%@ format %lu layer %d x %d: %g %g %g %g, want %g %g %g %g", fn,
                      (unsigned long)formats[f], l, x, o[0], o[1], o[2], o[3], want[0], want[1], want[2],
                      want[3]);
            }
        }
        if (f == 2 || !run(pipeline(lib, @"w"), @[], t, nil, W * L, 32)) continue;
        for (int l = 0; l < L; l++) {
            uint8_t row[W * 16];
            [t getBytes:row
                  bytesPerRow:W * bytes
                bytesPerImage:0
                   fromRegion:MTLRegionMake1D(0, W)
                  mipmapLevel:0
                        slice:l];
            for (int x = 0; x < W; x++) {
                float g[4];
                for (int c = 0; c < 4; c++)
                    g[c] = f ? (float)((__fp16 *)row)[x * 4 + c] : ((float *)row)[x * 4 + c];
                const float i = l * W + x;
                check(g[0] == i && g[1] == i * 2 && g[2] == i * 3 && g[3] == -1,
                      @"write format %lu layer %d x %d: %g %g %g %g", (unsigned long)formats[f], l, x, g[0],
                      g[1], g[2], g[3]);
            }
        }
    }
}

// ---- 11. questions an app may ask any device: no exception, a usable answer
static void queries(void) {
    NSString *step = @"";
    @try {
        step = @"supportsVertexAmplificationCount:";
        check([gDevice supportsVertexAmplificationCount:1], @"%@1 is YES", step);
        (void)[gDevice supportsVertexAmplificationCount:2];
        step = @"newIndirectCommandBufferWithDescriptor:";
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeDraw;
        d.inheritPipelineState = YES;
        d.inheritBuffers = YES;
        id<MTLIndirectCommandBuffer> icb =
            [gDevice newIndirectCommandBufferWithDescriptor:d
                                            maxCommandCount:4
                                                    options:MTLResourceStorageModeShared];
        check(true, @"%@ %s", step, icb ? "an object" : "nil");
        if (icb) check(icb.size == 4, @"size %lu, want 4", (unsigned long)icb.size);
        step = @"sparseTileSizeWithTextureType:";
        MTLSize s = [gDevice sparseTileSizeWithTextureType:MTLTextureType2D
                                               pixelFormat:MTLPixelFormatRGBA8Unorm
                                               sampleCount:1];
        check(true, @"%@ %lu x %lu x %lu", step, (unsigned long)s.width, (unsigned long)s.height,
              (unsigned long)s.depth);
        step = @"sparseTileSizeInBytes";
        check(true, @"%@ %lu", step, (unsigned long)gDevice.sparseTileSizeInBytes);
        step = @"sparseTileSizeWithTextureType:sparsePageSize:";
        s = [gDevice sparseTileSizeWithTextureType:MTLTextureType2D
                                       pixelFormat:MTLPixelFormatRGBA8Unorm
                                       sampleCount:1
                                    sparsePageSize:MTLSparsePageSize16];
        step = @"sparseTileSizeInBytesForSparsePageSize:";
        (void)[gDevice sparseTileSizeInBytesForSparsePageSize:MTLSparsePageSize16];
        step = @"convertSparsePixelRegions:";
        MTLRegion px = MTLRegionMake2D(0, 0, 256, 256), tiles;
        if (s.width && s.height && s.depth)
            [gDevice convertSparsePixelRegions:&px
                                 toTileRegions:&tiles
                                  withTileSize:s
                                 alignmentMode:MTLSparseTextureRegionAlignmentModeOutward
                                    numRegions:1];
        step = @"supportsRasterizationRateMapWithLayerCount:";
        (void)[gDevice supportsRasterizationRateMapWithLayerCount:1];
        step = @"heapTextureSizeAndAlignWithDescriptor:";
        (void)[gDevice heapTextureSizeAndAlignWithDescriptor:
                           [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                              width:64
                                                                             height:64
                                                                          mipmapped:NO]];
        step = @"newCounterSampleBufferWithDescriptor:";
        (void)gDevice.counterSets;
    } @catch (NSException *e) {
        check(false, @"%@ raised %@: %@", step, e.name, e.reason);
    }
}

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        void (*test)(void);
    } items[] = {{"cas", cas},
                 {"quad_first", quad_first},
                 {"fill", fill},
                 {"edges", edges},
                 {"bool_index", bool_index},
                 {"convert", convert},
                 {"convert_constant", convert_constant},
                 {"srgb", srgb},
                 {"bicubic", bicubic},
                 {"border", border},
                 {"array1d", array1d},
                 {"queries", queries}};
    @autoreleasepool {
        gDevice = MTLCreateSystemDefaultDevice();
        gQueue = [gDevice newCommandQueue];
        if (!gQueue) return printf("no Metal device\n"), 2;
        printf("%s\n", gDevice.name.UTF8String);
        int named = 0;
        for (int a = 1; a < argc; a++)
            if (!strcmp(argv[a], "-v"))
                gVerbose = 1;
            else
                named++;
        for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); i++) {
            bool wanted = !named;
            for (int a = 1; a < argc; a++)
                wanted |= !strcmp(argv[a], items[i].name);
            if (!wanted) continue;
            gItem = items[i].name;
            gWrong = gChecked = gRefused = 0;
            @autoreleasepool {
                items[i].test();
            }
            // nothing checked is no pass
            const bool ok = !gWrong && !gRefused && gChecked;
            printf("%-8s %-14s %d of %d right\n",
                   ok       ? "ok"
                   : gWrong ? "BAD"
                            : "REFUSED",
                   gItem, gChecked - gWrong, gChecked);
            fflush(stdout);
            gItemsBad += !ok;
        }
    }
    return gItemsBad ? 1 : 0;
}
