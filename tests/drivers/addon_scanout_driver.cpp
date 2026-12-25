// A mock add-on on the first display: view, target, flip, release, with 2, 3 and 4 buffers and WindowServer as the
// other client. test_addon_scanout.py takes the functions of display_bcm2712.cpp as they are (addon_scanout.inc);
// the display lists are the model of scanout_ring_test.cpp, and each buffer is a small picture in memory.
#include "addon_slot.h"
#include "display_bcm2712.hpp"
#include "display_scanout.hpp"
#include "display_scanout_ring.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

namespace malum::display {

constexpr unsigned kTiles = 8;
uint32_t g_ram[ring::kMaxBuffers][kTiles];

struct Region {
    uintptr_t uncached_va = 0u;
    uint64_t phys = 0ULL;
    size_t size_bytes = sizeof(g_ram[0]);
    bool valid() const noexcept { return phys != 0ULL; }
};

struct Lock {
    bool held = false;
};
void kpi_IOLockLock(Lock *l) noexcept {
    CHECK(!l->held);
    l->held = true;
}
void (*g_between)() = nullptr; // another thread's turn, once, as soon as fb_lock is free
extern Lock g_lock;
void kpi_IOLockUnlock(Lock *l) noexcept {
    CHECK(l->held);
    l->held = false;
    if (l != &g_lock || !g_between) return;
    auto *turn = g_between;
    g_between = nullptr;
    turn();
}

namespace platform {
using UncachedDmaRegion = Region;
}
struct RetiredScans {
    Region regions[3]{};
};

struct DisplayState {
    FramebufferDesc fb{};
    uint8_t *fb_pixels = nullptr;
    Lock *fb_lock = nullptr;
    uint32_t fb_frame_bytes = sizeof(g_ram[0]);
    bool fb_double_buffered = false, hvs_cursor_ready = true, scan_pending = false, scan_broken = false;
    uint64_t digital_out_state = 1u, scan_arm_us = 0ULL;
    Raster scan_layout{};
    Region cursor_memory{}, scan[ring::kMaxBuffers]{};
    Region &scan1 = scan[1];
    Region scan1_retired{}, scan_more_retired[2]{};
    uint32_t scan_alloc_failed = 0u, fb_phys_gen = 1u;
    cursor::Storage cursor_storage{};
    cursor::Snapshot pointer{};
    ring::Ring flips{};
    uint32_t scan_arm_frcnt = 0u;
    uintptr_t scan_owner = 0u;
    ScanoutStats scan_stats{};
    uint32_t port = 0u, mfb_display_id = 0u;

    // The HVS: three lists; -1 is the firmware's, which scans buffer 0.
    int active = -1, head = -1;
    unsigned list_buffer[ring::kLists] = {}, frames = 0, armed_at = 0;
};

DisplayState g_primary;
uint64_t g_desktop_swap = 0ULL, g_addon_seen_us = 0ULL;
bool g_addon_holds = false;
Lock g_lock, g_dual_lock_memory;
Lock *g_dual_lock = &g_dual_lock_memory;
using task_t = void *;
using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = 1, kIOReturnBusy = 2;
task_t g_dual_task = nullptr;
uintptr_t g_dual_owner = 0u;
DisplayState g_secondary;
namespace v3d {
bool is_online() noexcept {
    return true;
}
} // namespace v3d

bool dual_displays_published() noexcept {
    return true;
}
bool dual_swaps_active() noexcept {
    return g_dual_owner != 0u;
}
void (*g_in_setup)() = nullptr; // the same between addon_target()'s first look and its lock
bool scanout_setup(DisplayState &d) noexcept {
    if (auto *turn = g_in_setup) {
        g_in_setup = nullptr;
        turn();
    }
    return !d.scan_broken;
}
uint64_t now_usec() noexcept {
    return g_primary.frames * 16667ULL;
}
uint32_t hvs_frame_count(DisplayState &d) noexcept {
    return d.frames & 0x3fu;
}
Region *scan_region(DisplayState &d, uint32_t i) noexcept {
    return i && i < ring::kMaxBuffers ? &d.scan[i] : nullptr;
}
uint64_t scan_phys(DisplayState &d, uint32_t i) noexcept {
    return i ? d.scan[i].phys : d.fb.phys_addr;
}
void mem_copy(void *to, const void *from, size_t n) noexcept {
    std::memcpy(to, from, n);
}
void mem_zero(void *to, size_t n) noexcept {
    std::memset(to, 0, n);
}
void cpu_cache_clean_inv(const void *, size_t) noexcept {}
template <class... A> void klog(const char *, A...) noexcept {}

uint32_t scanout_busy_locked(DisplayState &d) noexcept {
    CHECK(d.fb_lock->held);
    const uint32_t busy = d.flips.busy({d.active, d.head, false, d.frames - d.armed_at >= 2u});
    if (d.scan_pending && d.active == d.head) d.scan_pending = false;
    return busy;
}
void arm_list(DisplayState &d, unsigned buffer) noexcept {
    const unsigned list = ring::pick_list(d.active, d.head);
    d.list_buffer[list] = buffer;
    d.flips.wrote(list, buffer);
    d.head = static_cast<int>(list);
    d.armed_at = d.frames;
}
void scanout_arm_locked(DisplayState &d, uint32_t buffer, Raster layout = {}, uint32_t = 0u) noexcept {
    CHECK(d.fb_lock->held);
    d.scan_layout = layout;
    d.flips.flipped(buffer);
    arm_list(d, buffer);
    d.scan_arm_frcnt = hvs_frame_count(d);
    d.scan_pending = true;
}

#include "addon_scanout.inc"

} // namespace malum::display

