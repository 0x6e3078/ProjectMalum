/* apfs_grow.c — Self-contained macOS APFS container resizer & Volume Group tool */
#include <stddef.h>
#include <stdint.h>

extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *symbol);
extern const char *dlerror(void);
extern int printf(const char *fmt, ...);
extern int strcmp(const char *a, const char *b);

static uint64_t parse_u64(const char *s) {
    uint64_t v = 0;
    if (!s) return 0;
    while (*s >= '0' && *s <= '9') { v = v * 10ULL + (uint64_t)(*s - '0'); ++s; }
    return v;
}

#define RTLD_NOW 0x2

typedef int (*fn_resize_t)(const char *bsd_disk, uint64_t new_size);
typedef int (*fn_vol_del_t)(const char *bsd_vol);

/* Direct IOKit symbols loaded dynamically from IOKit.framework */
typedef uint32_t mach_port_t;
typedef uint32_t io_object_t;
typedef int kern_return_t;
typedef void *CFMutableDictionaryRef;

typedef CFMutableDictionaryRef (*fn_IOBSDNameMatching_t)(mach_port_t, uint32_t, const char *);
typedef io_object_t (*fn_IOServiceGetMatchingService_t)(mach_port_t, CFMutableDictionaryRef);
typedef kern_return_t (*fn_IORegistryEntryGetParentEntry_t)(io_object_t, const char *, io_object_t *);
typedef kern_return_t (*fn_IOServiceOpen_t)(io_object_t, mach_port_t, uint32_t, io_object_t *);
typedef kern_return_t (*fn_IOConnectCallStructMethod_t)(io_object_t, uint32_t, const void *, size_t, void *, size_t *);
typedef kern_return_t (*fn_IOServiceClose_t)(io_object_t);
typedef kern_return_t (*fn_IOObjectRelease_t)(io_object_t);
typedef kern_return_t (*fn_IOObjectGetClass_t)(io_object_t, char *);

extern mach_port_t mach_task_self_;

static int do_vgadd(const char *container_bsd, int argc, char **argv) {
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    if (!io) { printf("[apfs_grow] dlopen IOKit failed: %s\n", dlerror()); return 1; }
    fn_IOBSDNameMatching_t pBSD = (fn_IOBSDNameMatching_t)dlsym(io, "IOBSDNameMatching");
    fn_IOServiceGetMatchingService_t pGet = (fn_IOServiceGetMatchingService_t)dlsym(io, "IOServiceGetMatchingService");
    fn_IORegistryEntryGetParentEntry_t pPar = (fn_IORegistryEntryGetParentEntry_t)dlsym(io, "IORegistryEntryGetParentEntry");
    fn_IOServiceOpen_t pOpen = (fn_IOServiceOpen_t)dlsym(io, "IOServiceOpen");
    fn_IOConnectCallStructMethod_t pCall = (fn_IOConnectCallStructMethod_t)dlsym(io, "IOConnectCallStructMethod");
    fn_IOServiceClose_t pClose = (fn_IOServiceClose_t)dlsym(io, "IOServiceClose");
    fn_IOObjectRelease_t pRel = (fn_IOObjectRelease_t)dlsym(io, "IOObjectRelease");
    fn_IOObjectGetClass_t pCls = (fn_IOObjectGetClass_t)dlsym(io, "IOObjectGetClass");

    io_object_t cur = pGet(0, pBSD(0, 0, container_bsd));
    if (!cur) { printf("[apfs_grow] BSD device %s not found\n", container_bsd); return 2; }

    /* Walk up to AppleAPFSContainer */
    io_object_t container = 0;
    for (int depth = 0; depth < 6 && cur; ++depth) {
        char cls[128] = {0};
        pCls(cur, cls);
        printf("[apfs_grow] depth %d: class=%s\n", depth, cls);
        if (strcmp(cls, "AppleAPFSContainer") == 0) { container = cur; break; }
        io_object_t par = 0;
        if (pPar(cur, "IOService", &par) != 0) break;
        pRel(cur);
        cur = par;
    }
    if (!container) { printf("[apfs_grow] AppleAPFSContainer parent not found\n"); return 3; }

    io_object_t conn = 0;
    kern_return_t kr = pOpen(container, mach_task_self_, 0, &conn);
    pRel(container);
    if (kr != 0) { printf("[apfs_grow] IOServiceOpen failed: 0x%x\n", kr); return 4; }

    uint8_t inbuf[32];
    for (int i = 0; i < 32; ++i) inbuf[i] = 0;
    int cnt = argc;
    if (cnt > 16) cnt = 16;
    inbuf[0] = (uint8_t)cnt;
    for (int i = 0; i < cnt; ++i) {
        inbuf[8 + i] = (uint8_t)parse_u64(argv[i]);
    }
    uint8_t out_uuid[16];
    for (int i = 0; i < 16; ++i) out_uuid[i] = 0;
    size_t out_sz = sizeof(out_uuid);
    /* AppleAPFSUserClient selector 41 = methodContainerVolumeGroupAdd */
    kr = pCall(conn, 41, inbuf, (size_t)(8 + cnt), out_uuid, &out_sz);
    pClose(conn);
    printf("[apfs_grow] VolumeGroupAdd(cnt=%d) kr=0x%x uuid=%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X\n",
           cnt, kr,
           out_uuid[0], out_uuid[1], out_uuid[2], out_uuid[3],
           out_uuid[4], out_uuid[5], out_uuid[6], out_uuid[7],
           out_uuid[8], out_uuid[9], out_uuid[10], out_uuid[11],
           out_uuid[12], out_uuid[13], out_uuid[14], out_uuid[15]);
    return kr == 0 ? 0 : 5;
}

