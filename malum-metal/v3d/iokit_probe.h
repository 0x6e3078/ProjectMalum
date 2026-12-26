#pragma once
#include "../../malum-kext/v3d_jobs.h"

// Both generations publish MalumV3DAccelerator. Only the queued driver returns
// all six counters and uses a framebuffer generation in selector 9.
static inline int malum_probe_gpu(mach_port_t connection, MalumGpuInfo *info) {
    size_t size = sizeof(*info);
    if (IOConnectCallStructMethod(connection, MALUM_GPU_INFO, NULL, 0, info, &size) != KERN_SUCCESS ||
        size != sizeof(*info))
        return 0;
#if defined(MALUM_RK3588_SW_METAL) || defined(MALUM_RK3588_MALI_METAL)
    /* RK3588 exposes board_rev=0x3588 with zero V3D hardware; Mali-G610 is queried via MALUM_MALI_GET_INFO. */
    if (info->board_rev != 0x3588u || info->ver != 0u || info->iprev != 0u || info->total_qpus != 0u)
        return 0;
#else
    if (info->ver != 71 || !info->iprev || !info->total_qpus)
        return 0;
#endif
    uint64_t stats[MALUM_QUEUE_WORDS];
    uint32_t count = MALUM_QUEUE_WORDS;
    return IOConnectCallScalarMethod(connection, MALUM_QUERY_QUEUE, NULL, 0, stats, &count) == KERN_SUCCESS &&
           count == MALUM_QUEUE_WORDS;
}

// The number to send a request under: the quiet one if this kernel knows it (v3d_jobs.h). Asked once, by
// releasing buffer 0, which never exists.
static inline uint32_t malum_request(mach_port_t connection, uint32_t method) {
    static int quiet; // 1 yes, -1 no, 0 not answered yet
    int known = __atomic_load_n(&quiet, __ATOMIC_RELAXED);
    if (!known) {
        const uint64_t none = 0;
        const kern_return_t r =
            IOConnectCallScalarMethod(connection, MALUM_QUIET_RELEASE_BUFFER, &none, 1, NULL, NULL);
        if (r == (kern_return_t)0xe00002f0) known = 1;  // kIOReturnNotFound
        if (r == (kern_return_t)0xe00002c7) known = -1; // kIOReturnUnsupported
        if (known) __atomic_store_n(&quiet, known, __ATOMIC_RELAXED);
    }
    return known > 0 ? malum_quiet_method(method) : method;
}
