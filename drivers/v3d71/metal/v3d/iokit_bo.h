#pragma once
#include "iokit_probe.h"

// How the plug-in reaches the GPU's kernel driver: its names, and what it does with buffers. Create and import
// return the handle, the GPU's address and the real size.

#define MALUM_GPU_DEVICE_CLASS "MalumV3DMTLDevice"
#define MALUM_GPU_SERVICE_NAME "MalumV3DAccelerator"
#define MALUM_GPU_VENDOR_NAME "Broadcom"
#define MALUM_GPU_FAMILY_NAME "VideoCore VII"
#define MALUM_GPU_PRODUCT_NAME "Broadcom VideoCore VII"
#define MALUM_GPU_PRODUCT_FMT "Broadcom VideoCore VII (V3D %u.%u.%u)"
#define MALUM_GPU_ARCH_NAME "broadcom_v3d71"
#define MALUM_MFB_SERVICE_NAME "MalumPi5MobileFramebuffer"

enum {
    MALUM_MAP_COPYBACK = 3 << 8,
};

static inline kern_return_t malum_open_gpu(mach_port_t port, mach_port_t *conn) {
    return IOServiceOpen(port, mach_task_self(), 0, conn);
}

static inline kern_return_t malum_bo_create(mach_port_t conn, uint64_t bytes, uint64_t out3[3]) {
    uint32_t count = 3;
    return IOConnectCallScalarMethod(conn, MALUM_CREATE_BUFFER, &bytes, 1, out3, &count);
}

static inline kern_return_t malum_bo_import_surface(mach_port_t conn, uint32_t surface_id, uint64_t out3[3]) {
    const uint64_t in = surface_id;
    uint32_t count = 3;
    return IOConnectCallScalarMethod(conn, MALUM_IMPORT_SURFACE, &in, 1, out3, &count);
}

// Always inline: malum_request() stays the function that its many callers share.
static inline __attribute__((always_inline)) void malum_bo_free(mach_port_t conn, uint64_t handle) {
    IOConnectCallScalarMethod(conn, malum_request(conn, MALUM_RELEASE_BUFFER), &handle, 1, NULL, NULL);
}

static inline void malum_bo_sync(mach_port_t conn, uint32_t handle) {
    const uint64_t in = handle;
    IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, &in, 1, NULL, NULL);
}

// Sync a host-memory mirror BO after uploading bytes for the GPU. A back end whose pre-submit
// step cleans every job buffer can leave this empty.
static inline void malum_bo_publish_mirror(mach_port_t conn, uint32_t handle) {
    malum_bo_sync(conn, handle);
}

// Clean a texture's BO before the GPU reads it, for MALUM_GPU_CLEAN_TEXTURE_ONCE.
static inline kern_return_t malum_bo_clean_for_gpu(mach_port_t conn, uint32_t handle) {
    const uint64_t in = handle;
    return IOConnectCallScalarMethod(conn, MALUM_SYNC_BUFFER, &in, 1, NULL, NULL);
}

static inline kern_return_t malum_bo_map_options(mach_port_t conn, uint32_t mem_type, uint32_t options,
                                                 mach_vm_address_t *addr, mach_vm_size_t *size) {
    return IOConnectMapMemory64(conn, mem_type, mach_task_self(), addr, size, options);
}

static inline kern_return_t malum_bo_map(mach_port_t conn, uint32_t handle, mach_vm_address_t *addr,
                                         mach_vm_size_t *size) {
    return malum_bo_map_options(conn, handle, kIOMapAnywhere | MALUM_MAP_COPYBACK, addr, size);
}

static inline kern_return_t malum_bo_unmap(mach_port_t conn, uint32_t handle, mach_vm_address_t addr) {
    return IOConnectUnmapMemory64(conn, handle, mach_task_self(), addr);
}
