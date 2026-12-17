// Reference data for tests/test_air_stitch.c, from this Mac's Metal compiler.
//
// For every [[stitchable]] function of the given Metal sources, and of the Metal that Core
// Image generates for a set of CIKL kernels (Photo Booth's fishEye, color/warp/general
// kernels with samplers, half, matrix, __table and __color arguments), writes
//   <out>/<n>/<function>.bc    the function's AIR (-[MTLFunction bitcodeData])
//   <out>/<n>/<function>.refl  Apple's stitching reflection for it, as Metal's
//                              -[_MTLFunction arguments] asks the device compiler for it
// and for every function that declares function constants (in the given sources and a set of
// QuartzCore's own: the backdrop capture kernel and the fixed vertex/fragment shaders)
//   <out>/<n>/<function>.fcbc  its AIR
//   <out>/<n>/<function>.fcs   Metal's -functionConstantsDictionary: "index MTLDataType required name"
// usage: stitch_oracle <out> <file.metal>...
#import <Foundation/Foundation.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

typedef void (^ReflHandler)(NSUInteger, dispatch_data_t, NSString *);
static NSString *gOut;
static int gSet, gFns, gErrs;

static void write_data(dispatch_data_t d, NSString *path) {
  if (!d) { [[NSData data] writeToFile:path atomically:NO]; return; }
  const void *p; size_t n;
  dispatch_data_t m = dispatch_data_create_map(d, &p, &n);
  [[NSData dataWithBytes:p length:n] writeToFile:path atomically:NO];
  (void)m;
}

static int gFcFns;
static void dump_constants(id<MTLFunction> f, NSString *dir, NSString *name) {
  NSDictionary *d = f.functionConstantsDictionary;
  if (!d.count) return;
  NSMutableArray *lines = [NSMutableArray array];
  for (NSString *k in d) {
    MTLFunctionConstant *c = d[k];
    [lines addObject:[NSString stringWithFormat:@"%03lu %lu %d %@", (unsigned long)c.index, (unsigned long)c.type, c.required ? 1 : 0, c.name]];
  }
  [lines sortUsingSelector:@selector(compare:)];
  [[[lines componentsJoinedByString:@"\n"] stringByAppendingString:@"\n"] writeToFile:[dir stringByAppendingFormat:@"/%@.fcs", name]
                                                                       atomically:NO encoding:NSUTF8StringEncoding error:nil];
  write_data((dispatch_data_t)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")],
             [dir stringByAppendingFormat:@"/%@.fcbc", name]);
  ++gFcFns;
}