using namespace malum::display;

namespace {

constexpr uintptr_t kServer = 0x1000u, kAddon = 0x2000u;

void frame_start() noexcept {
    auto &d = g_primary;
    ++d.frames;
    if (d.head >= 0) d.active = d.head;
}
unsigned shown() noexcept {
    return g_primary.active < 0 ? 0u : g_primary.list_buffer[g_primary.active];
}

void reset(unsigned buffers) noexcept {
    auto &d = g_primary;
    d.~DisplayState();
    new (&d) DisplayState;
    std::memset(g_ram, 0, sizeof(g_ram));
    g_lock = {};
    g_dual_owner = 0u;
    d.fb_lock = &g_lock;
    d.fb = {0x10000000ULL, kTiles, 1u, sizeof(g_ram[0]), sizeof(g_ram[0])};
    d.fb_pixels = reinterpret_cast<uint8_t *>(g_ram[0]);
    for (unsigned i = 1; i < buffers; ++i) {
        d.scan[i].uncached_va = reinterpret_cast<uintptr_t>(g_ram[i]);
        d.scan[i].phys = 0x10000000ULL * (i + 1u);
    }
    d.flips.reset(buffers);
    arm_list(d, 0u);
    frame_start();
}

uint32_t *memory(uint64_t phys) noexcept {
    return g_ram[phys / 0x10000000ULL - 1u];
}

// WindowServer draws whole pictures into any of the buffers.
bool server_frame(uint32_t picture) noexcept {
    auto &d = g_primary;
    kpi_IOLockLock(d.fb_lock);
    if (d.scan_owner && d.scan_owner != kServer) return kpi_IOLockUnlock(d.fb_lock), false;
    d.scan_owner = kServer;
    const unsigned b = d.flips.acquire(scanout_busy_locked(d), ring::kMaxBuffers);
    kpi_IOLockUnlock(d.fb_lock);
    if (b == ring::kNone) return false;
    CHECK(b != shown());
    for (auto &tile : g_ram[b])
        tile = picture;
    return scanout_flip(kServer, b, nullptr) == ScanoutResult::kOk;
}

// The add-on changes one tile a picture and brings each of its two buffers up to date.
struct Addon {
    uint32_t want[kTiles] = {};
    uint32_t missing[2] = {~0u, ~0u}; // a bit for each tile; everything after a take-over
    unsigned drawn = 0;

