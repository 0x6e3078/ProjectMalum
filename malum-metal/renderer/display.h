#pragma once
#include "context.h"

typedef struct {
    uint64_t generation;
    uint32_t width, height, pitch, size;
} MalumDisplayMode;

typedef struct {
    MalumDisplayMode mode;
    uint8_t *cpu[2], *retired[2];
    uint32_t handle, gpuVa;
    int flipState; // 0 before negotiation, 1 while flipping, -1 for a single buffer
    double nextCheck;
} MalumDisplay;

static inline bool malum_display_mode(mach_port_t connection, MalumDisplayMode *mode) {
    uint64_t info[5] = {0};
    uint32_t count = 5;
    if (IOConnectCallScalarMethod(connection, MALUM_FRAMEBUFFER_INFO, NULL, 0, info, &count) !=
            KERN_SUCCESS ||
        count != 5)
        return false;
    for (unsigned i = 1; i < 5; ++i)
        if (!info[i] || info[i] > UINT32_MAX) return false;
    // The scanout target holds one BGRA8 word per pixel, possibly with row padding.
    if (info[3] < 4 * info[1] || info[4] < info[3] * info[2]) return false;
    *mode = (MalumDisplayMode){info[0], info[1], info[2], info[3], info[4]};
    return true;
}

static inline bool malum_same_mode(MalumDisplayMode a, MalumDisplayMode b) {
    return a.generation == b.generation && a.width == b.width && a.height == b.height && a.pitch == b.pitch &&
           a.size == b.size;
}

static inline void malum_unmap_plane(mach_port_t connection, unsigned plane, uint8_t *cpu) {
    if (cpu)
        IOConnectUnmapMemory64(connection, plane ? MALUM_FB_BACK : MALUM_FB_PRIMARY, mach_task_self(),
                               (mach_vm_address_t)(uintptr_t)cpu);
}

// The display can change between the metadata query and a CPU or GPU map.
// Publish only mappings bracketed by matching snapshots.
static inline uint8_t *malum_map_plane(mach_port_t connection, unsigned plane, MalumDisplayMode mode) {
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    const int status = IOConnectMapMemory64(connection, plane ? MALUM_FB_BACK : MALUM_FB_PRIMARY,
                                            mach_task_self(), &address, &size, kIOMapAnywhere);
    uint8_t *cpu = (uint8_t *)(uintptr_t)address;
    if (status == KERN_SUCCESS && cpu && size >= (uint64_t)mode.pitch * mode.height) return cpu;
    malum_unmap_plane(connection, plane, cpu);
    return NULL;
}

static inline void malum_display_back(MalumDisplay *display, mach_port_t connection) {
    if (display->cpu[1] || !display->cpu[0]) return;
    uint8_t *back = malum_map_plane(connection, 1, display->mode);
    if (!back) return;
    MalumDisplayMode observed;
    if (malum_display_mode(connection, &observed) && malum_same_mode(observed, display->mode))
        display->cpu[1] = back;
    else
        malum_unmap_plane(connection, 1, back);
}

typedef enum { MalumDisplayRetry, MalumDisplayCurrent, MalumDisplayReplaced } MalumDisplayChange;

static inline MalumDisplayChange malum_refresh_display(MalumDisplay *display, mach_port_t connection) {
    MalumDisplayMode next, observed;
    if (!malum_display_mode(connection, &next)) return MalumDisplayRetry;
    if (display->cpu[0] && malum_same_mode(display->mode, next)) return MalumDisplayCurrent;
    uint8_t *cpu = malum_map_plane(connection, 0, next);
    if (!cpu) return MalumDisplayRetry;

    uint64_t gpu[3] = {0};
    uint32_t count = 3;
    const bool mapped =
        IOConnectCallScalarMethod(connection, MALUM_FRAMEBUFFER_VA, NULL, 0, gpu, &count) == KERN_SUCCESS &&
        count == 3 && gpu[0] && gpu[0] <= UINT32_MAX && gpu[1] && gpu[1] <= UINT32_MAX &&
        gpu[2] >= (uint64_t)next.pitch * next.height;
    if (!malum_display_mode(connection, &observed) || !malum_same_mode(observed, next)) {
        malum_unmap_plane(connection, 0, cpu);
        return MalumDisplayRetry;
    }

    // Presenters can still be writing to the previous pair during a mode change.
    for (unsigned i = 0; i < 2; ++i) {
        malum_unmap_plane(connection, i, display->retired[i]);
        display->retired[i] = display->cpu[i];
    }
    display->cpu[0] = cpu;
    display->cpu[1] = NULL;
    display->mode = next;
    display->flipState = 0;
    display->handle = mapped ? (uint32_t)gpu[0] : 0;
    display->gpuVa = mapped ? (uint32_t)gpu[1] : 0;
    return MalumDisplayReplaced;
}