static int do_setrole(const char *bsd_name, uint32_t vol_idx, uint16_t is_set, uint16_t new_role) {
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    if (!io) { printf("[apfs_grow] dlopen IOKit failed: %s\n", dlerror()); return 1; }
    fn_IOBSDNameMatching_t pBSD = (fn_IOBSDNameMatching_t)dlsym(io, "IOBSDNameMatching");
    fn_IOServiceGetMatchingService_t pGet = (fn_IOServiceGetMatchingService_t)dlsym(io, "IOServiceGetMatchingService");
    fn_IORegistryEntryGetParentEntry_t pPar = (fn_IORegistryEntryGetParentEntry_t)dlsym(io, "IORegistryEntryGetParentEntry");
    fn_IOServiceOpen_t pOpen = (fn_IOServiceOpen_t)dlsym(io, "IOServiceOpen");
    fn_IOConnectCallStructMethod_t pCall = (fn_IOConnectCallStructMethod_t)dlsym(io, "IOConnectCallStructMethod");
    fn_IOServiceClose_t pClose = (fn_IOServiceClose_t)dlsym(io, "IOServiceClose");
    fn_IOObjectRelease_t pRel = (fn_IOObjectRelease_t)dlsym(io, "IOObjectRelease");
    fn_IOObjectGetClass_t pCls = (fn_IOObjectGetClass_t)dlsym(io, "IOObjectGetClass");

    io_object_t cur = pGet(0, pBSD(0, 0, bsd_name));
    if (!cur) { printf("[apfs_grow] BSD device %s not found\n", bsd_name); return 2; }

    io_object_t container = 0;
    for (int depth = 0; depth < 6 && cur; ++depth) {
        char cls[128] = {0};
        pCls(cur, cls);
        printf("[apfs_grow] depth %d: class=%s\n", depth, cls);
        if (strcmp(cls, "AppleAPFSContainer") == 0) { container = cur; break; }
        io_object_t par = 0;
        if (pPar(cur, "IOService", &par) != 0) break;
        pRel(cur);
        cur = par;
    }
    if (!container) { printf("[apfs_grow] AppleAPFSContainer parent not found\n"); return 3; }

    io_object_t conn = 0;
    kern_return_t kr = pOpen(container, mach_task_self_, 0, &conn);
    pRel(container);
    if (kr != 0) { printf("[apfs_grow] IOServiceOpen failed: 0x%x\n", kr); return 4; }

    struct {
        uint32_t vol_idx;
        uint16_t is_set;
        uint16_t new_role;
    } inbuf;
    inbuf.vol_idx = vol_idx;
    inbuf.is_set = is_set;
    inbuf.new_role = new_role;
    uint16_t old_role = 0;
    size_t out_sz = sizeof(old_role);
    /* AppleAPFSUserClient selector 9 = methodVolumeRole */
    kr = pCall(conn, 9, &inbuf, sizeof(inbuf), &old_role, &out_sz);
    pClose(conn);
    printf("[apfs_grow] VolumeRole(vol_idx=%u is_set=%u new_role=%u) kr=0x%x old_role=%u (0x%x)\n",
           vol_idx, (unsigned)is_set, (unsigned)new_role, kr, (unsigned)old_role, (unsigned)old_role);
    return kr == 0 ? 0 : 5;
}

