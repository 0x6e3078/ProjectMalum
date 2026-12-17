#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../malum-kext/v3d_jobs.h"

static uint64_t info[] = {0, 100, 8, 448, 3584};
static uint64_t gpu[] = {42, 0x10000, 4096};
static unsigned reads, maps, dropped, change_at, words = 5;
static int map_status, gpu_status;
static size_t length = 4096;
static uint8_t buffers[16][4096];
static unsigned types[16];
static bool released[16];

static int query(unsigned method, uint64_t *output, unsigned *count) {
    if (method == MALUM_FRAMEBUFFER_INFO) {
        assert(*count == 5);
        if (++reads == change_at) ++info[0];
        *count = words;
        memcpy(output, info, words * sizeof(uint64_t));
        return 0;
    }
    assert(method == MALUM_FRAMEBUFFER_VA && *count == 3);
    memcpy(output, gpu, sizeof gpu);
    return gpu_status;
}

static int acquire(mach_port_t port, unsigned type, mach_vm_address_t *address, mach_vm_size_t *size) {
    assert(port == 72 && maps < 16);
    types[maps] = type;
    *address = (uintptr_t)buffers[maps++];
    *size = length;
    return map_status;
}

static void release(mach_port_t port, unsigned type, mach_vm_address_t address) {
    assert(port == 72);
    for (unsigned i = 0; i < maps; ++i) {
        if (address != (uintptr_t)buffers[i]) continue;
        assert(!released[i] && types[i] == type);
        released[i] = true;
        ++dropped;
        return;
    }
    assert(0);
}

#define IOConnectCallScalarMethod(c, s, p, n, o, count) query(s, o, count)
#define IOConnectMapMemory64(c, h, task, a, sz, f) acquire(c, h, a, sz)
#define IOConnectUnmapMemory64(c, h, task, a) release(c, h, a)
#include "renderer/display.h"

int main(void) {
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
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && !maps);
    info[4] = 3584;
    length = 3583;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && released[0]);
    length = 3584;
    map_status = -1;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && released[1]);
    map_status = 0;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(screen.cpu[0] == buffers[2] && screen.handle == 42 && screen.gpuVa == 0x10000);
    assert(malum_refresh_display(&screen, 72) == MalumDisplayCurrent && maps == 3);
    length = 3583;
    malum_display_back(&screen, 72);
    assert(!screen.cpu[1] && released[3] && types[3] == MALUM_FB_BACK);
    length = 4096;
    malum_display_back(&screen, 72);
    malum_display_back(&screen, 72);
    assert(screen.cpu[1] == buffers[4] && maps == 5);

    screen.flipState = 1;
    ++info[0];
    change_at = reads + 2;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayRetry && released[5]);
    assert(screen.cpu[0] == buffers[2] && screen.cpu[1] == buffers[4] && screen.flipState == 1);
    gpu_status = -1;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(screen.cpu[0] == buffers[6] && !screen.cpu[1] && !screen.handle && !screen.gpuVa);
    assert(!screen.flipState && !released[2] && !released[4]);
    change_at = reads + 1;
    malum_display_back(&screen, 72);
    assert(!screen.cpu[1] && released[7]);
    gpu_status = 0;
    gpu[2] = 3583;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(released[2] && released[4] && !screen.gpuVa && !released[6]);
    info[1] = 101;
    gpu[2] = 4096;
    assert(malum_refresh_display(&screen, 72) == MalumDisplayReplaced);
    assert(released[6] && screen.gpuVa && screen.mode.width == 101 && dropped == maps - 2);
    puts("PASS display geometry, mode changes, partial mappings and delayed release");
}
