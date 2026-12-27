#pragma once
#include "context.h"

typedef struct {
    uint64_t generation;
    uint32_t width, height, pitch, size;
    uint32_t white; /* nits of the desktop's white in HDR10, 0 in SDR */
} MalumDisplayMode;

typedef struct {
    unsigned index; // 0 or 1
    MalumDisplayMode mode;
    uint8_t *cpu[MALUM_DISPLAY_BUFFERS]; // by scanout buffer index
    uint32_t handle, gpuVa;
    int flipState; // 0 before negotiation, 1 while flipping, -1 for a single buffer
    bool held;     // another client of the kernel driver shows its own pictures
    double nextCheck;
} MalumDisplay;

static inline bool malum_display_mode(mach_port_t connection, unsigned index, MalumDisplayMode *mode) {
    const uint64_t which = index;
    uint64_t info[6] = {0};
    uint32_t count = 6;
    if (IOConnectCallScalarMethod(connection, MALUM_FRAMEBUFFER_INFO, &which, 1, info, &count) !=
            KERN_SUCCESS ||
        (count != 5 && count != 6))
        return false;
    for (unsigned i = 1; i < 5; ++i)
        if (!info[i] || info[i] > UINT32_MAX) return false;
    // The scanout target holds one BGRA8 or BGR10A2 word per pixel, possibly with row padding.
    if (info[3] < 4 * info[1] || info[4] < info[3] * info[2]) return false;
    *mode =
        (MalumDisplayMode){info[0], info[1], info[2], info[3], info[4], count == 6 ? (uint32_t)info[5] : 0u};
    return true;
}

static inline bool malum_same_mode(MalumDisplayMode a, MalumDisplayMode b) {
    return a.generation == b.generation && a.width == b.width && a.height == b.height && a.pitch == b.pitch &&
           a.size == b.size;
}

// Scanout buffer `plane` is memory type MALUM_FB_PRIMARY + plane, or MALUM_FB_SECOND + plane for the
// second display. Mapping a buffer again returns the
// mapping the process already has. The kernel finds a mapping to end by memory type and ignores the
// address, so an unmap here could end the one in use. Every buffer stays mapped, also for presenters that
// still write to the previous ones. There is at most one mapping for each buffer.
//
// The display can change between the metadata query and a CPU or GPU map.
// Publish only mappings bracketed by matching snapshots.
static inline uint8_t *malum_map_plane(mach_port_t connection, unsigned index, unsigned plane,
                                       MalumDisplayMode mode) {
    mach_vm_address_t address = 0;
    mach_vm_size_t size = 0;
    const int status = IOConnectMapMemory64(connection, (index ? MALUM_FB_SECOND : MALUM_FB_PRIMARY) + plane,
                                            mach_task_self(), &address, &size, kIOMapAnywhere);
    uint8_t *cpu = (uint8_t *)(uintptr_t)address;
    return status == KERN_SUCCESS && size >= (uint64_t)mode.pitch * mode.height ? cpu : NULL;
}

// Map scanout buffer `plane` (1 .. MALUM_DISPLAY_BUFFERS - 1) once the framebuffer is mapped.
static inline void malum_display_plane(MalumDisplay *display, mach_port_t connection, unsigned plane) {
    if (!plane || plane >= MALUM_DISPLAY_BUFFERS || display->cpu[plane] || !display->cpu[0]) return;
    uint8_t *back = malum_map_plane(connection, display->index, plane, display->mode);
    if (!back) return;
    MalumDisplayMode observed;
    if (malum_display_mode(connection, display->index, &observed) && malum_same_mode(observed, display->mode))
        display->cpu[plane] = back;
}

static inline void malum_display_back(MalumDisplay *display, mach_port_t connection) {
    malum_display_plane(display, connection, 1);
}

typedef enum { MalumScanoutFlip, MalumScanoutSingle, MalumScanoutHeld } MalumScanout;

// Where this frame goes, from the result of MALUM_ACQUIRE_SCANOUT. Held: nowhere, as buffer 0 is on screen or
// being drawn by the client that owns the display. That lasts for this frame only. Single: straight into
// buffer 0, until the next mode change.
static inline MalumScanout malum_scanout_result(MalumDisplay *display, kern_return_t status, bool usable) {
    display->held = status == (kern_return_t)0xe00002d5; // kIOReturnBusy
    if (display->held) return MalumScanoutHeld;
    display->flipState = status == KERN_SUCCESS && usable ? 1 : -1;
    return display->flipState == 1 ? MalumScanoutFlip : MalumScanoutSingle;
}

typedef enum { MalumDisplayRetry, MalumDisplayCurrent, MalumDisplayReplaced } MalumDisplayChange;

static inline MalumDisplayChange malum_refresh_display(MalumDisplay *display, mach_port_t connection) {
    MalumDisplayMode next, observed;
    if (!malum_display_mode(connection, display->index, &next)) return MalumDisplayRetry;
    if (display->cpu[0] && malum_same_mode(display->mode, next)) {
        display->mode.white = next.white;
        return MalumDisplayCurrent;
    }
    uint8_t *cpu = malum_map_plane(connection, display->index, 0, next);
    if (!cpu) return MalumDisplayRetry;

    const uint64_t which = display->index;
    uint64_t gpu[3] = {0};
    uint32_t count = 3;
    const bool mapped =
        IOConnectCallScalarMethod(connection, MALUM_FRAMEBUFFER_VA, &which, 1, gpu, &count) == KERN_SUCCESS &&
        count == 3 && gpu[0] && gpu[0] <= UINT32_MAX && gpu[1] && gpu[1] <= UINT32_MAX &&
        gpu[2] >= (uint64_t)next.pitch * next.height;
    if (!malum_display_mode(connection, display->index, &observed) || !malum_same_mode(observed, next))
        return MalumDisplayRetry;

    for (unsigned i = 0; i < MALUM_DISPLAY_BUFFERS; ++i)
        display->cpu[i] = NULL;
    display->cpu[0] = cpu;
    display->mode = next;
    display->flipState = 0;
    display->handle = mapped ? (uint32_t)gpu[0] : 0;
    display->gpuVa = mapped ? (uint32_t)gpu[1] : 0;
    return MalumDisplayReplaced;
}
