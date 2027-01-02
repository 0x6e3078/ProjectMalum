// SPDX-License-Identifier: MIT
#pragma once
#include "../../../rk3588_mali_uapi.h"
#include "renderer/context.h"

#define MALUM_GPU_DEVICE_CLASS "MalumMaliMTLDevice"
#define MALUM_GPU_SERVICE_NAME "MalumRk3588Accelerator"
#define MALUM_GPU_VENDOR_NAME "Arm"
#define MALUM_GPU_FAMILY_NAME "Mali-G610"
#define MALUM_GPU_PRODUCT_NAME "Arm Mali-G610"
#define MALUM_GPU_PRODUCT_FMT MALUM_GPU_PRODUCT_NAME " (%u.%u.%u)"
#define MALUM_GPU_ARCH_NAME "mali_g610"
#define MALUM_MFB_SERVICE_NAME "IOMobileFramebuffer"

enum { MALUM_MAP_COPYBACK = 3 << 8 };

static inline kern_return_t malum_open_gpu(mach_port_t port, mach_port_t *conn) {
    return IOServiceOpen(port, mach_task_self(), MALUM_MALI_CLIENT_TYPE, conn);
}

extern kern_return_t malum_drm_call_struct(mach_port_t, uint32_t, const void *, size_t, void *, size_t *);

static void malum_public_log(const char *msg);

static inline int malum_probe_gpu(mach_port_t conn, MalumGpuInfo *info) {
    MalumMaliInfo gpu;
    size_t size = sizeof(gpu);
    const unsigned required = MALUM_MALI_FLAG_ONLINE | MALUM_MALI_FLAG_PANTHOR_VM;
    if (malum_drm_call_struct(conn, MALUM_MALI_GET_INFO, NULL, 0, &gpu, &size) != KERN_SUCCESS ||
        size != sizeof(gpu) || gpu.abi_version != MALUM_MALI_ABI_VERSION ||
        (gpu.gpu_id & 0xff0f0000u) != 0xa8070000u || (gpu.flags & required) != required) {
        malum_public_log("MalumMaliMetal: GET_INFO failed or incompatible G610, ABI or VM state");
        return 0;
    }

    *info = (MalumGpuInfo){0}; // These fields describe only the Pi renderer.
    return 1;
}

// Only the disabled TFU path asks for a V3D selector.
static inline uint32_t malum_request(mach_port_t conn, uint32_t method) {
    return UINT32_MAX;
}

// Serialize with stream submission on the same connection.
extern kern_return_t malum_drm_call_scalar(mach_port_t, uint32_t, const uint64_t *, uint32_t, uint64_t *,
                                           uint32_t *);
extern kern_return_t malum_bo_map(mach_port_t, uint32_t, uint32_t, mach_vm_address_t *, mach_vm_size_t *);
extern kern_return_t malum_bo_unmap(mach_port_t, uint32_t, int);
extern kern_return_t malum_bo_unmap_unused(mach_port_t, uint32_t);

static inline kern_return_t malum_bo_new(mach_port_t conn, uint32_t method, uint64_t value,
                                         uint64_t out3[3]) {
    // g610_vm.cpp only accepts unmapped BOs. libdrm validates the handle and size. Leave
    // out3[1] zero: Panfrost chooses a VA when it imports the handle and binds it.
    const uint64_t in[] = {value, MALUM_MALI_BO_UNMAPPED};
    uint32_t count = 3;
    return malum_drm_call_scalar(conn, method, in, 2, out3, &count);
}

static inline kern_return_t malum_bo_create(mach_port_t conn, uint64_t bytes, uint64_t out3[3]) {
    return malum_bo_new(conn, MALUM_MALI_BO_ALLOC, bytes, out3);
}

static inline kern_return_t malum_bo_import_surface(mach_port_t conn, uint32_t surface, uint64_t out3[3]) {
    return malum_bo_new(conn, MALUM_MALI_BO_IMPORT_IOSURFACE, surface, out3);
}

static inline kern_return_t malum_bo_free(mach_port_t conn, uint64_t handle) {
    kern_return_t kr = malum_bo_unmap_unused(conn, (uint32_t)handle);
    if (kr) return kr;
    return malum_drm_call_scalar(conn, MALUM_MALI_BO_FREE, &handle, 1, NULL, NULL);
}

static inline kern_return_t malum_bo_sync(mach_port_t conn, uint32_t handle) {
    // A zero length extends to the end of the buffer (g610_vm.cpp).
    const uint64_t in[] = {handle, 0, 0, MALUM_MALI_SYNC_CLEAN_INV};
    return malum_drm_call_scalar(conn, MALUM_MALI_BO_SYNC, in, 4, NULL, NULL);
}

// Share the mapping and its reference count with Mesa. The DRM functions have the same
// names as the plug-in hooks, but take cache options and a keep flag respectively.
static inline kern_return_t mali_plugin_map(mach_port_t conn, uint32_t handle, mach_vm_address_t *addr,
                                            mach_vm_size_t *size) {
    return malum_bo_map(conn, handle, kIOMapAnywhere | MALUM_MAP_COPYBACK, addr, size);
}

static inline kern_return_t mali_plugin_unmap(mach_port_t conn, uint32_t handle, mach_vm_address_t addr) {
    return malum_bo_unmap(conn, handle, 0);
}

#define malum_bo_map mali_plugin_map
#define malum_bo_unmap mali_plugin_unmap

// mali_sync_pre_submit cleans the ranges recorded for each mirror.
static inline void malum_bo_publish_mirror(mach_port_t conn, uint32_t handle) {
    (void)conn;
    (void)handle;
}

static inline int malum_bo_clean_for_gpu(mach_port_t conn, uint32_t handle) {
    const uint64_t in[] = {handle, 0, 0, MALUM_MALI_SYNC_CLEAN_FOR_GPU};
    return malum_drm_call_scalar(conn, MALUM_MALI_BO_SYNC, in, 4, NULL, NULL);
}
