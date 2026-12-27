// Host test: the pipeline reflection equals Apple's for the same functions. The Mac has no V3D, so the
// methods that create the pipeline are replaced and only the reflection is the driver's.
// usage: reflection_host_test DRIVER [FILE...] also compares every function of these libraries and Metal sources.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>

static int fails = 0;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        if (c)                                                                                               \
            printf("ok   " __VA_ARGS__);                                                                     \
        else {                                                                                               \
            printf("FAIL " __VA_ARGS__);                                                                     \
            ++fails;                                                                                         \
        }                                                                                                    \
        printf("\n");                                                                                        \
    } while (0)

static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "enum E : ushort { A, B };\n"
     "struct Light { float4 color; float3 position; packed_float3 direction; float4x4 matrix; int n[4]; };\n"
     "struct Inner { half2 h; half3x3 hm; uchar4 bytes[2]; };\n"
     "struct Uniforms { float4x4 mvp; Light lights[8]; float2 size; bool on; Inner inner; E e; ulong big; "
     "float grid[3][5]; };\n"
     "struct Empty { };\n"
     "struct In { float3 position [[attribute(0)]]; float2 uv [[attribute(1)]]; half4 color "
     "[[attribute(5)]]; };\n"
     "struct Out { float4 position [[position]]; float2 uv; };\n"
     "vertex Out v(In in [[stage_in]], constant Uniforms &u [[buffer(1)]], device const float4 *x "
     "[[buffer(2)]],\n"
     "             constant float &unused [[buffer(3)]], uint id [[vertex_id]]) {\n"
     "  Out o; o.position = u.mvp * float4(in.position, 1) + x[id] + u.lights[1].color; o.uv = in.uv; return "
     "o; }\n"
     "vertex Out plain(uint id [[vertex_id]], constant packed_float3 *p [[buffer(0)]], constant half4 &c "
     "[[buffer(7)]],\n"
     "                 constant uchar &small [[buffer(8)]]) {\n"
     "  Out o; o.position = float4(p[id], c.x); o.uv = small; return o; }\n"
     "fragment float4 f(Out in [[stage_in]], constant Uniforms &u [[buffer(0)]], texture2d<float> t "
     "[[texture(0)]],\n"
     "                  depth2d<float> d [[texture(1)]], texturecube<half> c [[texture(3)]], sampler s "
     "[[sampler(0)]],\n"
     "                  texture2d<float> unused [[texture(4)]], texture2d_array<uint> a [[texture(6)]],\n"
     "                  texture3d<int> volume [[texture(7)]], sampler s2 [[sampler(4)]]) {\n"
     "  return t.sample(s, in.uv) * u.lights[0].color + d.sample(s2, in.uv) + float4(c.sample(s, float3(1))) "
     "+\n"
     "         float4(a.read(uint2(0), 1)) + float4(volume.read(uint3(0))); }\n"
     "fragment half4 nothing() { return 1; }\n"
     "kernel void k(device float *o [[buffer(0)]], texture2d<float, access::write> w [[texture(0)]],\n"
     "              texture2d<float, access::read_write> rw [[texture(1)]], threadgroup float3 *tg "
     "[[threadgroup(0)]],\n"
     "              constant Light &l [[buffer(2)]], device atomic_uint *count [[buffer(4)]], threadgroup "
     "Inner *ti [[threadgroup(1)]],\n"
     "              uint2 g [[thread_position_in_grid]], array<texture2d<float>, 3> list [[texture(5)]],\n"
     "              device const Uniforms *many [[buffer(9)]], device uchar *bytes [[buffer(10)]]) {\n"
     "  tg[0] = l.position; ti[0].h = 1; atomic_fetch_add_explicit(count, 1, memory_order_relaxed); bytes[1] "
     "= 2;\n"
     "  o[g.x] = l.color.x + tg[0].x + list[1].read(g).x + ti[0].h.x + many[1].grid[1][2]; w.write(1, g); "
     "rw.write(1, g); }\n";

static NSString *text(id reflection) {
    if (!reflection) return @"nil";
    NSMutableString *s = [[reflection description] mutableCopy];
    [s replaceOccurrencesOfString:@"0x[0-9a-f]+"
                       withString:@""
                          options:NSRegularExpressionSearch
                            range:NSMakeRange(0, s.length)];
    return s;
}

