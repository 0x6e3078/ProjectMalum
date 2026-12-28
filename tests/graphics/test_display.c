#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/v3d71/v3d_jobs.h"

static uint64_t info[] = {0, 100, 8, 448, 3584, 203};
static uint64_t gpu[] = {42, 0x10000, 4096};
static unsigned reads, calls, change_at, words = 5;
static int map_status, gpu_status;
static size_t length = 4096;

// Like the kernel: a buffer has one mapping per process, and mapping it again returns that one.
enum { planes = MALUM_DISPLAY_BUFFERS, buffer_count = 2 * planes };
static uint8_t buffers[buffer_count][4096];
static bool mapped[buffer_count];
static unsigned current[planes]; // the buffer behind each memory type

static int query(unsigned method, uint64_t *output, unsigned *count) {
    if (method == MALUM_FRAMEBUFFER_INFO) {
        assert(*count == 6); // a kernel from before HDR10 answers with 5
        if (++reads == change_at) ++info[0];
        *count = words;
        memcpy(output, info, words * sizeof(uint64_t));
        return 0;
    }
    assert(method == MALUM_FRAMEBUFFER_VA && *count == 3);
    memcpy(output, gpu, sizeof gpu);
    return gpu_status;
}

static unsigned expected; // the display that the code under test may ask for
static unsigned plane_of(unsigned type) {
    assert(type >= MALUM_FB_PRIMARY && type <= MALUM_FB_LAST);
    assert((type >= MALUM_FB_SECOND) == expected);
    return type - (expected ? MALUM_FB_SECOND : MALUM_FB_PRIMARY);
}

static int acquire(mach_port_t port, unsigned type, mach_vm_address_t *address, mach_vm_size_t *size) {
    assert(port == 72);
    ++calls;
    if (map_status) return map_status;
    const unsigned buffer = current[plane_of(type)];
    mapped[buffer] = true;
    *address = (uintptr_t)buffers[buffer];
    *size = length;
    return 0;
}

// Like the kernel: the type names the buffer whose mapping ends. The address is ignored.
static int release(unsigned type) {
    mapped[current[plane_of(type)]] = false;
    return 0;
}

#define IOConnectCallScalarMethod(c, s, p, n, o, count)                                                      \
    (assert((n) == 1 && *(p) == expected), query(s, o, count))
#define IOConnectMapMemory64(c, h, task, a, sz, f) acquire(c, h, a, sz)
#define IOConnectUnmapMemory64(c, h, task, a) release(h)
#include "renderer/display.h"

static void check_mapped(const MalumDisplay *screen) {
    for (unsigned plane = 0; plane < planes; ++plane)
        for (unsigned i = 0; i < buffer_count; ++i)
            if (screen->cpu[plane] == buffers[i]) assert(mapped[i]);
}

static void change_mode(MalumDisplay *screen) {
    ++info[0];
    assert(malum_refresh_display(screen, 72) == MalumDisplayReplaced);
    assert(screen->cpu[0] == buffers[current[0]]);
    for (unsigned i = 1; i < planes; ++i)
        assert(!screen->cpu[i]);
    check_mapped(screen);
    for (unsigned i = 1; i < planes; ++i) {
        malum_display_plane(screen, 72, i);
        assert(screen->cpu[i] == buffers[current[i]]);
    }
    check_mapped(screen);
}

