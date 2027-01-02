// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <dlfcn.h>
#import <objc/runtime.h>

@interface NSObject (MetalPlugin)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(uint64_t)options;
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        if (!dlopen(argv[1], RTLD_NOW | RTLD_LOCAL)) {
            fprintf(stderr, "%s\n", dlerror());
            return 3;
        }
        Class device = objc_lookUpClass("MalumMaliMTLDevice");
        if (!device || ![device instancesRespondToSelector:@selector(initWithAcceleratorPort:options:)])
            return 4;
        io_service_t wrong =
            IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOResources"));
        if (!wrong) return 5;
        id result = [[device alloc] initWithAcceleratorPort:wrong options:0];
        IOObjectRelease(wrong);
        return result ? 6 : 0;
    }
}