// The first line that differs, for the log
static NSString *difference(NSString *ours, NSString *apple) {
    NSArray<NSString *> *a = [ours componentsSeparatedByString:@"\n"],
                        *b = [apple componentsSeparatedByString:@"\n"];
    NSString *name = @"";
    for (NSUInteger i = 0; i < MAX(a.count, b.count); ++i) {
        NSString *x = i < a.count ? a[i] : @"(end)", *y = i < b.count ? b[i] : @"(end)";
        if (![x isEqual:y])
            return [NSString stringWithFormat:@"line %lu after%@: \"%@\", Apple \"%@\"", i, name, x, y];
        if ([x containsString:@"Name = "]) name = x;
    }
    return @"";
}

static int same(id ours, id apple, NSString *what) {
    NSString *a = text(ours), *b = text(apple);
    int equal = [a isEqual:b] && object_getClass(ours) == object_getClass(apple);
    if (!equal) printf("     %s: %s\n", what.UTF8String, difference(a, b).UTF8String);
    return equal;
}

// Properties of the bindings that the description leaves out
static int same_bindings(NSArray *ours, NSArray *apple) {
    if (ours.count != apple.count) return 0;
    for (NSUInteger i = 0; i < ours.count; ++i) {
        id<MTLBufferBinding> a = ours[i], b = apple[i];
        if (object_getClass(a) != object_getClass(b) || a.isUsed != b.isUsed || a.isArgument != b.isArgument)
            return 0;
        if (a.type != MTLBindingTypeBuffer) continue;
        if (a.bufferDataType != b.bufferDataType ||
            a.bufferStructType.members.count != b.bufferStructType.members.count ||
            !a.bufferPointerType != !b.bufferPointerType)
            return 0;
        MTLStructMember *m = a.bufferStructType.members.lastObject;
        if (m && [b.bufferStructType memberByName:m.name].offset !=
                     [a.bufferStructType memberByName:m.name].offset)
            return 0;
    }
    return 1;
}

// The functions of a library. Every function constant is 0 or 1.
static NSArray *functions(id<MTLLibrary> library, int value) {
    NSMutableArray *list = [NSMutableArray array];
    for (NSString *name in library.functionNames) {
        id<MTLFunction> f = [library newFunctionWithName:name];
        NSDictionary<NSString *, MTLFunctionConstant *> *constants = f.functionConstantsDictionary;
        if (constants.count) {
            MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
            for (MTLFunctionConstant *c in constants.allValues) {
                float number[4] = {value, value, value, value};
                int32_t whole[4] = {value, value, value, value};
                int8_t yes[4] = {value, value, value, value};
                const void *v = c.type == MTLDataTypeFloat  ? (void *)number
                                : c.type == MTLDataTypeBool ? (void *)yes
                                                            : (void *)whole;
                [values setConstantValue:v type:c.type atIndex:c.index];
            }
            f = [library newFunctionWithName:name constantValues:values error:NULL];
        }
        if (f) [list addObject:f];
    }
    return list;
}

static BOOL has_constants(id<MTLLibrary> library, id<MTLFunction> f) {
    return [library newFunctionWithName:f.name].functionConstantsDictionary.count != 0;
}

static MTLVertexFormat vertex_format(MTLDataType type) {
    if (type >= MTLDataTypeFloat && type <= MTLDataTypeFloat4)
        return MTLVertexFormatFloat + type - MTLDataTypeFloat;
    if (type >= MTLDataTypeInt && type <= MTLDataTypeInt4) return MTLVertexFormatInt + type - MTLDataTypeInt;
    if (type >= MTLDataTypeUInt && type <= MTLDataTypeUInt4)
        return MTLVertexFormatUInt + type - MTLDataTypeUInt;
    if (type >= MTLDataTypeUShort && type <= MTLDataTypeUShort4) return MTLVertexFormatUShort4;
    if (type >= MTLDataTypeUChar && type <= MTLDataTypeUChar4) return MTLVertexFormatUChar4;
    return MTLVertexFormatHalf4;
}

static __attribute__((ns_returns_retained)) id made(id self, SEL cmd, id what, NSError **error) {
    (void)self;
    (void)cmd;
    (void)what;
    (void)error;
    return [NSObject new];
}

