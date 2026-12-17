// Host test of 2f: MalumV3DLibrary (the library WindowServer gets) makes Core Animation's
// backdrop capture kernel the way Core Animation asks for it - MTLFunctionDescriptor with
// name backdrop_capture_compute_tile_lph, specializedName Kbdsd_TimgXhu_Isrc and named +
// indexed function constants - and keeps what the AIR pipeline needs: the specialised name
// (what -name reports, as on Apple's GPUs), the library function's name, and every constant
// value with its type and bytes (uchar2/uchar4 included, no over-read).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
static int fails = 0;
#define CHECK(c, ...) do { if (c) printf("ok   " __VA_ARGS__); else { printf("FAIL " __VA_ARGS__); ++fails; } printf("\n"); } while (0)
struct RvFcVal { char name[64]; int index; unsigned dt; unsigned size; uint8_t bytes[16]; };
static void *ivar(id o, const char *n) { Ivar v = class_getInstanceVariable(object_getClass(o), n); return v ? (uint8_t *)(__bridge void *)o + ivar_getOffset(v) : NULL; }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) { printf("dlopen failed: %s\n", dlerror()); return 2; }
  id lib = (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass("MalumV3DLibrary"), 0));
  MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
  bool t = true, f = false; uint8_t two = 2, one = 1, bf = 63; uint8_t op4[4] = {1, 2, 3, 4}, op2[2] = {7, 9};
  [cv setConstantValue:&f type:MTLDataTypeBool atIndex:67];
  [cv setConstantValue:&t type:MTLDataTypeBool atIndex:68];
  [cv setConstantValue:&t type:MTLDataTypeBool atIndex:69];
  [cv setConstantValue:&two type:MTLDataTypeUChar withName:@"fc_attachment_count"];
  [cv setConstantValue:&bf type:MTLDataTypeUChar withName:@"fc_blend_function"];
  [cv setConstantValue:&one type:MTLDataTypeUChar withName:@"fc_image_count"];
  [cv setConstantValue:&t type:MTLDataTypeBool withName:@"fc_unbounded_range"];
  [cv setConstantValue:op4 type:MTLDataTypeUChar4 withName:@"fc_color_opcodes0"];
  [cv setConstantValue:op2 type:MTLDataTypeUChar2 withName:@"fc_color_opcodes_ext0"];
  MTLFunctionDescriptor *d = [MTLFunctionDescriptor new];
  d.name = @"backdrop_capture_compute_tile_lph"; d.specializedName = @"Kbdsd_TimgXhu_Isrc"; d.constantValues = cv;
  NSError *e = nil;
  id fn = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(lib, @selector(newFunctionWithDescriptor:error:), d, &e);
  CHECK(fn != nil, "function made");
  CHECK([[fn name] isEqual:@"Kbdsd_TimgXhu_Isrc"], "-name is the specialised name (%s)", [[fn name] UTF8String]);
  NSString *__unsafe_unretained *air = (NSString *__unsafe_unretained *)ivar(fn, "_airName");
  CHECK(air && [*air isEqual:@"backdrop_capture_compute_tile_lph"], "library function kept for the AIR (%s)", air && *air ? [*air UTF8String] : "nil");
  struct RvFcVal **vals = (struct RvFcVal **)ivar(fn, "_fcVals");
  int *cnt = (int *)ivar(fn, "_fcValCount");
  CHECK(cnt && *cnt == 9, "9 constant values kept (%d)", cnt ? *cnt : -1);
  int seen = 0;
  for (int i = 0; cnt && vals && *vals && i < *cnt; ++i) {
    struct RvFcVal *v = &(*vals)[i];
    if (!strcmp(v->name, "fc_color_opcodes0") && v->dt == 52 && v->size == 4 && !memcmp(v->bytes, op4, 4)) ++seen;
    if (!strcmp(v->name, "fc_color_opcodes_ext0") && v->dt == 50 && v->size == 2 && !memcmp(v->bytes, op2, 2) && !v->bytes[2]) ++seen;
    if (!v->name[0] && v->index == 69 && v->dt == 53 && v->size == 1 && v->bytes[0] == 1) ++seen;
    if (!strcmp(v->name, "fc_attachment_count") && v->dt == 49 && v->size == 1 && v->bytes[0] == 2) ++seen;
  }
  CHECK(seen == 4, "uchar4, uchar2, indexed bool and named uchar values kept exactly (%d/4)", seen);
  // a plain name: no library-function name
  MTLFunctionDescriptor *d2 = [MTLFunctionDescriptor new]; d2.name = @"compute_clear";
  id fn2 = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(lib, @selector(newFunctionWithDescriptor:error:), d2, &e);
  NSString *__unsafe_unretained *air2 = (NSString *__unsafe_unretained *)ivar(fn2, "_airName");
  CHECK(fn2 && [[fn2 name] isEqual:@"compute_clear"] && air2 && !*air2, "unspecialised descriptor: name only");
  printf("%s\n", fails ? "FAILED" : "PASSED");
  return fails ? 1 : 0;
}}
