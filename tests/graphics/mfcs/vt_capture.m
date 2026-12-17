// vt_capture.m - host tool (Apple GPU): captures VideoToolbox's Metal transfer session for a 'yuvs' -> '420v'
// frame of W x H (args): the specialised VTMTSComputeFunction AIR, its argument buffers, the sampler,
// the source frame and Apple's output planes, into the current directory (test_mfcs test_vtmts reads them).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreVideo/CoreVideo.h>
#import <objc/runtime.h>
static IMP oSetV, oSetVs, oNewFn, oNewFnE, oSetTex, oDisp, oDispT;
static FILE *gFc;
static IMP oSetBuf, oSetBytes;
static __unsafe_unretained id gBuf[8]; static NSUInteger gOff[8];
static void hSetBuf(id s, SEL c, id b, NSUInteger off, NSUInteger i) { if (i < 8) { gBuf[i] = b; gOff[i] = off; } if (b) printf("  setBuffer idx %lu len %lu off %lu\n", (unsigned long)i, (unsigned long)[b length], (unsigned long)off); ((void (*)(id, SEL, id, NSUInteger, NSUInteger))oSetBuf)(s, c, b, off, i); }
static void hSetBytes(id s, SEL c, const void *p, NSUInteger len, NSUInteger i) {
  printf("  setBytes idx %lu len %lu\n", (unsigned long)i, (unsigned long)len);
  char fn[64]; snprintf(fn, sizeof(fn), "vt_bytes%lu.bin", (unsigned long)i); FILE *f = fopen(fn, "wb"); fwrite(p, 1, len, f); fclose(f);
  ((void (*)(id, SEL, const void *, NSUInteger, NSUInteger))oSetBytes)(s, c, p, len, i); }
static void hSetV(id s, SEL c, const void *v, MTLDataType t, NSUInteger i) {
  if (!gFc) gFc = fopen("vt_fc.bin", "wb");
  { uint32_t rec[2] = { (uint32_t)i, t == MTLDataTypeBool ? 1u : 4u }; uint8_t val[4] = {0}; memcpy(val, v, rec[1]); fwrite(rec, 4, 2, gFc); fwrite(val, 1, 4, gFc); fflush(gFc); }
  unsigned long long x = 0; memcpy(&x, v, t == MTLDataTypeBool ? 1 : (t == MTLDataTypeUShort || t == MTLDataTypeShort) ? 2 : (t == MTLDataTypeUChar || t == MTLDataTypeChar) ? 1 : 4);
  printf("  fc[%lu] type %lu = %llu (0x%llx)\n", (unsigned long)i, (unsigned long)t, x, x);
  ((void (*)(id, SEL, const void *, MTLDataType, NSUInteger))oSetV)(s, c, v, t, i);
}
static void hSetVs(id s, SEL c, const void *v, MTLDataType t, NSRange r) {
  for (NSUInteger k = 0; k < r.length; k++) printf("  fc[%lu] type %lu (range)\n", (unsigned long)(r.location + k), (unsigned long)t);
  ((void (*)(id, SEL, const void *, MTLDataType, NSRange))oSetVs)(s, c, v, t, r);
}
static void hSetTex(id s, SEL c, id t, NSUInteger i) {
  if (t) printf("  setTexture idx %lu: pf %lu %lux%lu usage %lx\n", (unsigned long)i, (unsigned long)[t pixelFormat], (unsigned long)[t width], (unsigned long)[t height], (unsigned long)[t usage]);
  ((void (*)(id, SEL, id, NSUInteger))oSetTex)(s, c, t, i);
}
static int gDispatched;
static IMP oNewSamp, oSetSamp;
static id hNewSamp(id s, SEL c, MTLSamplerDescriptor *sd) {
  printf("newSamplerState: min %lu mag %lu mip %lu s %lu t %lu norm %d border %lu lodmin %g lodmax %g aniso %lu cmp %lu\n", (unsigned long)sd.minFilter, (unsigned long)sd.magFilter, (unsigned long)sd.mipFilter,
    (unsigned long)sd.sAddressMode, (unsigned long)sd.tAddressMode, (int)sd.normalizedCoordinates, (unsigned long)sd.borderColor, sd.lodMinClamp, sd.lodMaxClamp, (unsigned long)sd.maxAnisotropy, (unsigned long)sd.compareFunction);
  id r = ((id (*)(id, SEL, id))oNewSamp)(s, c, sd); printf("  -> %p\n", (__bridge void *)r); return r; }
static void hSetSamp(id s, SEL c, id st, NSUInteger i) { printf("  setSamplerState idx %lu %p\n", (unsigned long)i, (__bridge void *)st); ((void (*)(id, SEL, id, NSUInteger))oSetSamp)(s, c, st, i); }
static void hDisp(id s, SEL c, MTLSize g, MTLSize t) { gDispatched = 1;
  static int dumped; if (!dumped++) for (int i = 0; i < 8; i++) if (gBuf[i]) { void *p = [gBuf[i] contents]; printf("  buffer %d contents %p storage %lu\n", i, p, (unsigned long)[gBuf[i] storageMode]);
    if (p) { char fn[64]; snprintf(fn, sizeof(fn), "vt_buf%d.bin", i); FILE *f = fopen(fn, "wb"); fwrite((char *)p + gOff[i], 1, [gBuf[i] length] - gOff[i], f); fclose(f); } } printf("  dispatchThreadgroups %lux%lu tg %lux%lu\n", g.width, g.height, t.width, t.height); ((void (*)(id, SEL, MTLSize, MTLSize))oDisp)(s, c, g, t); }
