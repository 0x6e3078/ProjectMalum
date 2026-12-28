// SPDX-License-Identifier: MIT
// The start order of the entry file: the display registers first, the GPU comes up later or never. The functions of
// display_bcm2712.cpp are taken as they are (display_before_gpu.inc); everything they call is a small model here.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum::display {

struct Lock {
    bool held = false;
};
Lock *kpi_IOLockAlloc() noexcept {
    static Lock lock;
    return &lock;
}
void kpi_IOLockLock(Lock *l) noexcept {
    CHECK(!l->held);
    l->held = true;
}
void kpi_IOLockUnlock(Lock *l) noexcept {
    CHECK(l->held);
    l->held = false;
}

struct IOService {
    bool registered = false;
};
struct Framebuffer {
    uint64_t phys_addr = 0ULL;
};
struct DisplayState {
    Framebuffer fb{};
    void *mfb_instance = nullptr;
    Lock *fb_lock = nullptr, *present_lock = nullptr;
    uint8_t *fb_pixels = nullptr;
    bool fb_dram = false, has_edid = false, fixed_timing = false;
    uint32_t port = 0u, mfb_display_id = 0u, edid_len = 0u;
    uint8_t edid_raw[4]{};
    uintptr_t scan_owner = 0u;
};
struct BootHdmiScanout {
    Framebuffer fb{};
};

using task_t = void *;
using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = 1, kIOReturnBusy = 2;

DisplayState g_primary, g_secondary;
IOService g_services[2], g_provider;
IOService *g_prov_instance = &g_provider;
Lock g_locks[5];
Lock *g_dual_lock = nullptr;
task_t g_dual_task = nullptr;
uintptr_t g_dual_owner = 0u;
bool g_secondary_prepared = false, g_dual_published = false, g_gpu_online = false;
unsigned g_sinks = 0u;

namespace v3d {
bool is_online() noexcept {
    return g_gpu_online;
}
} // namespace v3d
namespace hdmi_kms {
bool is_supported() noexcept {
    return true;
}
} // namespace hdmi_kms

template <class... A> void klog(const char *, A...) noexcept {}
bool boot_hdmi_scanout(uint32_t, BootHdmiScanout &) noexcept {
    return false; // our own framebuffers in memory, as with a KMS output
}
bool secondary_cursor_slots_free() noexcept {
    return true;
}
bool prepare_dual_scanout(DisplayState &d) noexcept {
    CHECK(d.has_edid);
    return true;
}
bool create_mobile_framebuffer(DisplayState &d, IOService *) noexcept {
    d.mfb_instance = &g_services[1];
    return true;
}
bool publish_secondary_display_node() noexcept {
    return true;
}
void kpi_IOService_terminate(IOService *, uint32_t) noexcept {}
void kpi_IOService_registerService(IOService *service, uint32_t) noexcept {
    service->registered = true;
}
void build_display_mode_table(DisplayState &) noexcept {}
void publish_mode_properties(DisplayState &, IOService *) noexcept {}
void audio_sink_ready(uint32_t, const uint8_t *, uint32_t) noexcept {
    ++g_sinks;
}
void scanout_release_for_display(DisplayState &d, uintptr_t) noexcept {
    d.scan_owner = 0u;
}

#include "display_before_gpu.inc"

} // namespace malum::display

using namespace malum::display;

namespace {

// register_display() has run: the first display is published, the second output is armed with or without a monitor.
void boot(bool first_monitor, bool second_monitor) noexcept {
    for (auto &l : g_locks)
        l = {};
    for (auto &s : g_services)
        s = {};
    g_primary = {};
    g_secondary = {};
    static uint8_t pixels[2];
    unsigned i = 0u;
    for (auto *d : {&g_primary, &g_secondary}) {
        d->fb.phys_addr = 0x10000000ULL * (i + 1u);
        d->fb_dram = true;
        d->fb_pixels = &pixels[i];
        d->fb_lock = &g_locks[2u * i];
        d->present_lock = &g_locks[2u * i + 1u];
        d->port = i++;
    }
    g_primary.mfb_instance = &g_services[0];
    g_primary.has_edid = first_monitor;
    g_secondary.has_edid = second_monitor;
    g_dual_lock = &g_locks[4];
    g_dual_task = nullptr;
    g_dual_owner = 0u;
    g_dual_published = false;
    g_secondary_prepared = true;
    g_gpu_online = false;
    g_sinks = 0u;
}

} // namespace

int main() {
    int task = 0;
    constexpr uintptr_t server = 0x1000u, other = 0x2000u;
    for (const bool first : {true, false})
        for (const bool second : {true, false}) {
            boot(first, second);
            register_dual_boot_display(true);
            CHECK(dual_displays_published() && g_services[1].registered);
            CHECK(g_sinks == (second ? 1u : 0u));

            // Until the GPU runs (or if it never does), WindowServer's request is refused and changes nothing.
            CHECK(enable_dual_presentation(&task, server) == kIOReturnUnsupported);
            CHECK(!g_dual_owner && !g_dual_task && !g_dual_lock->held);

            g_gpu_online = true;
            CHECK(enable_dual_presentation(&task, server) == kIOReturnSuccess);
            CHECK(g_dual_owner == server && g_dual_task == &task);
            CHECK(enable_dual_presentation(&task, other) == kIOReturnBusy && g_dual_owner == server);
        }

    // Switched off, or no second output: still nothing is published, whatever the GPU does.
    for (const bool gpu : {false, true}) {
        boot(true, true);
        g_gpu_online = gpu;
        register_dual_boot_display(false);
        CHECK(!dual_displays_published());
        g_secondary_prepared = false;
        register_dual_boot_display(true);
        CHECK(!dual_displays_published());
        CHECK(enable_dual_presentation(&task, server) == kIOReturnUnsupported);
    }
    std::puts("display before the GPU: ok");
}
