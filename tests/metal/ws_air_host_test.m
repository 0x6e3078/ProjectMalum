// Host test of 2m: what this host can check of WindowServer's AIR render path without V3D.
// A library tagged as QuartzCore's or SkyLight's passes its origin to every function made from it
// (newFunctionWithName:, constants, MTLFunctionDescriptor), so a pipeline takes the functions' AIR
// from that metallib; the WindowServer render encoder carries the AIR pass state and ends cleanly
// without one.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
static void *ivar(id o, const char *n) { Ivar v = class_getInstanceVariable(object_getClass(o), n); return v ? (uint8_t *)(__bridge void *)o + ivar_getOffset(v) : NULL; }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  for (int src = 1; src <= 2; ++src) {
    id lib = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DLibrary"), 0));
    int *ls = (int *)ivar(lib, "_rvSrc");
    CHECK(ls != NULL, "MalumV3DLibrary has _rvSrc");
    if (!ls) break;
    *ls = src;
    id f1 = ((id (*)(id, SEL, id))objc_msgSend)(lib, @selector(newFunctionWithName:), src == 1 ? @"fixed_frag_lph_cpf" : @"SimpleVertex");
    int *fs1 = (int *)ivar(f1, "_rvSrc");
    CHECK(fs1 && *fs1 == src, "newFunctionWithName: keeps the library's origin %d (%d)", src, fs1 ? *fs1 : -1);
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    uint8_t one = 1;
    [cv setConstantValue:&one type:MTLDataTypeUChar withName:@"fc_attachment_count"];
    NSError *e = nil;
    id f2 = ((id (*)(id, SEL, id, id, NSError **))objc_msgSend)(lib, @selector(newFunctionWithName:constantValues:error:), @"fixed_frag_lph_cpf", cv, &e);
    int *fs2 = (int *)ivar(f2, "_rvSrc");
    CHECK(fs2 && *fs2 == src, "newFunctionWithName:constantValues: keeps it (%d)", fs2 ? *fs2 : -1);
    MTLFunctionDescriptor *d = [MTLFunctionDescriptor new];
    d.name = @"fixed_frag_lph_cpf"; d.specializedName = @"TimgXhfcu_Isrc"; d.constantValues = cv;
    id f3 = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(lib, @selector(newFunctionWithDescriptor:error:), d, &e);
    int *fs3 = (int *)ivar(f3, "_rvSrc");
    CHECK(fs3 && *fs3 == src, "newFunctionWithDescriptor: keeps it (%d)", fs3 ? *fs3 : -1);
  }
  id lib0 = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DLibrary"), 0));
  id f0 = ((id (*)(id, SEL, id))objc_msgSend)(lib0, @selector(newFunctionWithName:), @"x");
  int *fs0 = (int *)ivar(f0, "_rvSrc");
  CHECK(fs0 && *fs0 == 0, "a library of no known origin: 0 (%d)", fs0 ? *fs0 : -1);
  id enc = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DRenderCommandEncoder"), 0));
  CHECK(ivar(enc, "_airPass") && ivar(enc, "_airDst") && ivar(enc, "_airMir") && ivar(enc, "_airDraws"),
        "the WindowServer render encoder carries the AIR pass state");
  ((void (*)(id, SEL))objc_msgSend)(enc, @selector(endEncoding));
  CHECK(1, "endEncoding without an AIR pass");
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