static void hDispT(id s, SEL c, MTLSize g, MTLSize t) { printf("  dispatchThreads %lux%lu tg %lux%lu\n", g.width, g.height, t.width, t.height); ((void (*)(id, SEL, MTLSize, MTLSize))oDispT)(s, c, g, t); }
static id hNewFn(id s, SEL c, NSString *n, id cv, NSError **e) { printf("newFunctionWithName:%s constantValues\n", n.UTF8String);
  id f = ((id (*)(id, SEL, NSString *, id, NSError **))oNewFnE)(s, c, n, cv, e);
  if ([f respondsToSelector:@selector(bitcodeData)]) { NSData *bd = [f performSelector:@selector(bitcodeData)]; printf("  bitcodeData %lu bytes (%s)\n", (unsigned long)bd.length, class_getName([f class]));
    if (bd.length) [bd writeToFile:[NSString stringWithFormat:@"vt_%@_spec.bc", n] atomically:YES]; }
  else printf("  no bitcodeData on %s\n", class_getName([f class]));
  return f; }
static void swz(Class k, SEL s, IMP n, IMP *o) { Method m = class_getInstanceMethod(k, s); if (!m) { printf("no %s on %s\n", sel_getName(s), class_getName(k)); return; } *o = method_setImplementation(m, n); }
int main(int argc, char **argv) { setbuf(stdout, NULL); @autoreleasepool {
  OSType srcF = argc > 1 ? 'yuvs' : 'yuvs', dstF = '420v';
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
  swz([cv class], @selector(setConstantValue:type:atIndex:), (IMP)hSetV, &oSetV);
  swz([cv class], @selector(setConstantValues:type:withRange:), (IMP)hSetVs, &oSetVs);
  id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
  swz([ce class], @selector(setTexture:atIndex:), (IMP)hSetTex, &oSetTex);
  swz([ce class], @selector(dispatchThreadgroups:threadsPerThreadgroup:), (IMP)hDisp, &oDisp);
  swz([ce class], @selector(setBuffer:offset:atIndex:), (IMP)hSetBuf, &oSetBuf);
  swz([ce class], @selector(setSamplerState:atIndex:), (IMP)hSetSamp, &oSetSamp);
  swz([d class], @selector(newSamplerStateWithDescriptor:), (IMP)hNewSamp, &oNewSamp);
  swz([ce class], @selector(setBytes:length:atIndex:), (IMP)hSetBytes, &oSetBytes);
  swz([ce class], @selector(dispatchThreads:threadsPerThreadgroup:), (IMP)hDispT, &oDispT);
  [ce endEncoding];
  id<MTLLibrary> anyLib = [d newDefaultLibraryWithBundle:[NSBundle bundleWithPath:@"/System/Library/Frameworks/VideoToolbox.framework"] error:nil];
  if (anyLib) swz([anyLib class], @selector(newFunctionWithName:constantValues:error:), (IMP)hNewFn, &oNewFnE);
  CVPixelBufferRef s = NULL, t = NULL;
  NSDictionary *a = @{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES };
  int W = argc > 2 ? atoi(argv[1]) : 1280, H = argc > 2 ? atoi(argv[2]) : 720;
  CVPixelBufferCreate(NULL, W, H, srcF, (__bridge CFDictionaryRef)a, &s);
  CVPixelBufferCreate(NULL, W, H, dstF, (__bridge CFDictionaryRef)a, &t);
  /* the camera's video-range colour tags (as UVC 'yuvs' frames carry them) */
  CVBufferSetAttachment(s, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(s, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(s, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
  CVPixelBufferLockBaseAddress(s, 0);
  { uint8_t *b = CVPixelBufferGetBaseAddress(s); size_t bpr = CVPixelBufferGetBytesPerRow(s); uint32_t seed = 99;
    FILE *f = fopen("vt_src.bin", "wb");
    for (int y = 0; y < H; y++) { for (int x = 0; x < W * 2; x++) { seed = seed * 1103515245u + 12345u; b[y * bpr + x] = (uint8_t)(16 + ((seed >> 16) % 225)); } fwrite(b + y * bpr, 1, W * 2, f); }
    fclose(f); printf("src bpr %zu\n", bpr); }
  CVPixelBufferUnlockBaseAddress(s, 0);
  VTPixelTransferSessionRef ps = NULL;
  OSStatus st = VTPixelTransferSessionCreate(NULL, &ps);
  printf("session %d\n", (int)st);
  /* the Metal path may become available only after the session has warmed up: transfer until a
   * dispatch was seen (gDispatched), up to 20 times */
  for (int k = 0; k < 20 && !gDispatched; k++) { st = VTPixelTransferSessionTransferImage(ps, s, t); printf("transfer %d (try %d)\n", (int)st, k); if (!gDispatched) usleep(200000); }
  CVPixelBufferLockBaseAddress(t, kCVPixelBufferLock_ReadOnly);
  for (int pl = 0; pl < 2; pl++) { uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(t, pl); size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(t, pl), h = CVPixelBufferGetHeightOfPlane(t, pl), w = CVPixelBufferGetWidthOfPlane(t, pl);
    char fn[32]; snprintf(fn, sizeof(fn), "vt_dst%d.bin", pl); FILE *f = fopen(fn, "wb"); for (size_t y = 0; y < h; y++) fwrite(b + y * bpr, 1, w * (pl ? 2 : 1), f); fclose(f);
    printf("dst plane %d: %zux%zu bpr %zu\n", pl, w, h, bpr); }
  CVPixelBufferUnlockBaseAddress(t, kCVPixelBufferLock_ReadOnly);
  return 0; } }
