// Host test of 2d (stitchable-function reflection): loads the bundle's arm64 slice. For the
// stitchable functions of a Metal source (argv[2]) and of Photo Booth's fishEye CIKL kernel:
//  1. RavynV3DMTLDevice -compiler answers -reflectionWithFunction:options:0x20000000 with the
//     same data as this Mac's GPU compiler (header + MTLPSBIN section);
//  2. a library made on the V3D device (Apple's _MTLDevice front end) reflects its
//     stitchable functions through that compiler: -arguments / -returnType equal the Apple
//     GPU's, as Metal's own deserializer builds them;
//  3. other reflection requests complete with an error; the uncached compiler reports empty cache statistics.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
typedef void (^RH)(NSUInteger, dispatch_data_t, NSString *);
static NSData *refl(id comp, id f, NSUInteger opts, NSUInteger *st, NSString **err) {
  __block dispatch_data_t got = nil; __block NSUInteger s = 99; __block NSString *e = nil;
  RH h = ^(NSUInteger a, dispatch_data_t d, NSString *m) { s = a; got = d; e = m; };
  ((void (*)(id, SEL, id, NSUInteger, BOOL, id))objc_msgSend)(comp, NSSelectorFromString(@"reflectionWithFunction:options:sync:completionHandler:"), f, opts, YES, h);
  if (st) *st = s; if (err) *err = e;
  if (!got) return nil;
  const void *p; size_t n; dispatch_data_t m = dispatch_data_create_map(got, &p, &n); (void)m;
  return [NSData dataWithBytes:p length:n];
}
static NSUInteger used(NSData *d) { if (d.length < 0x50) return d.length; uint64_t l; memcpy(&l, (const char *)d.bytes + 0x18, 8); return 0x50 + l; }
static NSString *desc(id f) {
  NSMutableString *s = [NSMutableString string];
  for (id a in [f performSelector:NSSelectorFromString(@"arguments")])
    [s appendFormat:@"%@|%@|%lu|%@;", [a name], [a respondsToSelector:@selector(typeName)] ? [a performSelector:@selector(typeName)] : @"", [a respondsToSelector:@selector(dataType)] ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(a, @selector(dataType)) : 0UL, [[a description] stringByReplacingOccurrencesOfString:[NSString stringWithFormat:@"%p", a] withString:@""]];
  id rt = [f performSelector:NSSelectorFromString(@"returnType")];
  [s appendFormat:@" -> %lu", rt ? (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(rt, @selector(dataType)) : 0UL];
  NSRegularExpression *hex = [NSRegularExpression regularExpressionWithPattern:@"0x[0-9a-f]+" options:0 error:nil];
  return [hex stringByReplacingMatchesInString:s options:0 range:NSMakeRange(0, s.length) withTemplate:@"0x"];
}
static MTLCompileOptions *opts_for(const char *path) {
  MTLCompileOptions *o = [MTLCompileOptions new];
  if (strstr(path, ".ci.metal")) {   // Metal that Core Image generated: its compile options
    o.languageVersion = (MTLLanguageVersion)262144;
    [o setValue:@"-w -D_BUILDING_CORE_IMAGE_LIB_ -D__BUILDING_RUNTIME_COMPILE_HEADER__" forKey:@"additionalCompilerArguments"];
  }
  return o;
}
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 3 || !dlopen(argv[1], RTLD_NOW)) { printf("usage: stitch_refl_test <bundle> <file.metal> (%s)\n", dlerror()); return 2; }
  id agx = MTLCreateSystemDefaultDevice();
  id agxComp = ((id (*)(id, SEL))objc_msgSend)(agx, NSSelectorFromString(@"compiler"));
  id dev = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
  id comp = ((id (*)(id, SEL))objc_msgSend)(dev, NSSelectorFromString(@"compiler"));
  CHECK(comp && !strcmp(class_getName([comp class]), "MalumV3DCompiler"), "V3D device has a compiler (%s)", comp ? class_getName([comp class]) : "nil");
  CHECK(comp == ((id (*)(id, SEL))objc_msgSend)(dev, NSSelectorFromString(@"compiler")), "one compiler per device");
  NSString *src = [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:nil];
  NSError *e = nil;
  id<MTLLibrary> la = [agx newLibraryWithSource:src options:opts_for(argv[2]) error:&e];
  CHECK(la != nil, "Apple GPU library (%s)", e.description.UTF8String ?: "");
  int nf = 0;
  for (NSString *name in la.functionNames) {
    id f = [la newFunctionWithName:name];
    if ([f functionType] != MTLFunctionTypeVisible) continue;
    ++nf;
    NSData *a = refl(agxComp, f, 0x20000000, NULL, NULL);
    NSUInteger st = 9; NSString *err = nil;
    NSData *r = refl(comp, f, 0x20000000, &st, &err);
    CHECK(r && st == 0 && r.length == a.length && !memcmp(r.bytes, a.bytes, used(a)), "%s: reflection data equals the Apple GPU compiler's (%lu bytes)%s%s",
          name.UTF8String, (unsigned long)r.length, err ? ": " : "", err.UTF8String ?: "");
  }
  CHECK(nf >= 1, "%d stitchable functions compared", nf);
  // 2. a library on the V3D device: Metal reflects through the device compiler
  SEL newLib = @selector(newLibraryWithSource:options:error:);
  id (*base)(id, SEL, id, id, NSError **) = (void *)method_getImplementation(class_getInstanceMethod(objc_getClass("_MTLDevice"), newLib));
  // -[_MTLDevice init] (not -initWithAcceleratorPort:): the front end's state, no V3D
  id dev2 = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)((id)objc_getClass(MALUM_DEVICE_CLASS), @selector(alloc)), @selector(init));
  id<MTLLibrary> lr = base(dev2, newLib, src, opts_for(argv[2]), &e);
  CHECK(lr != nil, "library on the V3D device (%s)", e.description.UTF8String ?: "");
  int same = 0, total = 0;
  for (NSString *name in la.functionNames) {
    id fa = [la newFunctionWithName:name], fr = [lr newFunctionWithName:name];
    if ([fa functionType] != MTLFunctionTypeVisible) continue;
    ++total;
    NSString *da = desc(fa), *dr = desc(fr);
    if ([da isEqualToString:dr] && [[fr performSelector:NSSelectorFromString(@"arguments")] count] == [[fa performSelector:NSSelectorFromString(@"arguments")] count]) ++same;
    else printf("     %s: Apple %s\n     %s: V3D %s\n", name.UTF8String, da.UTF8String, name.UTF8String, dr.UTF8String);
  }
  CHECK(total && same == total, "arguments/returnType through Metal's deserializer equal the Apple GPU's (%d/%d)", same, total);
  // 3. honest failures
  id k = [lr newFunctionWithName:la.functionNames.firstObject];
  NSUInteger st = 0; NSString *err = nil;
  NSData *none = refl(comp, k, 0x1, &st, &err);
  CHECK(!none && st == 1 && err.length, "non-stitchable reflection request: error (%s)", err.UTF8String ?: "");
  NSUInteger fl = ((NSUInteger (*)(id, SEL))objc_msgSend)(comp, NSSelectorFromString(@"compilerFlags"));
  CHECK(fl == 0, "compilerFlags 0");
  SEL stats = NSSelectorFromString(@"libraryCacheStats");
  NSMethodSignature *reference = [NSClassFromString(@"MTLCompiler") instanceMethodSignatureForSelector:stats];
  NSMethodSignature *signature = [comp methodSignatureForSelector:stats];
  BOOL matches = reference && signature && !strcmp(reference.methodReturnType, signature.methodReturnType) &&
                 signature.methodReturnLength == 2 * sizeof(uint32_t);
  CHECK(matches, "libraryCacheStats matches the host compiler ABI");
  if (matches) {
    NSInvocation *request = [NSInvocation invocationWithMethodSignature:signature];
    request.selector = stats;
    [request invokeWithTarget:comp];
    uint32_t counters[2] = {UINT32_MAX, UINT32_MAX};
    [request getReturnValue:counters];
    CHECK(!counters[0] && !counters[1], "the reflection compiler has no library cache");
  }
  CHECK(![comp methodSignatureForSelector:NSSelectorFromString(@"malumUnknownCompilerMethod")],
        "no invented compiler signature");
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
