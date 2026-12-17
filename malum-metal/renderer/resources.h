#pragma once
#include "context.h"
#include "programs.h"

// Scalar methods of the V3D user client. Import and allocation return the
// same handle, GPU virtual address and actual buffer size.
enum {
    MALUM_MAP_COPYBACK = 3 << 8,
};

static inline bool malum_buffer(mach_port_t connection, unsigned method, uint64_t value,
                                MalumGpuBuffer *buffer) {
    uint64_t info[3] = {0};
    uint32_t count = 3;
    if (IOConnectCallScalarMethod(connection, method, &value, 1, info, &count) != KERN_SUCCESS) return false;
    *buffer = (MalumGpuBuffer){(uint32_t)info[0], (uint32_t)info[1], info[2], NULL};
    return true;
}

static inline void malum_buffer_action(mach_port_t connection, unsigned method, uint64_t handle) {
    IOConnectCallScalarMethod(connection, method, &handle, 1, NULL, NULL);
}

static inline bool malum_import(mach_port_t connection, uint32_t surface, uint32_t *handle,
                                uint32_t *address) {
    MalumGpuBuffer buffer;
    if (!connection || !surface || !malum_buffer(connection, MALUM_IMPORT_SURFACE, surface, &buffer))
        return false;
    *handle = buffer.handle;
    *address = buffer.gpuVa;
    return true;
}

static inline bool malum_allocate(mach_port_t connection, MalumGpuBuffer *buffer, uint64_t bytes) {
    MalumGpuBuffer allocated;
    if (!malum_buffer(connection, MALUM_CREATE_BUFFER, bytes, &allocated)) return false;
    mach_vm_address_t cpu = 0;
    mach_vm_size_t size = 0;
    const unsigned flags = kIOMapAnywhere | MALUM_MAP_COPYBACK;
    if (IOConnectMapMemory64(connection, allocated.handle, mach_task_self(), &cpu, &size, flags) !=
        KERN_SUCCESS) {
        malum_buffer_action(connection, MALUM_RELEASE_BUFFER, allocated.handle);
        return false;
    }
    allocated.cpu = (uint8_t *)(uintptr_t)cpu;
    *buffer = allocated;
    return true;
}

// Copy only the instruction ranges. Cache-line gaps between programs belong
// to the allocation and need no writes. Validate the entire image up front.
static inline bool malum_upload_programs(MalumGpuBuffer buffer) {
    if (!buffer.cpu || sizeof malum_code > buffer.size) return false;
    volatile uint64_t *words = (volatile uint64_t *)buffer.cpu;
    for (unsigned i = 0; i < sizeof malum_uploads / sizeof *malum_uploads; ++i) {
        const MalumUpload range = malum_uploads[i];
        for (unsigned j = range.first_word; j < range.first_word + range.count; ++j)
            words[j] = malum_code[j];
    }
    return true;
}

static inline bool malum_initialize(MalumRenderer *ctx, mach_port_t connection, const MalumGpuInfo *info) {
    *ctx = (MalumRenderer){.conn = connection};
    if (!connection || info->ver != 71 || !info->iprev) return false;
    // Match Mesa's v3d_device_has_draw_index for the V3D 7.1 family.
    ctx->draw_index_record = info->iprev >= 10;
    const struct {
        MalumGpuBuffer *buffer;
        unsigned kib;
    } plan[] = {
        {&ctx->programs, 64},   {&ctx->tiles, 2048},    {&ctx->tile_state, 256}, {&ctx->binning, 1024},
        {&ctx->rendering, 256}, {&ctx->indirect, 2048}, {&ctx->vertices, 4096},
    };
    for (unsigned i = 0; i < sizeof plan / sizeof plan[0]; i++)
        if (!malum_allocate(connection, plan[i].buffer, plan[i].kib * 1024u)) return false;

    if (!malum_upload_programs(ctx->programs)) return false;
    malum_buffer_action(connection, MALUM_SYNC_BUFFER, ctx->programs.handle);
    ctx->initialized = 1;
    return true;
}
