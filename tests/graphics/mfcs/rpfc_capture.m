// rpfc_capture: a render pipeline specialised with function constants, as Apple's GPU draws it
// (reference for test_mfcs test_rp_fc: mfrp with the constants resolved against the AIR's own
// declarations, mf_air_resolve_constants - what the plug-in does for WindowServer's pipelines).
// Writes rpfc_vert.bc / rpfc_frag.bc (the unspecialised AIR) and per configuration <c>.txt
// ("const <name> <MTLDataType> <hex>" / "iconst <index> <MTLDataType> <hex>") and <c>.ref
// (64x64 RGBA8Unorm, cleared to 0, one triangle-strip quad).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
static void write_data(dispatch_data_t d, NSString *path) {
  [(NSData *)d writeToFile:path atomically:NO];
}
static NSString *hex(const void *p, unsigned n) {
  NSMutableString *s = [NSMutableString string];
  for (unsigned i = 0; i < n; ++i) [s appendFormat:@"%02x", ((const uint8_t *)p)[i]];
  return s;
}
int main(int argc, char **argv) { @autoreleasepool {
  if (argc != 2) { fprintf(stderr, "usage: rpfc_capture <rpfc.metal>\n"); return 2; }
  id<MTLDevice> d = MTLCreateSystemDefaultDevice();
  id<MTLCommandQueue> q = [d newCommandQueue];
  NSError *e = nil;
  NSString *src = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&e];
  id<MTLLibrary> lib = src ? [d newLibraryWithSource:src options:nil error:&e] : nil;
  if (!lib) { fprintf(stderr, "rpfc_capture: %s\n", e.description.UTF8String); return 1; }
  write_data((dispatch_data_t)[(id)[lib newFunctionWithName:@"rpfc_vert"] performSelector:NSSelectorFromString(@"bitcodeData")], @"rpfc_vert.bc");
  write_data((dispatch_data_t)[(id)[lib newFunctionWithName:@"rpfc_frag"] performSelector:NSSelectorFromString(@"bitcodeData")], @"rpfc_frag.bc");
  struct cfg { const char *name; bool flip; float tint[4]; uint8_t ops[4]; int mode; __fp16 gain; uint16_t shift[2]; int byIndex; int optSet; };
  const struct cfg C[] = {
    { "rpfc_a", false, { 1.0f, 0.5f, 2.0f, 1.0f }, { 4, 8, 16, 0 }, 2, (__fp16)0.75f, { 40, 7 }, 0, 0 },
    { "rpfc_b", true, { 0.25f, 1.0f, 0.5f, 0.5f }, { 0, 32, 1, 3 }, 3, (__fp16)1.5f, { 0, 300 }, 1, 0 },
    { "rpfc_c", false, { 1.0f, 1.0f, 1.0f, 1.0f }, { 0, 0, 0, 0 }, 0, (__fp16)1.0f, { 0, 0 }, 0, 1 },
  };
  int n = 0;
  for (unsigned k = 0; k < sizeof C / sizeof *C; ++k) {
    const struct cfg *c = &C[k];
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    NSMutableString *txt = [NSMutableString string];
    // by name, or (byIndex) by index - a value of each kind and type
#define SETC(nm, idx, dt, ptr, sz) do { \
      if (c->byIndex) { [cv setConstantValue:(ptr) type:(dt) atIndex:(idx)]; [txt appendFormat:@"iconst %d %lu %@\n", (idx), (unsigned long)(dt), hex((ptr), (sz))]; } \
      else { [cv setConstantValue:(ptr) type:(dt) withName:@nm]; [txt appendFormat:@"const %s %lu %@\n", nm, (unsigned long)(dt), hex((ptr), (sz))]; } } while (0)
    SETC("fc_flip", 3, MTLDataTypeBool, &c->flip, 1);
    SETC("fc_tint", 7, MTLDataTypeFloat4, c->tint, 16);
    SETC("fc_ops", 20, MTLDataTypeUChar4, c->ops, 4);
    SETC("fc_mode", 31, MTLDataTypeInt, &c->mode, 4);
    SETC("fc_gain", 64, MTLDataTypeHalf, &c->gain, 2);
    SETC("fc_shift", 97, MTLDataTypeUShort2, c->shift, 4);
    if (c->optSet) { const bool on = true; SETC("fc_opt_on", 90, MTLDataTypeBool, &on, 1); }
    // a value for a constant neither function declares: ignored, as Metal does
    { const int x = 5; [cv setConstantValue:&x type:MTLDataTypeInt withName:@"fc_not_declared"]; [txt appendFormat:@"const fc_not_declared %lu %@\n", (unsigned long)MTLDataTypeInt, hex(&x, 4)]; }
    id<MTLFunction> vf = [lib newFunctionWithName:@"rpfc_vert" constantValues:cv error:&e];
    id<MTLFunction> ff = vf ? [lib newFunctionWithName:@"rpfc_frag" constantValues:cv error:&e] : nil;
    if (!ff) { fprintf(stderr, "rpfc_capture %s: %s\n", c->name, e.description.UTF8String); return 1; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vf; pd.fragmentFunction = ff;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> ps = [d newRenderPipelineStateWithDescriptor:pd error:&e];
    if (!ps) { fprintf(stderr, "rpfc_capture %s: %s\n", c->name, e.description.UTF8String); return 1; }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [d newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setRenderPipelineState:ps];
    [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
    NSMutableData *img = [NSMutableData dataWithLength:64 * 64 * 4];
    [t getBytes:img.mutableBytes bytesPerRow:256 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];
    [img writeToFile:[NSString stringWithFormat:@"%s.ref", c->name] atomically:NO];
    [txt writeToFile:[NSString stringWithFormat:@"%s.txt", c->name] atomically:NO encoding:NSUTF8StringEncoding error:nil];
    ++n;
  }
  printf("rpfc_capture: %d configurations written\n", n);
  return 0;
}}
