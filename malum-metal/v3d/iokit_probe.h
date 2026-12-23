#pragma once
#include "../../malum-kext/v3d_jobs.h"

// Both generations publish RavynV3DAccelerator. Only the queued driver returns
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