int main(void) {
    (void)release;
    assert(planes == MALUM_DISPLAY_BUFFERS);
    for (unsigned i = 0; i < planes; ++i)
        current[i] = i;
    MalumDisplay screen = {0};
    words = 4;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry);
    words = 5;
    for (unsigned i = 1; i < 5; ++i) {
        const uint64_t saved = info[i];
        info[i] = 0;
        assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry);
        info[i] = 1ull << 32;
        assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry);
        info[i] = saved;
    }
    info[3] = 399;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry);
    info[3] = 448;
    info[4] = 3583;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && !calls);
    info[4] = 3584;
    length = 3583;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && !screen.cpu[0]);
    length = 3584;
    map_status = -1;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && !screen.cpu[0]);
    map_status = 0;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(screen.cpu[0] == buffers[0] && screen.handle == 42 && screen.gpuVa == 0x10000);
    assert(malum_refresh_display(&screen, 72) == MalumDisplayCurrent && calls == 3 && !screen.mode.white);

    // The sixth value is the desktop's white in HDR10. It can change without a new mode; nothing is mapped again.
    words = 6;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayCurrent && screen.mode.white == 203);
    info[5] = 0;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayCurrent && !screen.mode.white && calls == 3);
    words = 5;
    length = 3583;
    malum_display_back(&screen, 72);
    assert(!screen.cpu[1]);
    length = 4096;
    malum_display_back(&screen, 72);
    malum_display_back(&screen, 72);
    assert(screen.cpu[1] == buffers[1] && calls == 5);
    check_mapped(&screen);

    // The mode changes again while a buffer is being mapped. The buffers in use stay as they are.
    screen.flipState = 1;
    ++info[0];
    change_at = reads + 2;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry);
    assert(screen.cpu[0] == buffers[0] && screen.cpu[1] == buffers[1] && screen.flipState == 1);
    check_mapped(&screen);
    gpu_status = -1;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(screen.cpu[0] == buffers[0] && !screen.cpu[1] && !screen.handle && !screen.gpuVa);
    assert(!screen.flipState);
    change_at = reads + 1;
    malum_display_back(&screen, 72);
    assert(!screen.cpu[1]);
    check_mapped(&screen);
    gpu_status = 0;
    gpu[2] = 3583;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced && !screen.gpuVa);
    info[1] = 101;
    gpu[2] = 4096;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(screen.gpuVa && screen.mode.width == 101);

    // Buffers 2 and 3 of a three- or four-buffer scanout map as MALUM_FB_PRIMARY + index.
    const unsigned before = calls;
    malum_display_plane(&screen, 72, 3);
    assert(screen.cpu[3] == buffers[3] && !screen.cpu[2]);
    malum_display_plane(&screen, 72, MALUM_DISPLAY_BUFFERS);
    malum_display_plane(&screen, 72, 0);
    assert(calls == before + 1);

    // Kept buffers, replaced ones, and back again. What is in use must never lose its mapping.
    for (unsigned i = 0; i < 4; ++i)
        change_mode(&screen);
    for (unsigned i = 1; i < planes; ++i)
        current[i] = planes + i;
    for (unsigned i = 0; i < 3; ++i)
        change_mode(&screen);
    for (unsigned i = 0; i < planes; ++i)
        current[i] = i;
    for (unsigned i = 0; i < 3; ++i)
        change_mode(&screen);

    // Another owner of the display holds up single frames; any other refusal lasts until the mode changes.
    const kern_return_t busy = (kern_return_t)0xe00002d5, unsupported = (kern_return_t)0xe00002c7;
    assert(!screen.flipState && !screen.held);
    assert(malum_scanout_result(&screen, busy, false) == MalumScanoutHeld && screen.held &&
           !screen.flipState);
    assert(malum_scanout_result(&screen, busy, true) == MalumScanoutHeld && !screen.flipState);
    assert(malum_scanout_result(&screen, 0, true) == MalumScanoutFlip && !screen.held);
    assert(malum_scanout_result(&screen, busy, false) == MalumScanoutHeld && screen.flipState == 1);
    assert(malum_scanout_result(&screen, 0, true) == MalumScanoutFlip && screen.flipState == 1);
    assert(malum_scanout_result(&screen, unsupported, false) == MalumScanoutSingle && screen.flipState == -1);
    change_mode(&screen);
    assert(!screen.flipState);
    assert(malum_scanout_result(&screen, 0, false) == MalumScanoutSingle && screen.flipState == -1);

    // The second display has its own mode, buffers and memory types.
    MalumDisplay second = {.index = 1};
    expected = 1;
    for (unsigned i = 0; i < planes; ++i)
        current[i] = planes + i;
    for (unsigned i = 0; i < 3; ++i)
        change_mode(&second);
    malum_display_plane(&second, 72, 3);
    assert(second.cpu[0] == buffers[planes] && second.cpu[3] == buffers[planes + 3]);
    assert(screen.cpu[0] == buffers[0] && screen.cpu[1] == buffers[1]);
    check_mapped(&screen);
    puts("PASS display geometry, mode changes, and buffers in use that stay mapped");
}