    ScanoutResult frame(uint32_t picture) noexcept {
        addon_scanout out{};
        const auto r = addon_target(kAddon, out);
        if (r != ScanoutResult::kOk) return r;
        CHECK(out.flip < 2u && out.flip != shown() && out.phys == scan_phys(g_primary, out.flip));
        CHECK(out.width == kTiles && out.height == 1u && out.pitch == sizeof(g_ram[0]));
        addon_scanout again{};
        CHECK(addon_target(kAddon, again) == ScanoutResult::kOk && again.flip == out.flip);
        const unsigned tile = picture % kTiles;
        want[tile] = picture;
        for (auto &m : missing)
            m |= 1u << tile;
        for (unsigned i = 0; i < kTiles; ++i)
            if (missing[out.flip] & 1u << i) memory(out.phys)[i] = want[i];
        missing[out.flip] = 0u;
        addon_scanout before{}, after{};
        CHECK(addon_view(before) && before.generation == out.generation);
        CHECK(addon_flip(kAddon, out.flip) == ScanoutResult::kOk);
        CHECK(addon_view(after) && after.flip == before.flip + 1u && after.phys == out.phys);
        CHECK(!std::memcmp(memory(after.phys), want, sizeof(want)));
        ++drawn;
        return r;
    }
};

void turns(unsigned buffers) noexcept {
    reset(buffers);
    uint32_t picture = 0;
    unsigned drawn = 0;
    for (unsigned turn = 0; turn < 8; ++turn) {
        // WindowServer first, so that every buffer can be the one on screen when the add-on takes over
        for (unsigned i = 0; i < 5u + turn; ++i) {
            (void)server_frame(++picture);
            frame_start();
        }
        addon_scanout out{};
        CHECK(addon_target(kAddon, out) == ScanoutResult::kBusy); // WindowServer's
        CHECK(addon_flip(kAddon, 0u) == ScanoutResult::kBusy);
        CHECK(addon_view(out) && memory(out.phys)[0] == picture && !g_lock.held);
        scanout_release(kServer);
        CHECK(g_ram[0][0] == picture); // the newest picture is in buffer 0 again

        Addon addon;
        unsigned waits = 0;
        for (unsigned i = 0; i < 40u; ++i) {
            const auto r = addon.frame(++picture);
            CHECK(r == ScanoutResult::kOk || r == ScanoutResult::kBadState);
            waits += r == ScanoutResult::kBadState;
            if (i % 3u) frame_start();
            if (addon.drawn > 1u && g_primary.active == g_primary.head)
                CHECK(!std::memcmp(g_ram[shown()], addon.want, sizeof(addon.want)));
        }
        CHECK(waits &&
              addon.drawn > 20u); // a flip that still waits for its frame start is told, not waited for
        CHECK(!server_frame(picture));
        frame_start();
        scanout_release(kAddon);
        scanout_release(kAddon);
        CHECK(g_primary.scan_owner == 0u && g_primary.flips.lent == ring::kNone);
        CHECK(!std::memcmp(g_ram[0], addon.want, sizeof(addon.want)));
        frame_start();
        drawn += addon.drawn;
    }
    std::printf("add-on scanout: %u buffers, %u pictures\n", buffers, drawn);
}

void refusals() noexcept {
    auto &d = g_primary;
    addon_scanout out{};
    reset(3);
    d.digital_out_state = 0u;
    CHECK(addon_target(kAddon, out) == ScanoutResult::kUnavailable && !d.scan_owner);
    d.digital_out_state = 1u;
    g_dual_owner = kServer;
    CHECK(addon_target(kAddon, out) == ScanoutResult::kBusy && !d.scan_owner);
    g_dual_owner = 0u;
    d.scan_broken = true;
    CHECK(addon_target(kAddon, out) == ScanoutResult::kBusy && !d.scan_owner);
    d.scan_broken = false;
    d.fb_lock = nullptr;
    CHECK(!addon_view(out));

    // without a buffer the display stays free
    reset(2);
    CHECK(server_frame(1u));
    frame_start();
    scanout_release(kServer);
    CHECK(addon_target(kAddon, out) == ScanoutResult::kBadState && !d.scan_owner);
    frame_start();
    CHECK(server_frame(2u));

    // 0 is nobody
    reset(3);
    CHECK(addon_target(0u, out) == ScanoutResult::kBusy && d.flips.lent == ring::kNone);
    CHECK(addon_flip(0u, 1u) == ScanoutResult::kBusy && d.flips.armed == 0u);
}

// WindowServer starts to swap on two displays while the add-on has the first one.
void routing() noexcept {
    int task = 0;
    addon_scanout out{};
    for (unsigned buffers = 2; buffers <= ring::kMaxBuffers; ++buffers) {
        reset(buffers);
        Addon addon;
        CHECK(addon.frame(1u) == ScanoutResult::kOk);
        frame_start();
        CHECK(addon_target(kAddon, out) == ScanoutResult::kOk && !server_frame(2u));
        CHECK(enable_dual_presentation(&task, kServer) == kIOReturnSuccess && !g_lock.held);
        CHECK(g_primary.scan_owner == 0u && g_primary.flips.lent == ring::kNone);
        CHECK(!std::memcmp(g_ram[0], addon.want, sizeof(addon.want))); // its last picture stays
        frame_start();
        CHECK(addon_flip(kAddon, out.flip) == ScanoutResult::kBusy);
        CHECK(addon_target(kAddon, out) == ScanoutResult::kBusy);
        CHECK(server_frame(2u));
        frame_start();
        CHECK(g_ram[shown()][0] == 2u);
        scanout_release(kAddon); // too late to change anything
        CHECK(g_primary.scan_owner == kServer && g_ram[shown()][0] == 2u);
        CHECK(enable_dual_presentation(&task, kServer) == kIOReturnSuccess &&
              g_primary.scan_owner == kServer);
        CHECK(server_frame(3u));

        // while the display is taken back, the add-on asks for the next picture
        reset(buffers);
        CHECK(addon.frame(1u) == ScanoutResult::kOk);
        frame_start();
        g_between = [] {
            addon_scanout next{};
            CHECK(addon_target(kAddon, next) == ScanoutResult::kBusy);
        };
        CHECK(enable_dual_presentation(&task, kServer) == kIOReturnSuccess && !g_between);
        CHECK(g_primary.scan_owner == 0u);

        // or gives the display up by itself, and WindowServer's first picture comes at once
        reset(buffers);
        CHECK(addon.frame(1u) == ScanoutResult::kOk);
        frame_start();
        g_between = [] {
            scanout_release(kAddon);
            frame_start();
            CHECK(server_frame(4u));
        };
        CHECK(enable_dual_presentation(&task, kServer) == kIOReturnSuccess && !g_between);
        frame_start();
        CHECK(g_primary.scan_owner == kServer && g_ram[shown()][0] == 4u);

        // WindowServer starts after the add-on's first look at the routing
        reset(buffers);
        g_in_setup = [] {
            static int task;
            CHECK(enable_dual_presentation(&task, kServer) == kIOReturnSuccess);
        };
        CHECK(addon_target(kAddon, out) == ScanoutResult::kBusy && !g_in_setup);
        CHECK(!g_primary.scan_owner && server_frame(6u));

        // nobody has it
        reset(buffers);
        CHECK(enable_dual_presentation(&task, kServer) == kIOReturnSuccess && !g_primary.scan_owner);
        CHECK(server_frame(5u));
    }
}

// Only the buffer handed out last can be shown, once, and not after a mode change.
void lent() noexcept {
    auto &d = g_primary;
    for (unsigned buffers = 2; buffers <= ring::kMaxBuffers; ++buffers) {
        reset(buffers);
        addon_scanout out{}, next{};
        CHECK(addon_target(kAddon, out) == ScanoutResult::kOk && out.generation == 1u);
        for (unsigned b = 0; b < ring::kMaxBuffers; ++b)
            if (b != out.flip) CHECK(addon_flip(kAddon, b) == ScanoutResult::kBadState);
        CHECK(addon_flip(kAddon, ring::kNone) == ScanoutResult::kUnavailable);
        CHECK(addon_flip(kAddon, out.flip) == ScanoutResult::kOk);
        frame_start();
        frame_start();
        CHECK(addon_flip(kAddon, out.flip) == ScanoutResult::kBadState);
        CHECK(addon_flip(kAddon, 1u - out.flip) == ScanoutResult::kBadState);

        // same size: the buffers stay, but the picture was made for the mode before
        CHECK(addon_target(kAddon, out) == ScanoutResult::kOk);
        CHECK(addon_flip(kAddon, out.flip) == ScanoutResult::kOk);
        frame_start();
        frame_start();
        CHECK(addon_target(kAddon, out) == ScanoutResult::kOk && out.flip == 1u);
        kpi_IOLockLock(d.fb_lock);
        (void)retire_small_scans_locked(d, sizeof(g_ram[0]));
        d.flips.count = static_cast<uint8_t>(buffers);
        ++d.fb_phys_gen;
        arm_list(d, 0u);
        kpi_IOLockUnlock(d.fb_lock);
        frame_start();
        const unsigned armed = d.scan_stats.armed;
        CHECK(addon_flip(kAddon, out.flip) == ScanoutResult::kBadState && d.scan_stats.armed == armed);
        CHECK(addon_target(kAddon, next) == ScanoutResult::kOk && next.generation == 2u);
        CHECK(addon_flip(kAddon, next.flip) == ScanoutResult::kOk);

        // nor after a release
        reset(buffers);
        CHECK(addon_target(kAddon, out) == ScanoutResult::kOk && out.flip == 1u);
        scanout_release(kAddon);
        CHECK(d.flips.lent == ring::kNone && addon_flip(kAddon, 1u) == ScanoutResult::kBusy);
    }
}

} // namespace

#ifndef ADDON_NO_MAIN
int main() {
    for (unsigned buffers = 2; buffers <= ring::kMaxBuffers; ++buffers)
        turns(buffers);
    refusals();
    routing();
    lent();
    std::puts("add-on scanout: ok");
}
#endif
