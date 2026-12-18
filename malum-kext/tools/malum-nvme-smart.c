/* Ported from Pectin (github.com/Cosmo/pectin, 8e19239) by Cosmo; used with permission. */
/* Read-only macOS NVMe SMART smoke test. Pass a BSD name such as disk0.
 * Build on macOS:
 *   xcrun clang -O2 malum-nvme-smart.c -framework IOKit -framework CoreFoundation -o malum-nvme-smart
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

/* Interface prefix used by Stats and smartmontools on Darwin. */
typedef struct {
    IUNKNOWN_C_GUTS;
    UInt16 version, revision;
    IOReturn (*read_health)(void *, void *);
    IOReturn (*identify)(void *, void *, unsigned);
    uint64_t reserved[2];
    IOReturn (*log_page)(void *, void *, unsigned, unsigned);
} HealthInterface;

static io_service_t block_device(const char *bsd) {
    io_service_t entry =
        IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, bsd));
    while (entry && !IOObjectConformsTo(entry, "IOBlockStorageDevice")) {
        io_service_t parent = IO_OBJECT_NULL;
        IOReturn status = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        if (status) return IO_OBJECT_NULL;
        entry = parent;
    }
    return entry;
}

static uint64_t low64(const uint8_t *p) {
    uint64_t result;
    memcpy(&result, p, sizeof result);
    return result;
}

static int report(HealthInterface **device) {
    uint8_t health[512] = {0}, log[512] = {0}, controller[4096] = {0}, ns[4096] = {0};
    IOReturn result = (*device)->read_health(device, health);
    if (result) {
        fprintf(stderr, "SMARTReadData failed 0x%x\n", result);
        return 1;
    }
    printf("SMARTReadData temperature_K=%u warning=0x%x spare=%u threshold=%u used=%u "
           "read_units=%" PRIu64 " written_units=%" PRIu64 " cycles=%" PRIu64 " hours=%" PRIu64
           " unsafe_shutdowns=%" PRIu64 " media_errors=%" PRIu64 "\n",
           health[1] | (health[2] << 8), health[0], health[3], health[4], health[5], low64(health + 32),
           low64(health + 48), low64(health + 112), low64(health + 128), low64(health + 144),
           low64(health + 160));
    result = (*device)->identify(device, controller, 0);
    if (!result) result = (*device)->identify(device, ns, 1);
    if (result || !low64(ns)) {
        fprintf(stderr, "Identify failed or namespace empty 0x%x\n", result);
        return 1;
    }
    printf("model=%.40s namespace_blocks=%" PRIu64 "\n", controller + 24, low64(ns));
    result = (*device)->log_page(device, log, 2, sizeof log / 4 - 1);
    if (result || memcmp(log, health, sizeof log)) {
        fprintf(stderr, "GetLogPage failed or sample changed 0x%x\n", result);
        return 1;
    }
    puts("PASS SMARTReadData and GetLogPage agree across 512 bytes");
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    io_service_t disk = block_device(argv[1]);
    if (!disk) {
        fprintf(stderr, "No IOBlockStorageDevice for %s\n", argv[1]);
        return 1;
    }
    CFTypeRef capable = IORegistryEntryCreateCFProperty(disk, CFSTR("NVMe SMART Capable"), NULL, 0);
    int supported = capable && CFEqual(capable, kCFBooleanTrue);
    if (capable) CFRelease(capable);
    if (!supported) {
        IOObjectRelease(disk);
        fprintf(stderr, "%s does not advertise NVMe SMART\n", argv[1]);
        return 1;
    }
    CFUUIDRef client = CFUUIDCreateFromString(NULL, CFSTR("AA0FA6F9-C2D6-457F-B10B-59A13253292F"));
    CFUUIDRef interface = CFUUIDCreateFromString(NULL, CFSTR("CCD1DB19-FD9A-4DAF-BF95-12454B230AB6"));
    IOCFPlugInInterface **plugin = NULL;
    HealthInterface **device = NULL;
    SInt32 score = 0;
    IOReturn result =
        IOCreatePlugInInterfaceForService(disk, client, kIOCFPlugInInterfaceID, &plugin, &score);
    if (!result && plugin)
        result = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(interface), (void **)&device);
    if (result || !device) fprintf(stderr, "NVMe SMART plug-in unavailable 0x%x\n", result);
    int failed = result || !device || report(device);
    if (device) (*device)->Release(device);
    if (plugin) IODestroyPlugInInterface(plugin);
    IOObjectRelease(disk);
    CFRelease(interface);
    CFRelease(client);
    return failed;
}
