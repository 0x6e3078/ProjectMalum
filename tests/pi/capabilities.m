// Run one capability check in a fresh Metal client on V3D.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

static id<MTLTexture> texture(id<MTLDevice> d, MTLPixelFormat format, NSUInteger width) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:width height:4 mipmapped:NO];
    return [d newTextureWithDescriptor:desc];
}

static bool check(id<MTLDevice> d, const char *group) {
    if (!strcmp(group, "families")) {
        // These are the exact legacy queries used by existing clients.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        return [d supportsFamily:MTLGPUFamilyCommon1] &&
              ![d supportsFamily:MTLGPUFamilyApple1] && ![d supportsFamily:MTLGPUFamilyMac2] &&
              ![d supportsFamily:MTLGPUFamilyCommon3];
#pragma clang diagnostic pop
    }
    if (!strcmp(group, "features"))
        return d.argumentBuffersSupport == MTLArgumentBuffersTier1 &&
               !d.supports32BitFloatFiltering && !d.supports32BitMSAA &&
               [d supportsTextureSampleCount:4];
    if (!strcmp(group, "textures")) {
        id<MTLTexture> rgba = texture(d, MTLPixelFormatRGBA8Unorm, 64);
        return rgba.width == 64 && rgba.pixelFormat == MTLPixelFormatRGBA8Unorm &&
               !texture(d, MTLPixelFormatBC1_RGBA, 64);
    }
    if (!strcmp(group, "limits"))
        return d.maxThreadsPerThreadgroup.width == 1024 && d.maxThreadgroupMemoryLength == 32768 &&
               texture(d, MTLPixelFormatRGBA8Unorm, 7680).width == 7680 &&
               !texture(d, MTLPixelFormatRGBA8Unorm, 7681);
    if (!strcmp(group, "architecture"))
        return [d.architecture.name isEqualToString:@"broadcom_v3d71"];
    return false;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        id<MTLDevice> d = MTLCreateSystemDefaultDevice();
        if (!d || ![d.name containsString:@"V3D"]) return 2;
        bool passed = check(d,argv[1]);
        printf("%s %s\n", passed ? "PASS" : "FAIL", argv[1]);
        return passed ? 0 : 1;
    }
}