int main(int argc, char **argv) {
    const char *cmd = (argc >= 2) ? argv[1] : "probe";
    if (strcmp(cmd, "vgadd") == 0 && argc >= 5) {
        return do_vgadd(argv[2], argc - 3, &argv[3]);
    }
    if (strcmp(cmd, "setrole") == 0 && argc >= 5) {
        return do_setrole(argv[2], (uint32_t)parse_u64(argv[3]), 1, (uint16_t)parse_u64(argv[4]));
    }
    if (strcmp(cmd, "getrole") == 0 && argc >= 4) {
        return do_setrole(argv[2], (uint32_t)parse_u64(argv[3]), 0, 0);
    }

    void *h = dlopen("/System/Library/PrivateFrameworks/APFS.framework/APFS", RTLD_NOW);
    if (!h) {
        printf("[apfs_grow] dlopen APFS.framework failed: %s\n", dlerror());
        return 1;
    }

    if (strcmp(cmd, "resize") == 0 && argc >= 3) {
        fn_resize_t fn = (fn_resize_t)dlsym(h, "APFSContainerResize");
        if (!fn) {
            printf("[apfs_grow] APFSContainerResize symbol missing\n");
            return 2;
        }
        uint64_t sz = (argc >= 4) ? parse_u64(argv[3]) : 0ULL;
        printf("[apfs_grow] Calling APFSContainerResize(%s, %llu)...\n",
               argv[2], (unsigned long long)sz);
        int rc = fn(argv[2], sz);
        printf("[apfs_grow] APFSContainerResize rc=%d (0x%x)\n", rc, (unsigned)rc);
        return rc == 0 ? 0 : 3;
    }

    if (strcmp(cmd, "del") == 0 && argc >= 3) {
        fn_vol_del_t fn = (fn_vol_del_t)dlsym(h, "APFSVolumeDelete");
        if (!fn) {
            printf("[apfs_grow] APFSVolumeDelete symbol missing\n");
            return 2;
        }
        int rc = fn(argv[2]);
        printf("[apfs_grow] APFSVolumeDelete(%s) rc=%d\n", argv[2], rc);
        return rc == 0 ? 0 : 3;
    }

    static const char *syms[] = {
        "APFSContainerResize",
        "APFSContainerResizeEx",
        "APFSVolumeCreate",
        "APFSVolumeCreateForMSU",
        "APFSVolumeDelete",
        "APFSVolumeRole",
        "APFSVolumeRoleFind",
        "APFSContainerVolumeGroupAdd",
        "APFSContainerVolumeGroupRemove",
        "APFSContainerGetSpaceInfo",
        (const char *)0
    };
    for (int i = 0; syms[i]; ++i) {
        void *p = dlsym(h, syms[i]);
        printf("  %-36s : %s\n", syms[i], p ? "FOUND" : "missing");
    }
    return 0;
}