static NSString *load_metal_source(NSString *path, NSError **err) {
    NSString *src = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:err];
    if (!src) return nil;
    NSString *dir = [path stringByDeletingLastPathComponent];
    NSMutableArray<NSString *> *out = [NSMutableArray array];
    for (NSString *line in [src componentsSeparatedByString:@"\n"]) {
        NSString *trimmed = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if ([trimmed hasPrefix:@"#include \""] && [trimmed hasSuffix:@"\""] && trimmed.length > 11) {
            NSString *rel = [trimmed substringWithRange:NSMakeRange(10, trimmed.length - 11)];
            NSString *inc = [NSString stringWithContentsOfFile:[dir stringByAppendingPathComponent:rel]
                                                      encoding:NSUTF8StringEncoding
                                                         error:err];
            if (!inc) return nil;
            [out addObject:inc];
        } else {
            [out addObject:line];
        }
    }
    return [out componentsJoinedByString:@"\n"];
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
            printf("dlopen failed: %s\n", dlerror());
            return 2;
        }
        Class cls = objc_getClass(MALUM_DEVICE_CLASS);
        id<MTLDevice> dev = (__bridge id)CFBridgingRetain(class_createInstance(cls, 0)),
                      apple = MTLCreateSystemDefaultDevice();
        for (NSString *name in @[
                 @"newRenderPipelineStateWithDescriptor:error:",
                 @"newComputePipelineStateWithFunction:error:", @"rvNewCSWithDescriptor:error:"
             ]) {
            Method m = class_getInstanceMethod(cls, NSSelectorFromString(name));
            CHECK(m != NULL, "the driver has %s", name.UTF8String);
            if (m) method_setImplementation(m, (IMP)made);
        }
        NSError *e = nil;
        id<MTLLibrary> lib = [apple newLibraryWithSource:source options:nil error:&e];
        CHECK(lib != nil, "shaders compile (%s)", e.localizedDescription.UTF8String ?: "no error");
        if (!lib) return 1;

        MTLRenderPipelineDescriptor * (^pipeline)(NSString *, NSString *) =
            ^(NSString *vertex, NSString *fragment) {
              MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
              p.vertexFunction = [lib newFunctionWithName:vertex];
              if (fragment) p.fragmentFunction = [lib newFunctionWithName:fragment];
              p.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
              return p;
            };
        void (^attribute)(MTLRenderPipelineDescriptor *, int, MTLVertexFormat, int, int) =
            ^(MTLRenderPipelineDescriptor *p, int number, MTLVertexFormat format, int offset, int buffer) {
              MTLVertexDescriptor *d = p.vertexDescriptor ?: [MTLVertexDescriptor new];
              d.attributes[number].format = format;
              d.attributes[number].offset = offset;
              d.attributes[number].bufferIndex = buffer;
              d.layouts[buffer].stride = 32;
              p.vertexDescriptor = d;
            };
        MTLRenderPipelineDescriptor *one = pipeline(@"v", @"f"), *two = pipeline(@"v", @"nothing");
        attribute(one, 0, MTLVertexFormatFloat3, 0, 18);
        attribute(one, 1, MTLVertexFormatFloat2, 12, 18);
        attribute(one, 5, MTLVertexFormatUChar4Normalized, 20, 18);
        attribute(two, 0, MTLVertexFormatFloat3, 0, 20);
        attribute(two, 1, MTLVertexFormatFloat2, 12, 4);
        attribute(two, 5, MTLVertexFormatUChar4Normalized, 20, 4);
        attribute(two, 9, MTLVertexFormatFloat, 24, 25);
        NSArray *pipelines = @[ one, two, pipeline(@"plain", @"nothing"), pipeline(@"plain", @"f") ];
        for (NSUInteger i = 0; i < pipelines.count; ++i)
            for (NSUInteger options = 0; options < 4; ++options) {
                MTLRenderPipelineReflection *a = nil, *b = nil;
                [dev newRenderPipelineStateWithDescriptor:pipelines[i]
                                                  options:options
                                               reflection:&a
                                                    error:&e];
                id<MTLRenderPipelineState> state = [apple newRenderPipelineStateWithDescriptor:pipelines[i]
                                                                                       options:options
                                                                                    reflection:&b
                                                                                         error:&e];
                CHECK(state && same(a, b, @"render") && same_bindings(a.vertexBindings, b.vertexBindings) &&
                          same_bindings(a.fragmentBindings, b.fragmentBindings),
                      "render pipeline %lu, options %lu: %lu and %lu bindings", i, options,
                      b.vertexBindings.count, b.fragmentBindings.count);
            }
        id<MTLFunction> k = [lib newFunctionWithName:@"k"];
        MTLComputePipelineDescriptor *kd = [MTLComputePipelineDescriptor new];
        kd.computeFunction = k;
        for (NSUInteger options = 0; options < 4; ++options) {
            MTLComputePipelineReflection *a = nil, *b = nil, *c = nil;
            [dev newComputePipelineStateWithFunction:k options:options reflection:&a error:&e];
            [apple newComputePipelineStateWithFunction:k options:options reflection:&b error:&e];
            [dev newComputePipelineStateWithDescriptor:kd options:options reflection:&c error:&e];
            CHECK(same(a, b, @"compute") && same(c, b, @"compute") && same_bindings(a.bindings, b.bindings),
                  "compute pipeline, options %lu: %lu bindings", options, b.bindings.count);
        }
        __block id render = nil, compute = nil, descriptor = nil;
        [dev newRenderPipelineStateWithDescriptor:one
                                          options:3
                                completionHandler:^(id p, id r, NSError *x) {
                                  (void)p;
                                  (void)x;
                                  render = r;
                                }];
        [dev newComputePipelineStateWithFunction:k
                                         options:3
                               completionHandler:^(id p, id r, NSError *x) {
                                 (void)p;
                                 (void)x;
                                 compute = r;
                               }];
        [dev newComputePipelineStateWithDescriptor:kd
                                           options:3
                                 completionHandler:^(id p, id r, NSError *x) {
                                   (void)p;
                                   (void)x;
                                   descriptor = r;
                                 }];
        CHECK([render vertexBindings].count && [compute bindings].count && [descriptor bindings].count,
              "completion handlers get the reflection");

        for (int i = 2; i < argc; ++i)
            @autoreleasepool {
                NSString *path = @(argv[i]);
                id<MTLLibrary> library =
                    [path hasSuffix:@".metal"]
                        ? [apple newLibraryWithSource:load_metal_source(path, &e) ?: @"?"
                                              options:nil
                                                error:&e]
                        : [apple newLibraryWithURL:[NSURL fileURLWithPath:path] error:&e];
                CHECK(library != nil, "%s opens", path.lastPathComponent.UTF8String);
                int equal[2] = {0}, all[2] = {0};
                for (int value = 0; library && value < 2; ++value) {
                    NSArray *f = functions(library, value);
                    for (id<MTLFunction> kernel in f)
                        @autoreleasepool {
                            if (kernel.functionType != MTLFunctionTypeKernel ||
                                (value && !has_constants(library, kernel)))
                                continue;
                            MTLComputePipelineReflection *a = nil, *b = nil;
                            if (![apple newComputePipelineStateWithFunction:kernel
                                                                    options:3
                                                                 reflection:&b
                                                                      error:&e])
                                continue;
                            [dev newComputePipelineStateWithFunction:kernel options:3 reflection:&a error:&e];
                            ++all[0];
                            equal[0] += same(a, b, kernel.name) && same_bindings(a.bindings, b.bindings);
                        }
                    for (id<MTLFunction> vertex in f)
                        for (id<MTLFunction> fragment in [f arrayByAddingObject:NSNull.null])
                            @autoreleasepool {
                                const BOOL alone = (id)fragment == NSNull.null;
                                if (vertex.functionType != MTLFunctionTypeVertex ||
                                    vertex.patchType != MTLPatchTypeNone ||
                                    (!alone && fragment.functionType != MTLFunctionTypeFragment))
                                    continue;
                                if (value && !has_constants(library, vertex) &&
                                    (alone || !has_constants(library, fragment)))
                                    continue;
                                MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
                                p.vertexFunction = vertex;
                                p.fragmentFunction = alone ? nil : fragment;
                                p.rasterizationEnabled = !alone;
                                if (!alone) p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
                                p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
                                for (MTLVertexAttribute *input in vertex.vertexAttributes)
                                    if (input.active)
                                        attribute(p, (int)input.attributeIndex,
                                                  vertex_format(input.attributeType), 0,
                                                  30 - (int)input.attributeIndex % 3);
                                MTLRenderPipelineReflection *a = nil, *b = nil;
                                if (![apple newRenderPipelineStateWithDescriptor:p
                                                                         options:3
                                                                      reflection:&b
                                                                           error:&e])
                                    continue;
                                [dev newRenderPipelineStateWithDescriptor:p options:3 reflection:&a error:&e];
                                ++all[1];
                                equal[1] +=
                                    same(a, b,
                                         [NSString stringWithFormat:@"%@ with %@", vertex.name,
                                                                    alone ? @"nothing" : fragment.name]) &&
                                    same_bindings(a.vertexBindings, b.vertexBindings) &&
                                    same_bindings(a.fragmentBindings, b.fragmentBindings);
                            }
                }
                CHECK(equal[0] == all[0] && equal[1] == all[1],
                      "%s: %d of %d compute and %d of %d render pipelines", path.lastPathComponent.UTF8String,
                      equal[0], all[0], equal[1], all[1]);
            }
        printf("%s\n", fails ? "FAILED" : "PASSED");
        return fails ? 1 : 0;
    }
}