static void dump_library_fns(id<MTLDevice> dev, id<MTLLibrary> lib, NSArray *names) {
  NSString *dir = [gOut stringByAppendingFormat:@"/%02d", gSet++];
  [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
  id comp = ((id (*)(id, SEL))objc_msgSend)((id)dev, NSSelectorFromString(@"compiler"));
  for (NSString *name in names) {
    id<MTLFunction> f = [lib newFunctionWithName:name];
    if (!f) { fprintf(stderr, "%s: not in the library\n", name.UTF8String); ++gErrs; continue; }
    dump_constants(f, dir, name);
    if (f.functionType != MTLFunctionTypeVisible) continue;
    __block dispatch_data_t got = nil;
    __block NSString *gerr = nil;
    ReflHandler h = ^(NSUInteger st, dispatch_data_t data, NSString *err) { (void)st; got = data; gerr = err; };
    ((void (*)(id, SEL, id, NSUInteger, BOOL, id))objc_msgSend)(
        comp, NSSelectorFromString(@"reflectionWithFunction:options:sync:completionHandler:"), f, 0x20000000, YES, h);
    if (!got) { fprintf(stderr, "%s: no reflection (%s)\n", name.UTF8String, gerr.UTF8String); ++gErrs; continue; }
    write_data(got, [dir stringByAppendingFormat:@"/%@.refl", name]);
    write_data((dispatch_data_t)[(id)f performSelector:NSSelectorFromString(@"bitcodeData")],
               [dir stringByAppendingFormat:@"/%@.bc", name]);
    ++gFns;
  }
}
static void dump_library(id<MTLDevice> dev, id<MTLLibrary> lib) { dump_library_fns(dev, lib, lib.functionNames); }

/* Core Image compiles CIKL through -[_MTLDevice newLibraryWithSource:options:error:] */
static id (*sOrigNewLib)(id, SEL, id, id, NSError **);
static id hook_new_lib(id self, SEL s, NSString *src, id opts, NSError **e) {
  id lib = sOrigNewLib(self, s, src, opts, e);
  if (lib) dump_library(self, lib);
  return lib;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    if (argc < 2) { fprintf(stderr, "usage: stitch_oracle <out> <file.metal>...\n"); return 2; }
    gOut = @(argv[1]);
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) { fprintf(stderr, "no Metal device\n"); return 1; }
    for (int i = 2; i < argc; ++i) {
      NSString *src = [NSString stringWithContentsOfFile:@(argv[i]) encoding:NSUTF8StringEncoding error:nil];
      NSError *e = nil;
      id<MTLLibrary> lib = [dev newLibraryWithSource:src options:[MTLCompileOptions new] error:&e];
      if (!lib) { fprintf(stderr, "%s: %s\n", argv[i], e.description.UTF8String); return 1; }
      dump_library(dev, lib);
    }
    NSError *qe = nil;
    id<MTLLibrary> qc = [dev newLibraryWithURL:[NSURL fileURLWithPath:@"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib"] error:&qe];
    if (!qc) { fprintf(stderr, "QuartzCore metallib: %s\n", qe.description.UTF8String); ++gErrs; }
    else dump_library_fns(dev, qc, @[ @"backdrop_capture_compute_tile_lph", @"backdrop_capture_compute_tile_lpf",
                                      @"fixed_frag_lph_cpf", @"fixed_vert_lph_spc" ]);
    Method m = class_getInstanceMethod(objc_getClass("_MTLDevice"), @selector(newLibraryWithSource:options:error:));
    sOrigNewLib = (void *)method_setImplementation(m, (IMP)hook_new_lib);
    NSArray *cikl = @[
      [NSString stringWithContentsOfFile:@"/System/Applications/Photo Booth.app/Contents/Resources/fisheye.cikernel"
                                encoding:NSUTF8StringEncoding error:nil] ?: @"",
      @"kernel vec4 col(__sample s, vec4 c, float a) { return s.rgba * c * a; }",
      @"kernel vec2 warp(vec2 o) { return destCoord() + o; }",
      @"kernel vec4 two(sampler a, sampler b, vec2 off) { return sample(a, samplerCoord(a)) + sample(b, samplerTransform(b, destCoord() + off)); }",
      @"kernel vec4 mats(sampler a, mat2 m2, mat3 m3, mat4 m4, vec3 v3) { vec4 s = sample(a, samplerCoord(a)); return s + vec4(m2[0], m3[1].xy) + m4[2] + vec4(v3, 1.0); }",
      @"kernel vec4 hv(__sample s, float f, vec2 v2, vec3 v3, vec4 v4) { return s * f + vec4(v2, v3.x, v4.w); }",
      @"kernel vec4 tbl(sampler src, __table sampler lut, float n) { vec4 s = sample(src, samplerCoord(src)); return sample(lut, vec2(s.r * n, 0.5)); }",
      @"kernel vec4 clr(__color c, __sample s) { return c * s.a; }",
      @"kernel vec4 ext(sampler a) { vec4 e = samplerExtent(a); return sample(a, samplerCoord(a)) * e.z; }",
      @"kernel vec4 multi(__sample a, __sample b, __sample c, vec4 w) { return a*w.x + b*w.y + c*w.z; }",
    ];
    for (NSString *k in cikl) {
      if (!k.length) continue;
      if (![CIKernel kernelsWithString:k].count) { fprintf(stderr, "CIKL kernel did not compile\n"); ++gErrs; }
    }
    printf("stitch_oracle: %d stitchable functions, %d with function constants, in %d libraries, %d errors\n", gFns, gFcFns, gSet, gErrs);
    return gErrs ? 1 : 0;
  }
}
